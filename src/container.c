/*
 * container.c - 建立容器行程並等待它結束。
 *
 * M1 流程：
 *
 *   父行程（minibox，在 host 上）          子行程（在新的 namespace 裡）
 *   -----------------------------          -----------------------------
 *   pipe2()
 *   clone(CLONE_NEWUTS|NEWPID|NEWNS) ----> child_main()
 *                                            關閉 pipe 的寫入端
 *                                            prctl(PR_SET_PDEATHSIG)
 *   [rootless] 寫入 uid_map / gid_map        read() 阻塞等待 ...
 *   [有限制] 移進 cgroup（cgroup.c）
 *   [bridge] 建立 veth 接上 bridge（network.c）
 *   寫 1 個 byte 到 pipe ----------------->  ... read() 返回：開始！
 *   忽略 SIGINT / SIGQUIT                    sethostname()
 *        |                                   設定自己的網路（lo、eth0）
 *   waitpid()                                把 "/" 設成 private
 *        |                                   [--rootfs] 掛載 overlay（overlay.c）
 *        |                                              切換根目錄（rootfs.c）
 *        |                                   [否則] 重新掛載 /proc
 *        ^                                   execvp(指令)
 *        +------------ 結束狀態 -------------+
 *
 * 這條 pipe 是一次性的「可以開始了」訊號。如果父行程在寫入之前就失敗
 * （或掛掉），子行程的 read() 會讀到 EOF，子行程就直接結束，什麼都不執行。
 */
#include "container.h"
#include "network.h"
#include "overlay.h"
#include "rootfs.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHILD_STACK_SIZE (1024 * 1024)

/* 使用獨立 rootfs 時容器內的 PATH（和 docker 的預設值相同）。 */
#define CONTAINER_PATH \
	"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

struct child_args {
	const struct container_config *cfg;
	const struct overlay *overlay; /* 有 --rootfs 時才有，否則是 NULL */
	const struct network *net;     /* 網路設定（父行程已經準備好） */
	int sync_fd[2]; /* [0]：讀取端（子行程用），[1]：寫入端（父行程用） */
};

/* ------------------------------------------------------------------------ */
/* 子行程：在新的 PID namespace 裡是 PID 1。                                */
/* ------------------------------------------------------------------------ */

/* 阻塞直到父行程表示設定完成。收到「開始」訊號時回傳 0。 */
static int wait_for_parent(int fd)
{
	char byte;
	ssize_t n;

	do {
		n = read(fd, &byte, 1);
	} while (n < 0 && errno == EINTR);

	if (n < 0)
		log_errno("child: read sync pipe");
	return (n == 1) ? 0 : -1;
}

static int setup_mounts(const struct child_args *args)
{
	/*
	 * systemd 把 "/" 掛載成 MS_SHARED，掛載事件會在 namespace 之間傳播。
	 * 如果不做這一步，下面重新掛載 /proc 時也會把 host 的 /proc 換掉。
	 * MS_PRIVATE 會切斷整棵掛載樹的傳播關係。
	 */
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0) {
		log_errno("child: make / private");
		return -1;
	}

	/*
	 * 有指定 rootfs：先把 rootfs（和 --layer）疊成 overlay（M4），再把
	 * 合併後的目錄當成新的根（M2）。rootfs 本身永遠不會被修改。
	 */
	if (args->overlay) {
		if (overlay_mount(args->overlay) < 0)
			return -1;
		return rootfs_enter(args->overlay->merged);
	}

	/*
	 * 沒有 rootfs：沿用 host 的檔案系統，只換掉 /proc（M1）。
	 * /proc 顯示的是「掛載它的行程」所在的 PID namespace，所以重新掛一個
	 * procfs，`ps` 這類工具就只看得到容器裡的行程。
	 * 旗標要和 host 的 /proc 一致（rootless 模式下這是必要條件）。
	 */
	if (mount("proc", "/proc", "proc",
		  MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) < 0) {
		log_errno("child: mount /proc");
		return -1;
	}
	return 0;
}

/*
 * 使用獨立 rootfs 時，host 的環境變數（例如 PATH 裡的 /snap/bin）在容器裡
 * 沒有意義，所以換成一組乾淨的預設值，做法和 docker 類似。只保留 TERM，
 * 讓 vi、clear 這類程式知道終端機的類型。
 */
static int setup_env(const struct container_config *cfg)
{
	const char *term = getenv("TERM");
	char *term_copy = term ? strdup(term) : NULL;

	if (clearenv() != 0) {
		log_error("child: clearenv failed");
		return -1;
	}
	if (setenv("PATH", CONTAINER_PATH, 1) < 0 ||
	    setenv("HOME", "/root", 1) < 0 ||
	    setenv("HOSTNAME", cfg->hostname, 1) < 0 ||
	    (term_copy && setenv("TERM", term_copy, 1) < 0)) {
		log_errno("child: setenv");
		return -1;
	}
	return 0;
}

static int child_main(void *arg)
{
	struct child_args *args = arg;
	const struct container_config *cfg = args->cfg;

	/* 關掉自己複製到的寫入端，否則父行程掛掉時 read() 永遠等不到 EOF。 */
	close(args->sync_fd[1]);

	/* 如果 minibox（父行程）掛掉，容器也跟著結束。 */
	if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0) {
		log_errno("child: prctl(PR_SET_PDEATHSIG)");
		return MINIBOX_EXIT_FAILURE;
	}

	if (wait_for_parent(args->sync_fd[0]) < 0)
		return MINIBOX_EXIT_FAILURE;
	close(args->sync_fd[0]);

	if (sethostname(cfg->hostname, strlen(cfg->hostname)) < 0) {
		log_errno("child: sethostname(\"%s\")", cfg->hostname);
		return MINIBOX_EXIT_FAILURE;
	}

	/* 在自己的 network namespace 裡設定 lo、eth0、IP 和路由 */
	if (network_setup_container(args->net) < 0)
		return MINIBOX_EXIT_FAILURE;

	if (setup_mounts(args) < 0)
		return MINIBOX_EXIT_FAILURE;

	/* 已經切換到容器的根目錄：寫入容器自己的 /etc/hosts 和 resolv.conf */
	if (args->overlay && network_write_etc(args->net, cfg->hostname) < 0)
		return MINIBOX_EXIT_FAILURE;

	if (cfg->rootfs && setup_env(cfg) < 0)
		return MINIBOX_EXIT_FAILURE;

	execvp(cfg->argv[0], cfg->argv);

	/* 只有 exec 失敗才會執行到這裡。結束碼和 shell 的慣例一樣。 */
	log_errno("exec \"%s\"", cfg->argv[0]);
	return (errno == ENOENT) ? 127 : 126;
}

/* ------------------------------------------------------------------------ */
/* 父行程：留在 host 上。                                                    */
/* ------------------------------------------------------------------------ */

/*
 * Rootless 模式：把容器裡的 root（0）對應到 host 上我們自己的 uid/gid。
 * 寫入之前，子行程在它的 user namespace 裡是 "nobody"（65534）。
 */
static int write_id_maps(pid_t pid)
{
	char path[64], map[64];

	snprintf(path, sizeof(path), "/proc/%d/uid_map", (int)pid);
	snprintf(map, sizeof(map), "0 %u 1\n", (unsigned)geteuid());
	if (write_file(path, map) < 0) {
		log_errno("write %s", path);
		return -1;
	}

	/* 非特權行程在寫 gid_map 之前，必須先停用 setgroups(2)。 */
	snprintf(path, sizeof(path), "/proc/%d/setgroups", (int)pid);
	if (write_file(path, "deny") < 0) {
		log_errno("write %s", path);
		return -1;
	}

	snprintf(path, sizeof(path), "/proc/%d/gid_map", (int)pid);
	snprintf(map, sizeof(map), "0 %u 1\n", (unsigned)getegid());
	if (write_file(path, map) < 0) {
		log_errno("write %s", path);
		return -1;
	}
	return 0;
}

/* 等待容器結束，並把它的狀態轉成 shell 風格的結束碼。 */
static int wait_for_child(pid_t pid)
{
	struct sigaction ignore = { .sa_handler = SIG_IGN };
	struct sigaction old_int, old_quit;
	int status, ret = MINIBOX_EXIT_FAILURE;

	/*
	 * Ctrl+C 和 Ctrl+\ 會送給整個前景行程群組，容器也在裡面。
	 * 讓容器自己決定怎麼處理，父行程則繼續等待（和 system(3) 的做法一樣）。
	 * 這一步一定要在 clone() 之後做，不然容器也會繼承「忽略 SIGINT」。
	 */
	sigemptyset(&ignore.sa_mask);
	sigaction(SIGINT, &ignore, &old_int);
	sigaction(SIGQUIT, &ignore, &old_quit);

	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR) {
			log_errno("waitpid");
			goto out;
		}
	}

	if (WIFEXITED(status))
		ret = WEXITSTATUS(status);
	else if (WIFSIGNALED(status))
		ret = 128 + WTERMSIG(status);

out:
	sigaction(SIGINT, &old_int, NULL);
	sigaction(SIGQUIT, &old_quit, NULL);
	return ret;
}

/* 關閉 fd 並把它標成 -1，避免重複關閉。 */
static void close_fd(int *fd)
{
	if (*fd >= 0) {
		close(*fd);
		*fd = -1;
	}
}

int container_run(const struct container_config *cfg)
{
	struct child_args args = { .cfg = cfg, .sync_fd = { -1, -1 } };
	int flags = CLONE_NEWUTS | CLONE_NEWPID | CLONE_NEWNS | SIGCHLD;
	bool use_cgroup = cgroup_limits_enabled(&cfg->limits);
	bool cgroup_attached = false, net_prepared = false;
	char cg_parent[PATH_MAX], cg_path[PATH_MAX];
	char id[CONTAINER_ID_LEN + 1];
	struct overlay overlay;
	struct network net;
	int clone_errno, ret = MINIBOX_EXIT_FAILURE;
	void *stack;
	pid_t pid = -1;

	if (cfg->rootless)
		flags |= CLONE_NEWUSER;
	if (cfg->net_mode != NET_HOST)
		flags |= CLONE_NEWNET;

	if (random_id(id, CONTAINER_ID_LEN) < 0) {
		log_errno("generate container id");
		return MINIBOX_EXIT_FAILURE;
	}

	/* 有 rootfs 就準備 overlay 的目錄；從這裡開始，失敗都要走 out 清理。 */
	if (cfg->rootfs) {
		if (overlay_create(cfg->rootfs, cfg->layers, cfg->nlayers,
				   cfg->rootless, id, &overlay) < 0)
			return MINIBOX_EXIT_FAILURE;
		args.overlay = &overlay;
	}

	/* host 端的網路準備（bridge 模式：bridge、NAT、分配 IP） */
	if (network_prepare(&net, cfg->net_mode, cfg->rootless, id) < 0)
		goto out;
	net_prepared = true;
	args.net = &net;

	/* 在 clone() 之前準備好 cgroup 的父目錄（rootless 時會移動 minibox 自己）。 */
	if (use_cgroup &&
	    cgroup_prepare(&cfg->limits, cfg->rootless, cg_parent) < 0)
		goto out;

	if (pipe2(args.sync_fd, O_CLOEXEC) < 0) {
		log_errno("pipe2");
		goto out;
	}

	/* clone() 會讓子行程跑在自己的堆疊上。堆疊往低位址長，所以傳頂端。 */
	stack = mmap(NULL, CHILD_STACK_SIZE, PROT_READ | PROT_WRITE,
		     MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
	if (stack == MAP_FAILED) {
		log_errno("mmap child stack");
		goto out;
	}

	pid = clone(child_main, (char *)stack + CHILD_STACK_SIZE, flags, &args);
	clone_errno = errno;

	/*
	 * 沒有 CLONE_VM，子行程拿到的是一份獨立的位址空間副本（包含這塊堆疊），
	 * 所以父行程現在就可以釋放自己這份。
	 */
	munmap(stack, CHILD_STACK_SIZE);
	close_fd(&args.sync_fd[0]);

	if (pid < 0) {
		errno = clone_errno;
		log_errno("clone");
		if (clone_errno == EPERM)
			log_error("hint: run with sudo, or enable unprivileged "
				  "user namespaces for rootless mode");
		goto out;
	}

	if (cfg->rootless && write_id_maps(pid) < 0)
		goto abort_child;

	/* 子行程還卡在 pipe 上，這時把它移進 cgroup，它執行的每一步都受限制。 */
	if (use_cgroup) {
		if (cgroup_attach(cg_parent, pid, &cfg->limits, cg_path) < 0)
			goto abort_child;
		cgroup_attached = true;
	}

	/* 子行程的 network namespace 已經存在，把 veth 的一端放進去 */
	if (network_attach(&net, pid) < 0)
		goto abort_child;

	/* 設定完成：放行子行程。 */
	if (write(args.sync_fd[1], "1", 1) != 1) {
		log_errno("write sync pipe");
		goto abort_child;
	}
	close_fd(&args.sync_fd[1]);

	ret = wait_for_child(pid);
	if (cgroup_attached && cgroup_oom_killed(cg_path))
		log_error("container was killed by the OOM killer "
			  "(memory limit reached)");
	goto out;

abort_child:
	/* 不寫入就關掉 pipe：子行程讀到 EOF 會自己結束，再把它回收。 */
	close_fd(&args.sync_fd[1]);
	waitpid(pid, NULL, 0);
out:
	close_fd(&args.sync_fd[0]);
	close_fd(&args.sync_fd[1]);
	if (cgroup_attached)
		cgroup_destroy(cg_path);
	if (net_prepared)
		network_release(&net);
	if (args.overlay)
		overlay_destroy(args.overlay);
	return ret;
}
