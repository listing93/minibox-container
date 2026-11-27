/*
 * network.c - 容器的網路（M5）。
 *
 * 三種模式：
 *
 *   none    容器有自己的 network namespace，裡面只有 lo。完全連不出去。
 *   host    不建立 network namespace，直接用 host 的網路。
 *   bridge  和 docker 預設的網路一樣（需要 root）：
 *
 *     容器 A (eth0 10.200.0.2) ─┐                       ┌─ host 的實體網卡
 *     容器 B (eth0 10.200.0.3) ─┼─ minibox0 bridge ─ 轉送 + NAT ─┤
 *                     veth pair ┘   (10.200.0.1)                 └─ 外部網路
 *
 *     - veth pair 是一對相連的虛擬網卡：一端留在 host 接上 bridge，另一端
 *       放進容器的 network namespace 改名成 eth0。
 *     - bridge 像一台虛擬交換器，容器之間可以直接互通。
 *     - 容器連外時，host 要開啟 IP 轉送（ip_forward），並用 iptables 的
 *       MASQUERADE 把來源位址換成 host 自己的位址（NAT）。
 *
 * host 端（bridge、veth、NAT）由父行程設定；容器端（lo、eth0、IP、路由）
 * 由子行程在自己的 network namespace 裡設定。
 */
#include "network.h"
#include "netlink.h"
#include "state.h"
#include "util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SUBNET_PREFIX 24
#define FIRST_HOST    2   /* .1 是閘道，容器從 .2 開始分配 */
#define LAST_HOST     254

static const char *const mode_names[] = {
	[NET_NONE] = "none",
	[NET_HOST] = "host",
	[NET_BRIDGE] = "bridge",
};

int network_parse_mode(const char *name, enum net_mode *mode)
{
	size_t i;

	for (i = 0; i < sizeof(mode_names) / sizeof(mode_names[0]); i++) {
		if (strcmp(name, mode_names[i]) == 0) {
			*mode = (enum net_mode)i;
			return 0;
		}
	}
	return -1;
}

/* netlink 函式回傳負的 errno；轉成 errno 再印出錯誤訊息。 */
static int nl_check(int err, const char *what)
{
	if (err < 0) {
		errno = -err;
		log_errno("%s", what);
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------------ */
/* host 端：bridge、IP 轉送、NAT                                            */
/* ------------------------------------------------------------------------ */

static int setup_bridge(int fd, struct in_addr gateway)
{
	int err, index;

	/* bridge 和它的位址可能已經被之前的容器建好了，EEXIST 不算錯誤 */
	err = nl_bridge_create(fd, NET_BRIDGE_NAME);
	if (err != -EEXIST && nl_check(err, "create bridge " NET_BRIDGE_NAME) < 0)
		return -1;

	index = (int)if_nametoindex(NET_BRIDGE_NAME);
	if (index == 0) {
		log_errno("find bridge " NET_BRIDGE_NAME);
		return -1;
	}

	err = nl_addr_add(fd, index, gateway, SUBNET_PREFIX);
	if (err != -EEXIST &&
	    nl_check(err, "add address to " NET_BRIDGE_NAME) < 0)
		return -1;

	return nl_check(nl_link_up(fd, index), "bring up " NET_BRIDGE_NAME);
}

/* 開啟 IP 轉送，host 才會把容器的封包轉到外部網路。這是整台機器的設定。 */
static void enable_forwarding(void)
{
	const char *path = "/proc/sys/net/ipv4/ip_forward";
	char value[8];

	if (read_file(path, value, sizeof(value)) > 0 && value[0] == '1')
		return;
	if (write_file(path, "1") < 0)
		log_errno("warning: could not enable %s", path);
}

/*
 * 確保一條 iptables 規則存在：先用 -C 檢查，沒有才加（-A 加在最後，
 * -I 插在最前面）。這樣重複執行 minibox 也不會加出一堆重複的規則。
 */
static int ensure_rule(const char *table, const char *chain,
		       const char *const spec[], bool insert)
{
	const char *argv[24];
	int n = 0, i, rc;

	argv[n++] = "iptables";
	argv[n++] = "-w"; /* 等待其他程式釋放 iptables 的鎖 */
	argv[n++] = "-t";
	argv[n++] = table;
	argv[n++] = "-C";
	argv[n++] = chain;
	for (i = 0; spec[i] && n < 23; i++)
		argv[n++] = spec[i];
	argv[n] = NULL;

	rc = run_command(argv, true);
	if (rc == 0)
		return 0; /* 規則已經存在 */
	if (rc < 0 || rc == 127)
		return -1; /* 沒有 iptables 可以用 */

	argv[4] = insert ? "-I" : "-A";
	return (run_command(argv, false) == 0) ? 0 : -1;
}

static void setup_nat(void)
{
	/* 從容器網段出去、但不是往 bridge 的封包：來源位址換成 host 的 */
	static const char *const masquerade[] = {
		"-s", NET_SUBNET, "!", "-o", NET_BRIDGE_NAME,
		"-j", "MASQUERADE", NULL,
	};
	/* 允許容器往外的封包，以及外部回應容器的封包通過轉送 */
	static const char *const forward_out[] = {
		"-i", NET_BRIDGE_NAME, "-j", "ACCEPT", NULL,
	};
	static const char *const forward_in[] = {
		"-o", NET_BRIDGE_NAME, "-m", "conntrack",
		"--ctstate", "RELATED,ESTABLISHED", "-j", "ACCEPT", NULL,
	};

	if (ensure_rule("nat", "POSTROUTING", masquerade, false) < 0 ||
	    ensure_rule("filter", "FORWARD", forward_out, true) < 0 ||
	    ensure_rule("filter", "FORWARD", forward_in, true) < 0)
		log_error("warning: could not set up NAT with iptables; "
			  "containers can only reach each other and the host");
}

/* ------------------------------------------------------------------------ */
/* IP 分配                                                                  */
/* ------------------------------------------------------------------------ */

/*
 * 每個分配出去的 IP 對應 <state>/network/leases/<IP> 一個檔案，內容是
 * 持有它的 minibox 的 PID。用 O_EXCL 建檔，兩個 minibox 同時搶同一個 IP
 * 也只有一個會成功。minibox 被 kill -9 時來不及刪檔，所以如果紀錄裡的
 * PID 已經不存在，就把那個 IP 收回來。
 */
static bool lease_is_stale(const char *path)
{
	char buf[64];
	long pid;

	if (read_file(path, buf, sizeof(buf)) < 0)
		return false;
	pid = strtol(buf, NULL, 10);
	if (pid <= 0)
		return true;
	return kill((pid_t)pid, 0) < 0 && errno == ESRCH;
}

static int allocate_ip(struct network *net, bool rootless, const char *id)
{
	char base[PATH_MAX], dir[PATH_MAX], ip[INET_ADDRSTRLEN];
	struct in_addr addr;
	unsigned int host;
	bool retried = false;
	int fd, n;

	if (state_dir(rootless, base) < 0)
		return -1;
	n = snprintf(dir, sizeof(dir), "%s/network/leases", base);
	if (n < 0 || n >= (int)sizeof(dir)) {
		log_error("state directory path too long");
		return -1;
	}
	if (mkdir_p(dir, 0700) < 0) {
		log_errno("create %s", dir);
		return -1;
	}

	for (host = FIRST_HOST; host <= LAST_HOST; host++) {
		addr.s_addr = (net->gateway.s_addr & htonl(~0u << 8)) |
			      htonl(host);
		inet_ntop(AF_INET, &addr, ip, sizeof(ip));
		n = snprintf(net->lease, sizeof(net->lease), "%s/%s", dir, ip);
		if (n < 0 || n >= (int)sizeof(net->lease)) {
			log_error("lease path too long");
			return -1;
		}

		fd = open(net->lease, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
			  0600);
		if (fd >= 0) {
			dprintf(fd, "%d %s\n", (int)getpid(), id);
			close(fd);
			net->ip = addr;
			return 0;
		}
		if (errno != EEXIST) {
			log_errno("create %s", net->lease);
			return -1;
		}
		/* 被佔用：如果持有者已經不在了，收回來再試一次同一個 IP */
		if (!retried && lease_is_stale(net->lease) &&
		    unlink(net->lease) == 0) {
			retried = true;
			host--;
			continue;
		}
		retried = false;
	}

	net->lease[0] = '\0';
	log_error("no free IP address left in " NET_SUBNET);
	return -1;
}

/* ------------------------------------------------------------------------ */
/* DNS                                                                      */
/* ------------------------------------------------------------------------ */

/*
 * 產生容器的 /etc/resolv.conf。
 *
 * host 模式和 host 共用網路，直接照抄 /etc/resolv.conf 就能用。
 * bridge 模式不行：Ubuntu 的 /etc/resolv.conf 指向 127.0.0.53（systemd-resolved），
 * 在容器自己的 netns 裡，127.0.0.53 是容器自己，所以要改用 systemd-resolved
 * 背後真正的 DNS 伺服器，並跳過 127.x 和 IPv6 位址（容器目前只有 IPv4）。
 */
static void build_resolv_conf(struct network *net)
{
	const char *path = "/etc/resolv.conf";
	bool host_mode = (net->mode == NET_HOST);
	char buf[4096], line[256], addr[64];
	struct in_addr tmp;
	char *p, *next;
	size_t used = 0;
	int servers = 0, n;

	net->resolv_conf[0] = '\0';
	if (!host_mode && access("/run/systemd/resolve/resolv.conf", R_OK) == 0)
		path = "/run/systemd/resolve/resolv.conf";
	if (read_file(path, buf, sizeof(buf)) < 0)
		buf[0] = '\0';

	for (p = buf; p && *p; p = next) {
		next = strchr(p, '\n');
		if (next)
			*next++ = '\0';

		if (sscanf(p, "nameserver %63s", addr) == 1) {
			if (!host_mode && (inet_pton(AF_INET, addr, &tmp) != 1 ||
					   strncmp(addr, "127.", 4) == 0))
				continue;
			servers++;
		} else if (!host_mode || (strncmp(p, "search ", 7) != 0 &&
					  strncmp(p, "options ", 8) != 0)) {
			continue;
		}

		n = snprintf(line, sizeof(line), "%s\n", p);
		if (n < 0 || n >= (int)sizeof(line))
			continue; /* 太長的行直接跳過，不要截斷 */
		if (used + (size_t)n >= sizeof(net->resolv_conf))
			break;
		memcpy(net->resolv_conf + used, line, (size_t)n + 1);
		used += (size_t)n;
	}

	if (!host_mode && servers == 0)
		snprintf(net->resolv_conf, sizeof(net->resolv_conf),
			 "nameserver 8.8.8.8\nnameserver 1.1.1.1\n");
}

/* ------------------------------------------------------------------------ */
/* 對外的函式                                                               */
/* ------------------------------------------------------------------------ */

int network_prepare(struct network *net, enum net_mode mode, bool rootless,
		    const char *id)
{
	int fd, ret;

	memset(net, 0, sizeof(*net));
	net->mode = mode;

	if (mode == NET_NONE)
		return 0;
	if (mode == NET_HOST) {
		build_resolv_conf(net);
		return 0;
	}

	/* bridge 模式要在 host 上建立網路裝置、改 iptables，只有 root 能做 */
	if (rootless) {
		log_error("--net bridge needs root (rootless mode cannot create "
			  "network devices on the host)");
		log_error("hint: use sudo, or --net host / --net none");
		return -1;
	}

	inet_pton(AF_INET, NET_GATEWAY, &net->gateway);
	net->prefix = SUBNET_PREFIX;
	snprintf(net->veth, sizeof(net->veth), "mbx%.8s", id);

	fd = nl_open();
	if (fd < 0)
		return nl_check(fd, "open netlink socket");
	ret = setup_bridge(fd, net->gateway);
	close(fd);
	if (ret < 0)
		return -1;

	enable_forwarding();
	setup_nat();
	build_resolv_conf(net);
	return allocate_ip(net, rootless, id);
}

int network_attach(const struct network *net, pid_t pid)
{
	int fd, veth, bridge, ret = -1;

	if (net->mode != NET_BRIDGE)
		return 0;

	fd = nl_open();
	if (fd < 0)
		return nl_check(fd, "open netlink socket");

	/* 一次建立一對 veth：host 端叫 mbxXXXXXXXX，另一端直接放進容器、叫 eth0 */
	if (nl_check(nl_veth_create(fd, net->veth, "eth0", pid),
		     "create veth pair") < 0)
		goto out;

	veth = (int)if_nametoindex(net->veth);
	bridge = (int)if_nametoindex(NET_BRIDGE_NAME);
	if (veth == 0 || bridge == 0) {
		log_errno("find %s / " NET_BRIDGE_NAME, net->veth);
		goto out;
	}

	if (nl_check(nl_link_set_master(fd, veth, bridge),
		     "attach veth to " NET_BRIDGE_NAME) < 0 ||
	    nl_check(nl_link_up(fd, veth), "bring up veth") < 0)
		goto out;
	ret = 0;
out:
	close(fd);
	return ret;
}

int network_setup_container(const struct network *net)
{
	int fd, lo, eth0, ret = -1;

	if (net->mode == NET_HOST)
		return 0;

	fd = nl_open();
	if (fd < 0)
		return nl_check(fd, "child: open netlink socket");

	/* 新的 network namespace 裡 lo 預設是關閉的，連 127.0.0.1 都不通 */
	lo = (int)if_nametoindex("lo");
	if (lo == 0 || nl_check(nl_link_up(fd, lo), "child: bring up lo") < 0)
		goto out;

	if (net->mode == NET_BRIDGE) {
		eth0 = (int)if_nametoindex("eth0");
		if (eth0 == 0) {
			log_errno("child: find eth0");
			goto out;
		}
		/* 順序：先給位址、啟用，閘道才在同一個網段裡，最後加預設路由 */
		if (nl_check(nl_addr_add(fd, eth0, net->ip, net->prefix),
			     "child: add address to eth0") < 0 ||
		    nl_check(nl_link_up(fd, eth0), "child: bring up eth0") < 0 ||
		    nl_check(nl_route_add_default(fd, eth0, net->gateway),
			     "child: add default route") < 0)
			goto out;
	}
	ret = 0;
out:
	close(fd);
	return ret;
}

/* 用新內容取代容器裡的檔案。先刪除，避免透過 symlink 寫到別的地方。 */
static int replace_file(const char *path, const char *content)
{
	size_t len = strlen(content);
	int fd;

	if (unlink(path) < 0 && errno != ENOENT) {
		log_errno("child: remove %s", path);
		return -1;
	}
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
		  0644);
	if (fd < 0) {
		log_errno("child: create %s", path);
		return -1;
	}
	if (write(fd, content, len) != (ssize_t)len) {
		log_errno("child: write %s", path);
		close(fd);
		return -1;
	}
	return close(fd);
}

int network_write_etc(const struct network *net, const char *hostname)
{
	char hosts[512], ip[INET_ADDRSTRLEN];

	/* 讓容器的 hostname 可以被解析（很多程式，例如 sudo，會查這個） */
	if (net->mode == NET_BRIDGE)
		inet_ntop(AF_INET, &net->ip, ip, sizeof(ip));
	else
		snprintf(ip, sizeof(ip), "127.0.1.1");
	snprintf(hosts, sizeof(hosts),
		 "127.0.0.1\tlocalhost\n::1\tlocalhost\n%s\t%s\n", ip, hostname);

	if (replace_file("/etc/hosts", hosts) < 0)
		return -1;
	if (net->resolv_conf[0] &&
	    replace_file("/etc/resolv.conf", net->resolv_conf) < 0)
		return -1;
	return 0;
}

void network_release(const struct network *net)
{
	if (net->mode == NET_BRIDGE && net->lease[0] && unlink(net->lease) < 0)
		log_errno("warning: could not release IP lease %s", net->lease);
}

void network_release_stale(bool rootless, const char *ip, const char *id)
{
	char base[PATH_MAX], path[PATH_MAX], buf[64];
	struct in_addr addr;
	const char *owner;
	int n;

	/* ip 來自紀錄檔，確認它真的是一個 IP，才不會組出奇怪的路徑 */
	if (inet_pton(AF_INET, ip, &addr) != 1 || state_dir(rootless, base) < 0)
		return;
	n = snprintf(path, sizeof(path), "%s/network/leases/%s", base, ip);
	if (n < 0 || n >= (int)sizeof(path) ||
	    read_file(path, buf, sizeof(buf)) < 0)
		return;

	/* 內容是 "<PID> <容器 ID>"：只刪除還屬於這個容器的紀錄 */
	owner = strchr(buf, ' ');
	if (owner && strncmp(owner + 1, id, strlen(id)) == 0 &&
	    unlink(path) < 0)
		log_errno("warning: could not release IP lease %s", path);
}
