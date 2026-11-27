/*
 * seccomp.c - 用 seccomp 過濾器擋下危險的系統呼叫。
 *
 * capabilities 管的是「root 能不能做某件事」，但有些系統呼叫根本不需要
 * capability 就能呼叫，例如非特權的 unshare(CLONE_NEWUSER)、keyctl、
 * io_uring。它們不一定能直接傷害 host，卻是很多 kernel 漏洞的入口。
 * seccomp 在系統呼叫進入 kernel 之前就把它擋下，是另一道獨立的防線。
 *
 * 過濾器是一段 classic BPF 程式。kernel 每次處理系統呼叫前執行它，它只
 * 看得到 struct seccomp_data：架構、系統呼叫編號、6 個參數暫存器的值
 * （看不到參數指向的記憶體），然後回傳「放行」、「回傳錯誤」或「殺掉」。
 *
 * 這裡的程式長這樣：
 *
 *   1. 架構不是 x86_64（或 aarch64）→ 殺掉
 *   2. [x86_64] 編號帶有 x32 的旗標   → 殺掉
 *   3. 編號在下面的表格裡，而且容器沒有對應的 capability → 回傳錯誤
 *      （大多是 EPERM）
 *   4. clone() 帶有建立 namespace 的旗標 → 回傳 EPERM
 *   5. 其他 → 放行
 *
 * 第 1、2 步很重要：x86_64 的行程也可以用 `int $0x80` 走 i386 的系統呼叫
 * 入口，而同一個編號在兩種 ABI 代表不同的系統呼叫。例如 unshare 在
 * x86_64 是 272，在 i386 是 310（x86_64 的 310 則是 process_vm_readv）。
 * 只比對編號的黑名單，換個入口就繞過了，所以不認得的 ABI 一律殺掉。
 *
 * docker 的預設 profile 是白名單（只放行三百多個），這裡用黑名單，
 * 比較短也比較好說明，但新的 kernel 加了新的危險系統呼叫時要記得補上。
 */
#include "seccomp.h"
#include "util.h"

#include <errno.h>
#include <linux/audit.h>
#include <linux/capability.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(__x86_64__)
#define SECCOMP_ARCH AUDIT_ARCH_X86_64
#elif defined(__aarch64__)
#define SECCOMP_ARCH AUDIT_ARCH_AARCH64
#else
#error "minibox's seccomp filter supports x86_64 and aarch64 only"
#endif

#ifndef __X32_SYSCALL_BIT
#define __X32_SYSCALL_BIT 0x40000000
#endif

/* Linux 4.14 之前沒有「殺掉整個行程」，只能殺掉發出呼叫的 thread */
#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS SECCOMP_RET_KILL
#endif

/* args[0] 的低 32 位元（BPF 一次只能讀 32 位元） */
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define ARG0_LOW offsetof(struct seccomp_data, args[0])
#else
#define ARG0_LOW (offsetof(struct seccomp_data, args[0]) + 4)
#endif

/*
 * clone() 的這些旗標會建立新的 namespace。CLONE_NEWTIME 不在裡面：它的
 * 值 0x80 和 clone() 的結束訊號欄位重疊，只能透過 unshare / clone3 使用。
 */
#define CLONE_NS_FLAGS                                                   \
	(CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWUSER |     \
	 CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWCGROUP)

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#define NEVER (-1)

struct rule {
	int nr;  /* 系統呼叫的編號 */
	int cap; /* 容器有這個 capability 時放行；NEVER 表示一律擋下 */
	int err; /* 擋下時回傳的 errno */
};

static const struct rule rules[] = {
	/* 影響整台機器：重開機、換 kernel、載入 kernel module、改系統時間 */
	{ __NR_reboot,            CAP_SYS_BOOT,        EPERM },
	{ __NR_kexec_load,        CAP_SYS_BOOT,        EPERM },
#ifdef __NR_kexec_file_load
	{ __NR_kexec_file_load,   CAP_SYS_BOOT,        EPERM },
#endif
	{ __NR_init_module,       CAP_SYS_MODULE,      EPERM },
	{ __NR_finit_module,      CAP_SYS_MODULE,      EPERM },
	{ __NR_delete_module,     CAP_SYS_MODULE,      EPERM },
	{ __NR_settimeofday,      CAP_SYS_TIME,        EPERM },
	{ __NR_clock_settime,     CAP_SYS_TIME,        EPERM },
	{ __NR_clock_adjtime,     CAP_SYS_TIME,        EPERM },
	{ __NR_adjtimex,          CAP_SYS_TIME,        EPERM },
	{ __NR_acct,              CAP_SYS_PACCT,       EPERM },
	{ __NR_swapon,            CAP_SYS_ADMIN,       EPERM },
	{ __NR_swapoff,           CAP_SYS_ADMIN,       EPERM },
	{ __NR_syslog,            CAP_SYSLOG,          EPERM },
#ifdef __NR_iopl
	{ __NR_iopl,              CAP_SYS_RAWIO,       EPERM },
	{ __NR_ioperm,            CAP_SYS_RAWIO,       EPERM },
#endif

	/*
	 * 建立或加入 namespace、掛載檔案系統。尤其是非特權的 user namespace：
	 * 不需要任何 capability 就能建立，進去之後就是「root」，可以碰到很多
	 * 平常碰不到的 kernel 程式碼，是近年很多提權漏洞的起點。
	 *
	 * clone3() 的旗標放在記憶體裡的 struct，seccomp 讀不到，沒辦法只擋
	 * 建立 namespace 的那種，所以整個回傳 ENOSYS（「kernel 不支援」）。
	 * glibc 看到 ENOSYS 會改用舊的 clone()，它的旗標在暫存器裡，下面檢查得到。
	 */
	{ __NR_unshare,           CAP_SYS_ADMIN,       EPERM },
	{ __NR_setns,             CAP_SYS_ADMIN,       EPERM },
#ifdef __NR_clone3
	{ __NR_clone3,            CAP_SYS_ADMIN,       ENOSYS },
#endif
	{ __NR_mount,             CAP_SYS_ADMIN,       EPERM },
	{ __NR_umount2,           CAP_SYS_ADMIN,       EPERM },
	{ __NR_pivot_root,        CAP_SYS_ADMIN,       EPERM },
#ifdef __NR_fsopen
	{ __NR_fsopen,            CAP_SYS_ADMIN,       EPERM },
	{ __NR_fsconfig,          CAP_SYS_ADMIN,       EPERM },
	{ __NR_fsmount,           CAP_SYS_ADMIN,       EPERM },
	{ __NR_fspick,            CAP_SYS_ADMIN,       EPERM },
	{ __NR_open_tree,         CAP_SYS_ADMIN,       EPERM },
	{ __NR_move_mount,        CAP_SYS_ADMIN,       EPERM },
#endif
#ifdef __NR_mount_setattr
	{ __NR_mount_setattr,     CAP_SYS_ADMIN,       EPERM },
#endif
	{ __NR_sethostname,       CAP_SYS_ADMIN,       EPERM },
	{ __NR_setdomainname,     CAP_SYS_ADMIN,       EPERM },
	{ __NR_quotactl,          CAP_SYS_ADMIN,       EPERM },
	{ __NR_fanotify_init,     CAP_SYS_ADMIN,       EPERM },
	{ __NR_name_to_handle_at, CAP_SYS_ADMIN,       EPERM },
	/* 用 file handle 開檔可以繞過路徑檢查，打開容器根目錄以外的檔案
	 * （2014 年有名的 "shocker" 容器逃脫） */
	{ __NR_open_by_handle_at, CAP_DAC_READ_SEARCH, EPERM },

	/* kernel 的 keyring 沒有 namespace 隔離，容器之間會互相看到 */
	{ __NR_keyctl,            NEVER,               EPERM },
	{ __NR_add_key,           NEVER,               EPERM },
	{ __NR_request_key,       NEVER,               EPERM },

	/* 攻擊面很大、常被用來攻擊 kernel 的功能 */
	{ __NR_bpf,               CAP_SYS_ADMIN,       EPERM },
	{ __NR_perf_event_open,   CAP_SYS_ADMIN,       EPERM },
	/* 可以讓 kernel 在存取記憶體時停住，常被用來穩定觸發 race condition */
	{ __NR_userfaultfd,       CAP_SYS_PTRACE,      EPERM },
#ifdef __NR_io_uring_setup
	{ __NR_io_uring_setup,    NEVER,               EPERM },
	{ __NR_io_uring_enter,    NEVER,               EPERM },
	{ __NR_io_uring_register, NEVER,               EPERM },
#endif
};

static bool allowed(const struct rule *r, uint64_t caps)
{
	return r->cap != NEVER && (caps & ((uint64_t)1 << r->cap));
}

int seccomp_install(uint64_t caps)
{
	struct sock_filter insns[ARRAY_SIZE(rules) * 2 + 16];
	struct sock_fprog prog;
	unsigned short n = 0;
	size_t i;

#define ADD(insn) (insns[n++] = (struct sock_filter)insn)

	/* 1. 架構不對就殺掉 */
	ADD(BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
		     offsetof(struct seccomp_data, arch)));
	ADD(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SECCOMP_ARCH, 1, 0));
	ADD(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS));

	/* 之後都比對系統呼叫的編號 */
	ADD(BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
		     offsetof(struct seccomp_data, nr)));

#ifdef __x86_64__
	/* 2. x32 ABI 和 x86_64 共用架構代碼，只差編號上的這個位元 */
	ADD(BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, __X32_SYSCALL_BIT, 0, 1));
	ADD(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS));
#endif

	/* 3. 表格：編號相同就回傳錯誤，不同就跳過下一行 */
	for (i = 0; i < ARRAY_SIZE(rules); i++) {
		if (allowed(&rules[i], caps))
			continue;
		ADD(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, rules[i].nr, 0, 1));
		ADD(BPF_STMT(BPF_RET | BPF_K,
			     SECCOMP_RET_ERRNO | (rules[i].err & SECCOMP_RET_DATA)));
	}

	/* 4. clone()：fork 和建立 thread 都會用到，只擋建立 namespace 的旗標 */
	if (!(caps & ((uint64_t)1 << CAP_SYS_ADMIN))) {
		ADD(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_clone, 0, 3));
		ADD(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ARG0_LOW));
		ADD(BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, CLONE_NS_FLAGS, 0, 1));
		ADD(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM));
	}

	/* 5. 其他都放行 */
	ADD(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
#undef ADD

	prog.len = n;
	prog.filter = insns;
	if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog) < 0) {
		log_errno("seccomp(SECCOMP_SET_MODE_FILTER)");
		return -1;
	}
	return 0;
}
