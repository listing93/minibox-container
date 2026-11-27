/*
 * security.c - 在 exec 容器的指令之前，把行程的權限收緊。
 *
 * 順序有講究：
 *
 *   1. caps_limit()       縮小 bounding set、清空 ambient set
 *                         （需要 CAP_SETPCAP，這時候還有）
 *   2. no_new_privs       [--security-opt no-new-privileges]
 *   3. seccomp_install()  載入過濾器。沒有 no_new_privs 時 kernel 要求呼叫者
 *                         有 CAP_SYS_ADMIN，所以一定要在第 4 步之前
 *   4. caps_set()         effective / permitted 縮小成要保留的那些
 *   5. execvp()           由呼叫者執行。過濾器沒有擋 capset、prctl、execve，
 *                         第 4、5 步才做得到
 *
 * 做完之後就回不去了：bounding set 只能減少，seccomp 過濾器不能拿掉，
 * no_new_privs 不能關掉，而且全部都會被 fork / exec 出來的行程繼承。
 */
#include "security.h"
#include "caps.h"
#include "seccomp.h"
#include "util.h"

#include <string.h>
#include <sys/prctl.h>

void security_defaults(struct security_opts *sec)
{
	sec->caps = caps_default();
	sec->seccomp = true;
	sec->no_new_privs = false;
}

int security_parse_opt(const char *opt, struct security_opts *sec)
{
	if (strcmp(opt, "seccomp=unconfined") == 0) {
		sec->seccomp = false;
		return 0;
	}
	if (strcmp(opt, "no-new-privileges") == 0 ||
	    strcmp(opt, "no-new-privileges=true") == 0) {
		sec->no_new_privs = true;
		return 0;
	}
	log_error("invalid --security-opt \"%s\" (seccomp=unconfined or "
		  "no-new-privileges)", opt);
	return -1;
}

int security_apply(const struct security_opts *sec)
{
	if (caps_limit(sec->caps) < 0)
		return -1;

	/*
	 * no_new_privs：exec setuid 程式（例如 su）或有 file capability 的
	 * 程式時，不會因此拿到更多權限。docker 預設不開，因為會讓 su、sudo
	 * 這類程式失效。
	 */
	if (sec->no_new_privs && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) {
		log_errno("prctl(PR_SET_NO_NEW_PRIVS)");
		return -1;
	}

	if (sec->seccomp && seccomp_install(sec->caps) < 0)
		return -1;

	return caps_set(sec->caps);
}
