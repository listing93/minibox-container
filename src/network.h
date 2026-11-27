#ifndef MINIBOX_NETWORK_H
#define MINIBOX_NETWORK_H

#include <limits.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <sys/types.h>

/* 網路模式（--net）。 */
enum net_mode {
	NET_NONE,   /* 自己的 network namespace，只有 lo（預設，最安全） */
	NET_HOST,   /* 和 host 共用網路 */
	NET_BRIDGE, /* 自己的 netns + veth 接到 bridge，經過 NAT 連外（需要 root） */
};

#define NET_BRIDGE_NAME "minibox0"
#define NET_SUBNET      "10.200.0.0/24"
#define NET_GATEWAY     "10.200.0.1"

struct network {
	enum net_mode mode;
	struct in_addr ip;         /* bridge：容器的 IP */
	struct in_addr gateway;    /* bridge：預設閘道（bridge 的 IP） */
	int prefix;                /* bridge：網段長度 */
	char veth[IF_NAMESIZE];    /* bridge：host 端 veth 的名稱 */
	char lease[PATH_MAX];      /* bridge：IP 分配紀錄檔，容器結束時刪除 */
	char resolv_conf[512];     /* 寫進容器的 /etc/resolv.conf，空字串表示不寫 */
};

/* 把 "none" / "host" / "bridge" 轉成 enum net_mode。不認得回傳 -1。 */
int network_parse_mode(const char *name, enum net_mode *mode);

/*
 * 父行程在 clone() 之前呼叫：依模式做好 host 端的準備。
 * bridge 模式會建立 bridge、開啟轉送、設定 NAT、分配 IP。
 */
int network_prepare(struct network *net, enum net_mode mode, bool rootless,
		    const char *id);

/* 父行程在 clone() 之後、放行子行程之前呼叫：建立 veth 並接上 bridge。 */
int network_attach(const struct network *net, pid_t pid);

/* 子行程在自己的 network namespace 裡呼叫：啟用 lo，設定 eth0、IP、路由。 */
int network_setup_container(const struct network *net);

/* 子行程在 pivot_root 之後呼叫（只限 --rootfs）：寫入 /etc/hosts、/etc/resolv.conf。 */
int network_write_etc(const struct network *net, const char *hostname);

/* 容器結束後父行程呼叫：釋放 IP。veth 會隨著容器的 netns 一起消失。 */
void network_release(const struct network *net);

/*
 * rm 清理 dead 的容器時呼叫（minibox 被 kill -9，沒機會呼叫 network_release）：
 * 如果 ip 的分配紀錄還屬於容器 id，就刪除它。
 */
void network_release_stale(bool rootless, const char *ip, const char *id);

#endif /* MINIBOX_NETWORK_H */
