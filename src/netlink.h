#ifndef MINIBOX_NETLINK_H
#define MINIBOX_NETLINK_H

#include <netinet/in.h>
#include <sys/types.h>

/*
 * 用 rtnetlink 設定網路的最小工具組（就是 `ip` 指令底層用的介面）。
 * 所有函式都作用在「呼叫者目前所在的 network namespace」。
 * 成功回傳 0；失敗回傳負的 errno（例如 -EEXIST），不會自己印錯誤訊息。
 */

/* 開一個 NETLINK_ROUTE socket。失敗回傳負的 errno。 */
int nl_open(void);

/* ip link add NAME type bridge */
int nl_bridge_create(int fd, const char *name);

/* ip link add HOST type veth peer name PEER netns PEER_PID */
int nl_veth_create(int fd, const char *host, const char *peer, pid_t peer_pid);

/* ip link set dev <ifindex> up */
int nl_link_up(int fd, int ifindex);

/* ip link set dev <ifindex> master <master_index> */
int nl_link_set_master(int fd, int ifindex, int master_index);

/* ip addr add ADDR/PREFIX dev <ifindex> */
int nl_addr_add(int fd, int ifindex, struct in_addr addr, int prefix);

/* ip route add default via GATEWAY dev <ifindex> */
int nl_route_add_default(int fd, int ifindex, struct in_addr gateway);

#endif /* MINIBOX_NETLINK_H */
