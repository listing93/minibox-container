/*
 * secprobe.c - 測試用的小程式：直接發出系統呼叫，印出結果。
 * 給 tests/test_security.sh 檢查 seccomp 過濾器用。
 *
 * 用法：secprobe <測試>...
 *
 *   keyctl      keyctl(KEYCTL_GET_KEYRING_ID)
 *   clone-user  clone(CLONE_NEWUSER)：建立新的 user namespace
 *   fork        clone(SIGCHLD)：一般的 fork
 *   clone3      clone3()
 *   io_uring    io_uring_setup()
 *   i386        用 int $0x80 走 i386 的入口呼叫 getpid（x86_64）
 *   x32         用 x32 ABI 的編號呼叫 getpid（x86_64）
 *
 * 每個測試印一行「<測試> <結果>」，結果是 OK 或 errno 的名稱（例如 EPERM）。
 * 被 seccomp 殺掉時什麼都不會印，行程以 SIGSYS 結束。
 */
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *errno_name(int err)
{
	static char buf[16];

	switch (err) {
	case EPERM:  return "EPERM";
	case ENOSYS: return "ENOSYS";
	case EACCES: return "EACCES";
	case EINVAL: return "EINVAL";
	case ENOMEM: return "ENOMEM";
	case EFAULT: return "EFAULT";
	}
	snprintf(buf, sizeof(buf), "E%d", err);
	return buf;
}

static void report(const char *test, long ret)
{
	printf("%s %s\n", test, ret < 0 ? errno_name(errno) : "OK");
	fflush(stdout);
}

/* 用 clone 系統呼叫建立子行程；子行程立刻結束 */
static long do_clone(unsigned long flags)
{
	long pid = syscall(SYS_clone, flags | SIGCHLD, 0, 0, 0, 0);

	if (pid == 0)
		_exit(0);
	if (pid > 0)
		waitpid((pid_t)pid, NULL, 0);
	return pid;
}

static long do_clone3(void)
{
#ifdef SYS_clone3
	/* struct clone_args 第 0 版：8 個 64 位元欄位，[4] 是 exit_signal */
	uint64_t args[8] = { 0 };
	long pid;

	args[4] = SIGCHLD;
	pid = syscall(SYS_clone3, args, sizeof(args));
	if (pid == 0)
		_exit(0);
	if (pid > 0)
		waitpid((pid_t)pid, NULL, 0);
	return pid;
#else
	errno = ENOSYS;
	return -1;
#endif
}

static long do_io_uring(void)
{
#ifdef SYS_io_uring_setup
	uint64_t params[16] = { 0 }; /* struct io_uring_params 是 120 bytes */
	long fd = syscall(SYS_io_uring_setup, 1, params);

	if (fd >= 0)
		close((int)fd);
	return fd;
#else
	errno = ENOSYS;
	return -1;
#endif
}

static long do_i386(void)
{
#ifdef __x86_64__
	long ret;

	/* eax = 20 是 i386 的 getpid（x86_64 的 20 是 writev） */
	__asm__ volatile("int $0x80"
			 : "=a"(ret)
			 : "a"(20L)
			 : "memory", "cc", "r8", "r9", "r10", "r11");
	if (ret < 0) {
		errno = (int)-ret;
		return -1;
	}
	return ret;
#else
	errno = ENOSYS;
	return -1;
#endif
}

int main(int argc, char **argv)
{
	int i;

	/* 被 seccomp 殺掉時不要產生 core dump */
	prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);

	for (i = 1; i < argc; i++) {
		const char *t = argv[i];

		if (strcmp(t, "keyctl") == 0)
			/* KEYCTL_GET_KEYRING_ID (0), KEY_SPEC_SESSION_KEYRING (-3) */
			report(t, syscall(SYS_keyctl, 0, -3, 0));
		else if (strcmp(t, "clone-user") == 0)
			report(t, do_clone(CLONE_NEWUSER));
		else if (strcmp(t, "fork") == 0)
			report(t, do_clone(0));
		else if (strcmp(t, "clone3") == 0)
			report(t, do_clone3());
		else if (strcmp(t, "io_uring") == 0)
			report(t, do_io_uring());
		else if (strcmp(t, "i386") == 0)
			report(t, do_i386());
		else if (strcmp(t, "x32") == 0)
			report(t, syscall(0x40000000 | 39)); /* x32 的 getpid */
		else {
			fprintf(stderr, "secprobe: unknown test \"%s\"\n", t);
			return 2;
		}
	}
	return 0;
}
