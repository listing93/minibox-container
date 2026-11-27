/*
 * rootfs.c - 把容器的根目錄換成一個獨立的檔案系統（M2）。
 *
 * 步驟：
 *
 *   1. bind mount rootfs 到它自己     pivot_root 要求新的根必須是掛載點
 *   2. 掛載 <rootfs>/proc             一定要在拆掉舊根之前做（見下方說明）
 *   3. 保護 /proc 裡危險的檔案         唯讀或蓋掉（見 protect_proc()）
 *   4. 建立 <rootfs>/dev              tmpfs + 從 host bind 進來的幾個裝置
 *   5. pivot_root(".", ".")           把 rootfs 換成 "/"
 *   6. umount2(".", MNT_DETACH)       拆掉疊在上面的舊根，host 的檔案就看不到了
 *
 * 為什麼用 pivot_root 而不是 chroot？chroot 只改變路徑解析的起點，舊的
 * 根目錄仍然掛在 mount namespace 裡，有權限的行程可以逃出去。pivot_root
 * 換掉的是整個 mount namespace 的根，再把舊根卸載，容器裡就真的沒有
 * 任何路徑能通到 host 的檔案系統。
 */
#include "rootfs.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* 從 host bind mount 進容器 /dev 的裝置。都是不會洩漏 host 資訊的基本裝置。 */
static const char *const host_devices[] = {
	"null", "zero", "full", "random", "urandom", "tty",
};

/* /dev 底下的 symlink，很多程式（例如 bash 的 <(...)）會用到。 */
static const struct {
	const char *target;
	const char *name;
} dev_symlinks[] = {
	{ "/proc/self/fd",   "fd" },
	{ "/proc/self/fd/0", "stdin" },
	{ "/proc/self/fd/1", "stdout" },
	{ "/proc/self/fd/2", "stderr" },
};

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/* snprintf 包裝：路徑太長時回報錯誤，而不是默默截斷。 */
static int join_path(char *buf, const char *dir, const char *name)
{
	int n = snprintf(buf, PATH_MAX, "%s/%s", dir, name);

	if (n < 0 || n >= PATH_MAX) {
		log_error("path too long: %s/%s", dir, name);
		return -1;
	}
	return 0;
}

/* 確保目錄存在（已經存在不算錯誤）。 */
static int ensure_dir(const char *path)
{
	if (mkdir(path, 0755) < 0 && errno != EEXIST) {
		log_errno("mkdir %s", path);
		return -1;
	}
	return 0;
}

static int mount_proc(const char *rootfs)
{
	char path[PATH_MAX];

	if (join_path(path, rootfs, "proc") < 0 || ensure_dir(path) < 0)
		return -1;

	/*
	 * 在 rootless 模式下，kernel 只允許「已經有一個完整可見的 /proc」的
	 * mount namespace 再掛一個新的 proc。這時 host 的 /proc 還在（舊根還沒
	 * 拆掉），所以要在 pivot_root 之前掛；順序反過來會得到 EPERM。
	 */
	if (mount("proc", path, "proc",
		  MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) < 0) {
		log_errno("mount proc on %s", path);
		return -1;
	}
	return 0;
}

/*
 * /proc 裡有些檔案沒有 namespace 隔離，改的是整台機器，例如
 * /proc/sys/kernel 底下的 kernel 參數，和 /proc/sysrq-trigger（寫入 "b"
 * 會讓 host 立刻重開機）。它們大多只檢查「是不是 uid 0」，不檢查
 * capability，所以 root 模式下的容器光拿掉 capability 擋不住。
 * 做法和 docker（runc）一樣：
 *
 *   proc_readonly  bind mount 到自己再改成唯讀：看得到、不能改
 *   proc_masked    蓋掉：檔案蓋上 /dev/null，目錄蓋上空的唯讀 tmpfs，
 *                  因為內容本身就會洩漏 host 的資訊（記憶體、keyring）
 *
 * rootless 模式本來就改不了（容器的 root 在 host 上不是 root），
 * 但一樣套用，兩種模式的行為才一致。
 */
static const char *const proc_readonly[] = {
	"bus", "fs", "irq", "sys", "sysrq-trigger",
};

static const char *const proc_masked[] = {
	"acpi", "asound", "kcore", "keys", "latency_stats", "sched_debug",
	"scsi", "timer_list", "timer_stats",
};

#define PROC_FLAGS (MS_NOSUID | MS_NODEV | MS_NOEXEC)

static int proc_make_readonly(const char *path)
{
	if (mount(path, path, NULL, MS_BIND | MS_REC, NULL) < 0) {
		if (errno == ENOENT) /* 這個 kernel 沒有，不用處理 */
			return 0;
		log_errno("bind mount %s", path);
		return -1;
	}
	/* 重新掛載時要帶上原本的旗標，rootless 模式下不能把它們拿掉 */
	if (mount(NULL, path, NULL,
		  MS_BIND | MS_REMOUNT | MS_RDONLY | PROC_FLAGS, NULL) < 0) {
		log_errno("make %s read-only", path);
		return -1;
	}
	return 0;
}

static int proc_mask(const char *path)
{
	struct stat st;
	int ret;

	if (stat(path, &st) < 0) {
		if (errno == ENOENT)
			return 0;
		log_errno("stat %s", path);
		return -1;
	}

	/* 舊根還沒拆掉，這裡的 /dev/null 是 host 的 */
	if (S_ISDIR(st.st_mode))
		ret = mount("tmpfs", path, "tmpfs", MS_RDONLY | PROC_FLAGS,
			    NULL);
	else
		ret = mount("/dev/null", path, NULL, MS_BIND, NULL);
	if (ret < 0) {
		log_errno("mask %s", path);
		return -1;
	}
	return 0;
}

static int protect_proc(const char *rootfs)
{
	char proc[PATH_MAX], path[PATH_MAX];
	size_t i;

	if (join_path(proc, rootfs, "proc") < 0)
		return -1;

	for (i = 0; i < ARRAY_SIZE(proc_readonly); i++) {
		if (join_path(path, proc, proc_readonly[i]) < 0 ||
		    proc_make_readonly(path) < 0)
			return -1;
	}
	for (i = 0; i < ARRAY_SIZE(proc_masked); i++) {
		if (join_path(path, proc, proc_masked[i]) < 0 ||
		    proc_mask(path) < 0)
			return -1;
	}
	return 0;
}

/*
 * 建立最小的 /dev：一個 tmpfs，裡面放幾個從 host bind 進來的裝置檔。
 * rootless 模式不能用 mknod 建裝置檔，但可以 bind mount 現有的，
 * rootless 的 runc / podman 也是這樣做。
 *
 * tmpfs 加上 MS_NODEV：root 模式下容器有 CAP_MKNOD，可以自己建出
 * /dev/sda 這種裝置檔直接讀 host 的硬碟。nodev 讓這個檔案系統上的裝置檔
 * 都打不開；bind 進來的那幾個是各自獨立的掛載，不受影響。
 * （docker 是用 cgroup 的 device controller 擋，效果一樣。）
 */
static int setup_dev(const char *rootfs)
{
	char dev[PATH_MAX], path[PATH_MAX], host[PATH_MAX];
	size_t i;
	int fd;

	if (join_path(dev, rootfs, "dev") < 0 || ensure_dir(dev) < 0)
		return -1;

	if (mount("tmpfs", dev, "tmpfs", MS_NOSUID | MS_NODEV | MS_STRICTATIME,
		  "mode=755,size=65536k") < 0) {
		log_errno("mount tmpfs on %s", dev);
		return -1;
	}

	for (i = 0; i < ARRAY_SIZE(host_devices); i++) {
		if (join_path(path, dev, host_devices[i]) < 0 ||
		    join_path(host, "/dev", host_devices[i]) < 0)
			return -1;

		/* bind mount 的目標必須先存在，所以先建一個空檔案。 */
		fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0666);
		if (fd < 0) {
			log_errno("create %s", path);
			return -1;
		}
		close(fd);

		if (mount(host, path, NULL, MS_BIND, NULL) < 0) {
			log_errno("bind %s to %s", host, path);
			return -1;
		}
	}

	for (i = 0; i < ARRAY_SIZE(dev_symlinks); i++) {
		if (join_path(path, dev, dev_symlinks[i].name) < 0)
			return -1;
		if (symlink(dev_symlinks[i].target, path) < 0) {
			log_errno("symlink %s", path);
			return -1;
		}
	}
	return 0;
}

static int pivot_into(const char *rootfs)
{
	if (chdir(rootfs) < 0) {
		log_errno("chdir %s", rootfs);
		return -1;
	}

	/*
	 * pivot_root(".", ".")：新根和放舊根的位置是同一個目錄。呼叫後舊根
	 * 會疊在新根上面，接著用 umount2 把它拆掉。這樣就不需要在 rootfs 裡
	 * 另外建一個暫存目錄。glibc 沒有提供包裝函式，所以直接用 syscall()。
	 */
	if (syscall(SYS_pivot_root, ".", ".") < 0) {
		log_errno("pivot_root %s", rootfs);
		return -1;
	}

	/* MNT_DETACH：就算舊根裡還有東西在用，也先把它從掛載樹上拿掉。 */
	if (umount2(".", MNT_DETACH) < 0) {
		log_errno("detach old root");
		return -1;
	}

	if (chdir("/") < 0) {
		log_errno("chdir /");
		return -1;
	}
	return 0;
}

int rootfs_enter(const char *rootfs)
{
	/* pivot_root 的新根必須是一個掛載點，bind mount 到自己就成立了。 */
	if (mount(rootfs, rootfs, NULL, MS_BIND | MS_REC, NULL) < 0) {
		log_errno("bind mount %s", rootfs);
		return -1;
	}

	if (mount_proc(rootfs) < 0 || protect_proc(rootfs) < 0 ||
	    setup_dev(rootfs) < 0)
		return -1;

	return pivot_into(rootfs);
}
