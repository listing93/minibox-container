#ifndef MINIBOX_SECCOMP_H
#define MINIBOX_SECCOMP_H

#include <stdint.h>

/*
 * 載入 seccomp 過濾器，擋下容器用不到、又可能危害 host 的系統呼叫。
 * caps 是容器保留的 capability：有些系統呼叫在容器有對應的 capability
 * 時才放行（例如有 CAP_SYS_ADMIN 才能 mount），規則和 docker 的預設
 * profile 一樣。
 *
 * 過濾器會被之後 fork / exec 的所有行程繼承，而且不能拿掉。
 * 需要 CAP_SYS_ADMIN 或已經設定 no_new_privs。
 */
int seccomp_install(uint64_t caps);

#endif /* MINIBOX_SECCOMP_H */
