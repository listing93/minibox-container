/*
 * caps.c - 限制容器裡 root 的權限（capabilities）。
 *
 * Linux 把 root 的特權拆成 40 多個 capability，例如 CAP_NET_ADMIN（設定
 * 網路）、CAP_SYS_ADMIN（掛載檔案系統等等）、CAP_SYS_MODULE（載入 kernel
 * module）。容器裡的 root 不需要全部，所以只留下一般程式會用到的那幾個。
 *
 * 一個行程有五組 capability：
 *
 *   effective    現在實際生效的
 *   permitted    可以自己打開的上限
 *   inheritable  exec 時可以傳給有 file capability 的程式
 *   bounding     exec 之後 permitted 的上限，只能減少、不能加回來
 *   ambient      exec 一般程式時保留下來的
 *
 * 只改 effective 不夠：容器裡的 root 一 exec，kernel 會把 permitted 重新
 * 算成 bounding set 的全部（uid 0 的特例）。所以一定要先縮小 bounding set，
 * 這是「之後無論如何都拿不回來」的那道牆。
 *
 * inheritable set 刻意清空：CVE-2022-24769 就是 docker 把它設成預設值，
 * 讓容器裡的一般使用者能透過有 file capability 的程式拿到權限。
 */
#include "caps.h"
#include "util.h"

#include <errno.h>
#include <linux/capability.h>
#include <string.h>
#include <strings.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#define BIT(cap) ((uint64_t)1 << (cap))

/* capability 的名稱，索引就是編號（和 capabilities(7) 一致）。 */
static const char *const cap_names[] = {
	"CHOWN", "DAC_OVERRIDE", "DAC_READ_SEARCH", "FOWNER", "FSETID",
	"KILL", "SETGID", "SETUID", "SETPCAP", "LINUX_IMMUTABLE",
	"NET_BIND_SERVICE", "NET_BROADCAST", "NET_ADMIN", "NET_RAW",
	"IPC_LOCK", "IPC_OWNER", "SYS_MODULE", "SYS_RAWIO", "SYS_CHROOT",
	"SYS_PTRACE", "SYS_PACCT", "SYS_ADMIN", "SYS_BOOT", "SYS_NICE",
	"SYS_RESOURCE", "SYS_TIME", "SYS_TTY_CONFIG", "MKNOD", "LEASE",
	"AUDIT_WRITE", "AUDIT_CONTROL", "SETFCAP", "MAC_OVERRIDE",
	"MAC_ADMIN", "SYSLOG", "WAKE_ALARM", "BLOCK_SUSPEND", "AUDIT_READ",
	"PERFMON", "BPF", "CHECKPOINT_RESTORE",
};

#define NUM_CAP_NAMES (int)(sizeof(cap_names) / sizeof(cap_names[0]))

uint64_t caps_default(void)
{
	/* 都是一般程式（套件安裝、web server、改檔案權限等等）會用到的 */
	return BIT(CAP_CHOWN) | BIT(CAP_DAC_OVERRIDE) | BIT(CAP_FOWNER) |
	       BIT(CAP_FSETID) | BIT(CAP_KILL) | BIT(CAP_SETGID) |
	       BIT(CAP_SETUID) | BIT(CAP_SETPCAP) | BIT(CAP_NET_BIND_SERVICE) |
	       BIT(CAP_NET_RAW) | BIT(CAP_SYS_CHROOT) | BIT(CAP_MKNOD) |
	       BIT(CAP_AUDIT_WRITE) | BIT(CAP_SETFCAP);
}

/*
 * kernel 支援的最後一個 capability。用 PR_CAPBSET_READ 一個一個試，
 * 不認得的編號會得到 EINVAL。不讀 /proc/sys/kernel/cap_last_cap，
 * 因為切換根目錄之後不一定看得到 host 的 /proc。
 */
static int last_cap(void)
{
	static int last = -1;
	int cap;

	if (last < 0) {
		for (cap = 0; cap < 64; cap++) {
			if (prctl(PR_CAPBSET_READ, cap, 0, 0, 0) < 0)
				break;
		}
		last = cap - 1;
	}
	return last;
}

uint64_t caps_supported(void)
{
	int last = last_cap();

	return (last >= 63) ? CAPS_ALL : BIT(last + 1) - 1;
}

/* "NET_ADMIN"、"cap_net_admin" → 12；"ALL" → 64；不認得 → -1。 */
static int parse_one(const char *name)
{
	int cap;

	if (strncasecmp(name, "CAP_", 4) == 0)
		name += 4;
	if (strcasecmp(name, "ALL") == 0)
		return 64;
	for (cap = 0; cap < NUM_CAP_NAMES; cap++) {
		if (strcasecmp(name, cap_names[cap]) == 0)
			return cap;
	}
	return -1;
}

int caps_parse(const char *list, uint64_t *mask)
{
	const char *p = list, *comma;
	char name[64];
	size_t len;
	int cap;

	for (;;) {
		comma = strchr(p, ',');
		len = comma ? (size_t)(comma - p) : strlen(p);
		if (len == 0) {
			log_error("empty capability name in \"%s\"", list);
			return -1;
		}

		cap = -1;
		if (len < sizeof(name)) {
			memcpy(name, p, len);
			name[len] = '\0';
			cap = parse_one(name);
		}
		if (cap < 0) {
			log_error("unknown capability \"%.*s\" (examples: "
				  "NET_ADMIN, SYS_TIME, ALL)", (int)len, p);
			return -1;
		}
		*mask |= (cap == 64) ? CAPS_ALL : BIT(cap);

		if (!comma)
			return 0;
		p = comma + 1;
	}
}

uint64_t caps_resolve(uint64_t add, uint64_t drop)
{
	uint64_t keep;

	if (drop == CAPS_ALL)
		keep = add;
	else
		keep = (caps_default() | add) & ~drop;
	return keep & caps_supported();
}

int caps_limit(uint64_t keep)
{
	int cap, last = last_cap();

	for (cap = 0; cap <= last; cap++) {
		if (keep & BIT(cap))
			continue;
		if (prctl(PR_CAPBSET_DROP, cap, 0, 0, 0) < 0) {
			log_errno("drop capability %s from the bounding set",
				  cap < NUM_CAP_NAMES ? cap_names[cap] : "?");
			return -1;
		}
	}

	/* ambient set（Linux 4.3 起）：清空，exec 之後不會留下任何東西 */
	if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) < 0 &&
	    errno != EINVAL) {
		log_errno("clear the ambient capabilities");
		return -1;
	}
	return 0;
}

int caps_set(uint64_t keep)
{
	struct __user_cap_header_struct header = {
		.version = _LINUX_CAPABILITY_VERSION_3,
		.pid = 0,
	};
	/* 第 3 版的格式：64 個位元拆成兩個 32 位元，[0] 是低位 */
	struct __user_cap_data_struct data[_LINUX_CAPABILITY_U32S_3];
	uint64_t have;

	/*
	 * 只能保留自己本來就有的：minibox 如果本身就跑在權限受限的環境
	 * （例如另一個容器裡），--cap-add ALL 拿到的就是那個環境允許的全部。
	 */
	if (syscall(SYS_capget, &header, data) < 0) {
		log_errno("capget");
		return -1;
	}
	have = data[0].permitted | ((uint64_t)data[1].permitted << 32);
	keep &= have;

	memset(data, 0, sizeof(data));
	data[0].effective = data[0].permitted = (uint32_t)keep;
	data[1].effective = data[1].permitted = (uint32_t)(keep >> 32);

	/* glibc 沒有提供 capset() 的包裝函式（libcap 才有），所以直接呼叫 */
	if (syscall(SYS_capset, &header, data) < 0) {
		log_errno("capset");
		return -1;
	}
	return 0;
}
