/*
 * netlink.c - 用 rtnetlink 設定網路介面、位址和路由（M5）。
 *
 * rtnetlink 是 kernel 提供的網路設定介面：程式透過一個 AF_NETLINK socket
 * 送出「請求訊息」，kernel 回一個 ACK（成功）或錯誤碼。`ip` 指令底層做的
 * 就是這件事。每個請求訊息的格式是：
 *
 *   struct nlmsghdr        訊息標頭：長度、類型（RTM_NEWLINK ...）、旗標
 *   struct ifinfomsg ...   這類訊息固定的內容（例如要改哪個介面）
 *   struct rtattr ...      一串「屬性」，每個是 (長度, 類型, 資料)
 *
 * 屬性可以巢狀：一個屬性的資料又是一串屬性。例如建立 veth 時，
 * 「另一端」的設定就包在 IFLA_LINKINFO → IFLA_INFO_DATA → VETH_INFO_PEER 裡。
 */
#include "netlink.h"

#include <errno.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>
#include <net/if.h>
#include <stdbool.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#define NL_BUF_SIZE 1024

/* 組裝中的一個請求訊息。buf 要對齊，才能直接當成 struct nlmsghdr 使用。 */
struct nl_req {
	char buf[NL_BUF_SIZE] __attribute__((aligned(NLMSG_ALIGNTO)));
	bool overflow; /* 空間不夠時設為 true，送出前檢查 */
};

static struct nlmsghdr *req_hdr(struct nl_req *req)
{
	return (struct nlmsghdr *)req->buf;
}

/* 開始一個新訊息，並預留 payload_len 位元組給固定內容（例如 ifinfomsg）。 */
static void *req_init(struct nl_req *req, int type, int flags,
		      size_t payload_len)
{
	struct nlmsghdr *h = req_hdr(req);

	memset(req, 0, sizeof(*req));
	h->nlmsg_len = NLMSG_LENGTH(payload_len);
	h->nlmsg_type = type;
	h->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | flags;
	return NLMSG_DATA(h);
}

/* 在訊息尾端加上原始資料（會補齊對齊）。回傳資料的起點，空間不夠回傳 NULL。 */
static void *req_append(struct nl_req *req, const void *data, size_t len)
{
	struct nlmsghdr *h = req_hdr(req);
	size_t start = NLMSG_ALIGN(h->nlmsg_len);
	char *dst = req->buf + start;

	if (start + NLMSG_ALIGN(len) > sizeof(req->buf)) {
		req->overflow = true;
		return NULL;
	}
	memset(dst, 0, NLMSG_ALIGN(len));
	if (data)
		memcpy(dst, data, len);
	h->nlmsg_len = start + NLMSG_ALIGN(len);
	return dst;
}

/* 加一個屬性。巢狀屬性可以傳 data = NULL、len = 0，之後再用 nest_end 補長度。 */
static struct rtattr *add_attr(struct nl_req *req, int type, const void *data,
			       size_t len)
{
	struct rtattr *rta = req_append(req, NULL, RTA_LENGTH(len));

	if (!rta)
		return NULL;
	rta->rta_type = type;
	rta->rta_len = RTA_LENGTH(len);
	if (len)
		memcpy(RTA_DATA(rta), data, len);
	return rta;
}

static void add_attr_str(struct nl_req *req, int type, const char *str)
{
	add_attr(req, type, str, strlen(str) + 1);
}

static void add_attr_u32(struct nl_req *req, int type, unsigned int value)
{
	add_attr(req, type, &value, sizeof(value));
}

static struct rtattr *nest_begin(struct nl_req *req, int type)
{
	return add_attr(req, type, NULL, 0);
}

/* 巢狀屬性的長度 = 從它開始到目前訊息結尾。 */
static void nest_end(struct nl_req *req, struct rtattr *nest)
{
	if (nest)
		nest->rta_len = req->buf + req_hdr(req)->nlmsg_len - (char *)nest;
}

/* 送出請求並等待 kernel 的回覆。回傳 0（ACK）或負的 errno。 */
static int nl_talk(int fd, struct nl_req *req)
{
	static unsigned int seq;
	struct nlmsghdr *h = req_hdr(req);
	struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
	struct iovec iov = { .iov_base = h, .iov_len = h->nlmsg_len };
	struct msghdr msg = {
		.msg_name = &kernel,
		.msg_namelen = sizeof(kernel),
		.msg_iov = &iov,
		.msg_iovlen = 1,
	};
	char reply[4096] __attribute__((aligned(NLMSG_ALIGNTO)));
	struct nlmsghdr *r;
	ssize_t len;

	if (req->overflow)
		return -ENOBUFS;

	h->nlmsg_seq = ++seq;
	if (sendmsg(fd, &msg, 0) < 0)
		return -errno;

	for (;;) {
		len = recv(fd, reply, sizeof(reply), 0);
		if (len < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		for (r = (struct nlmsghdr *)reply; NLMSG_OK(r, len);
		     r = NLMSG_NEXT(r, len)) {
			if (r->nlmsg_seq != h->nlmsg_seq)
				continue;
			if (r->nlmsg_type == NLMSG_ERROR) {
				/* error == 0 是 ACK，否則是負的 errno */
				struct nlmsgerr *err = NLMSG_DATA(r);

				return err->error;
			}
		}
	}
}

int nl_open(void)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);

	return (fd < 0) ? -errno : fd;
}

int nl_bridge_create(int fd, const char *name)
{
	struct nl_req req;
	struct rtattr *linkinfo;

	req_init(&req, RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL,
		 sizeof(struct ifinfomsg));
	add_attr_str(&req, IFLA_IFNAME, name);
	linkinfo = nest_begin(&req, IFLA_LINKINFO);
	add_attr_str(&req, IFLA_INFO_KIND, "bridge");
	nest_end(&req, linkinfo);
	return nl_talk(fd, &req);
}

int nl_veth_create(int fd, const char *host, const char *peer, pid_t peer_pid)
{
	struct ifinfomsg peer_info = { .ifi_family = AF_UNSPEC };
	struct rtattr *linkinfo, *data, *peer_nest;
	struct nl_req req;

	req_init(&req, RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL,
		 sizeof(struct ifinfomsg));
	add_attr_str(&req, IFLA_IFNAME, host);

	linkinfo = nest_begin(&req, IFLA_LINKINFO);
	add_attr_str(&req, IFLA_INFO_KIND, "veth");
	data = nest_begin(&req, IFLA_INFO_DATA);

	/* 另一端：一個 ifinfomsg，加上名稱，以及要放進哪個行程的 netns */
	peer_nest = nest_begin(&req, VETH_INFO_PEER);
	req_append(&req, &peer_info, sizeof(peer_info));
	add_attr_str(&req, IFLA_IFNAME, peer);
	add_attr_u32(&req, IFLA_NET_NS_PID, (unsigned int)peer_pid);
	nest_end(&req, peer_nest);

	nest_end(&req, data);
	nest_end(&req, linkinfo);
	return nl_talk(fd, &req);
}

int nl_link_up(int fd, int ifindex)
{
	struct nl_req req;
	struct ifinfomsg *ifi;

	ifi = req_init(&req, RTM_NEWLINK, 0, sizeof(*ifi));
	ifi->ifi_family = AF_UNSPEC;
	ifi->ifi_index = ifindex;
	ifi->ifi_flags = IFF_UP;
	ifi->ifi_change = IFF_UP; /* 只改 IFF_UP 這一個旗標 */
	return nl_talk(fd, &req);
}

int nl_link_set_master(int fd, int ifindex, int master_index)
{
	struct nl_req req;
	struct ifinfomsg *ifi;

	ifi = req_init(&req, RTM_NEWLINK, 0, sizeof(*ifi));
	ifi->ifi_family = AF_UNSPEC;
	ifi->ifi_index = ifindex;
	add_attr_u32(&req, IFLA_MASTER, (unsigned int)master_index);
	return nl_talk(fd, &req);
}

int nl_addr_add(int fd, int ifindex, struct in_addr addr, int prefix)
{
	struct nl_req req;
	struct ifaddrmsg *ifa;
	struct in_addr broadcast;
	unsigned int mask = prefix ? htonl(~0u << (32 - prefix)) : 0;

	ifa = req_init(&req, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL,
		       sizeof(*ifa));
	ifa->ifa_family = AF_INET;
	ifa->ifa_prefixlen = prefix;
	ifa->ifa_scope = RT_SCOPE_UNIVERSE;
	ifa->ifa_index = ifindex;

	broadcast.s_addr = addr.s_addr | ~mask;
	add_attr(&req, IFA_LOCAL, &addr, sizeof(addr));
	add_attr(&req, IFA_ADDRESS, &addr, sizeof(addr));
	add_attr(&req, IFA_BROADCAST, &broadcast, sizeof(broadcast));
	return nl_talk(fd, &req);
}

int nl_route_add_default(int fd, int ifindex, struct in_addr gateway)
{
	struct nl_req req;
	struct rtmsg *rtm;

	rtm = req_init(&req, RTM_NEWROUTE, NLM_F_CREATE | NLM_F_EXCL,
		       sizeof(*rtm));
	rtm->rtm_family = AF_INET;
	rtm->rtm_dst_len = 0; /* 目的地 0.0.0.0/0，也就是預設路由 */
	rtm->rtm_table = RT_TABLE_MAIN;
	rtm->rtm_protocol = RTPROT_BOOT;
	rtm->rtm_scope = RT_SCOPE_UNIVERSE;
	rtm->rtm_type = RTN_UNICAST;

	add_attr(&req, RTA_GATEWAY, &gateway, sizeof(gateway));
	add_attr_u32(&req, RTA_OIF, (unsigned int)ifindex);
	return nl_talk(fd, &req);
}
