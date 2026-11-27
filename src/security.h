#ifndef MINIBOX_SECURITY_H
#define MINIBOX_SECURITY_H

#include <stdbool.h>
#include <stdint.h>

/* 容器行程的權限限制。容器裡的 PID 1 和 exec 進去的行程都套用同一份。 */
struct security_opts {
	uint64_t caps;     /* 保留的 capability（見 caps.h） */
	bool seccomp;      /* 載入 seccomp 過濾器；--security-opt seccomp=unconfined 關掉 */
	bool no_new_privs; /* --security-opt no-new-privileges */
};

/* 預設值：docker 的 14 個 capability、開啟 seccomp。 */
void security_defaults(struct security_opts *sec);

/*
 * 解析 --security-opt 的值："seccomp=unconfined" 或 "no-new-privileges"。
 * 不認得時印出錯誤並回傳 -1。
 */
int security_parse_opt(const char *opt, struct security_opts *sec);

/*
 * 在 exec 容器的指令之前呼叫：限制 capability、設定 no_new_privs、載入
 * seccomp 過濾器。之後這個行程（和它的子孫）就再也拿不回這些權限。
 */
int security_apply(const struct security_opts *sec);

#endif /* MINIBOX_SECURITY_H */
