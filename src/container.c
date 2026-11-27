/*
 * container.c - 建立容器行程並等待它結束；在執行中的容器裡執行指令。
 *
 * container_run() 的流程：
 *
 *   父行程（minibox，在 host 上）          子行程（在新的 namespace 裡）
 *   -----------------------------          -----------------------------
 *   建立狀態紀錄（state.c）
 *   pipe2()
 *   clone(CLONE_NEWUTS|NEWPID|NEWNS) ----> child_main()
 *                                            關閉 pipe 的寫入端
 *                                            prctl(PR_SET_PDEATHSIG)
 *   [rootless] 寫入 uid_map / gid_map        read() 阻塞等待 ...
 *   [有限制] 移進 cgroup（cgroup.c）
 *   [bridge] 建立 veth 接上 bridge（network.c）
 *   寫 1 個 byte 到 pipe ----------------->  ... read() 返回：開始！
 *   紀錄改成 running                          sethostname()
 *   轉送 SIGTERM 等訊號給容器                 設定自己的網路（lo、eth0）
 *        |                                   把 "/" 設成 private
 *   waitpid()                                [--rootfs] 掛載 overlay（overlay.c）
 *        |                                              切換根目錄（rootfs.c）
 *        |                                   [否則] 重新掛載 /proc
 *        |                                   限制 capability、載入 seccomp
 *        |                                   （security.c）
 *        |                                   [-d] 輸出改寫到 log 檔
 *        ^                                   execvp(指令)
 *        +------------ 結束狀態 -------------+
 *   清理；紀錄改成 exited 或刪除
 *
 * 這條 pipe 是一次性的「可以開始了」訊號。如果父行程在寫入之前就失敗
 * （或掛掉），子行程的 read() 會讀到 EOF，子行程就直接結束，什麼都不執行。
 *
 * 背景執行（run -d）時，上面的父行程是 main.c fork 出來的「監控行程」。
 * 它多開一條 exec pipe（O_CLOEXEC）：子行程 exec 成功時 pipe 會自動關閉，
 * 監控行程讀到 EOF；失敗時子行程先寫入 1 個 byte。這樣監控行程能確定
 * 指令真的開始執行了，才把容器 ID 交給前景的 minibox。
 */
#include "container.h"
#include "image.h"
#include "network.h"
#include "overlay.h"
#include "rootfs.h"
#include "security.h"
#include "util.h"

#include <arpa/inet.h>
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHILD_STACK_SIZE (1024 * 1024)

/* 使用獨立 rootfs 時容器內的 PATH（和 docker 的預設值相同）。 */
#define CONTAINER_PATH \
	"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

struct child_args {
	const struct container_config *cfg;
	const struct overlay *overlay; /* 有 --rootfs 時才有，否則是 NULL */
	const struct network *net;     /* 網路設定（父行程已經準備好） */
	int sync_fd[2]; /* [0]：讀取端（子行程用），[1]：寫入端（父行程用） */
	int exec_fd[2]; /* -d：[0] 父行程讀，[1] 子行程持有；否則都是 -1 */
	int log_fd;     /* -d：容器的 stdout / stderr 要寫進的 log 檔；否則 -1 */
};

/* 關閉 fd 並把它標成 -1，避免重複關閉。 */
static void close_fd(int *fd)
{
	if (*fd >= 0) {
		close(*fd);
		*fd = -1;
	}
}

/*
 * 使用獨立 rootfs 時，host 的環境變數（例如 PATH 裡的 /snap/bin）在容器裡
 * 沒有意義，所以換成一組乾淨的值，做法和 docker 類似：
 *
 *   1. 映像檔設定裡的環境變數（--image，例如 PATH、LANG、PYTHON_VERSION）
 *   2. 映像檔沒有設定的話，PATH 和 HOME 用預設值
 *   3. HOSTNAME 一定是容器的 hostname；保留 TERM，讓 vi、clear 這類程式
 *      知道終端機的類型
 */
static int setup_env(const char *hostname, char *const *image_env)
{
	const char *term = getenv("TERM");
	char *term_copy = term ? strdup(term) : NULL;
	char *const *e;

	if (clearenv() != 0) {
		log_error("clearenv failed");
		return -1;
	}
	for (e = image_env; e && *e; e++) {
		/* putenv 直接使用這個字串；反正馬上就要 exec 了 */
		if (strchr(*e, '=') > *e && putenv(*e) != 0) {
			log_errno("putenv");
			return -1;
		}
	}
	if (setenv("PATH", CONTAINER_PATH, 0) < 0 ||
	    setenv("HOME", "/root", 0) < 0 ||
	    setenv("HOSTNAME", hostname, 1) < 0 ||
	    (term_copy && setenv("TERM", term_copy, 1) < 0)) {
		log_errno("setenv");
		return -1;
	}
	return 0;
}

/* 映像檔的工作目錄（WORKDIR）；不存在就建立，和 docker 一樣 */
static int enter_workdir(const char *dir)
{
	if (chdir(dir) == 0)
		return 0;
	if (errno == ENOENT && mkdir_p(dir, 0755) == 0 && chdir(dir) == 0)
		return 0;
	log_errno("child: working directory \"%s\"", dir);
	return -1;
}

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

/* 只有失敗時才會返回，回傳值就是子行程的結束碼。 */
static int child_main(struct child_args *args)
{
	const struct container_config *cfg = args->cfg;
	int saved_stderr = -1, err;

	/* 關掉自己複製到的寫入端，否則父行程掛掉時 read() 永遠等不到 EOF。 */
	close(args->sync_fd[1]);
	close_fd(&args->exec_fd[0]);
	if (cfg->ready_fd >= 0)
		close(cfg->ready_fd);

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

	if (cfg->rootfs && setup_env(cfg->hostname, cfg->env) < 0)
		return MINIBOX_EXIT_FAILURE;
	if (cfg->workdir && enter_workdir(cfg->workdir) < 0)
		return MINIBOX_EXIT_FAILURE;

	/* 最後一步：拿掉不需要的權限。在這之後就不能再 mount 或 sethostname 了 */
	if (security_apply(&cfg->security) < 0)
		return MINIBOX_EXIT_FAILURE;

	/*
	 * -d：指令的輸出寫進 log 檔（stdin 監控行程已經換成 /dev/null）。
	 * 先留一份原本的 stderr，exec 失敗時錯誤訊息才能印給使用者看。
	 */
	if (args->log_fd >= 0) {
		saved_stderr = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
		if (dup2(args->log_fd, STDOUT_FILENO) < 0 ||
		    dup2(args->log_fd, STDERR_FILENO) < 0) {
			log_errno("child: redirect output to the log file");
			return MINIBOX_EXIT_FAILURE;
		}
		close_fd(&args->log_fd);
	}

	execvp(cfg->argv[0], cfg->argv);

	/* 只有 exec 失敗才會執行到這裡。結束碼和 shell 的慣例一樣。 */
	err = errno;
	if (saved_stderr >= 0)
		dup2(saved_stderr, STDERR_FILENO);
	errno = err;
	log_errno("exec \"%s\"", cfg->argv[0]);
	return (err == ENOENT) ? 127 : 126;
}

/* clone() 的進入點。 */
static int child_entry(void *arg)
{
	struct child_args *args = arg;
	int ret = child_main(args);

	/* child_main() 返回代表指令沒有開始執行：告訴監控行程（-d） */
	if (args->exec_fd[1] >= 0 && write(args->exec_fd[1], "x", 1) < 0) {
		/* 監控行程已經不在了也沒關係，反正我們馬上就結束 */
	}
	return ret;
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

/* 收到的訊號要轉送給這個 PID（0 表示不轉送）。 */
static volatile sig_atomic_t forward_target;

static void forward_signal(int sig)
{
	int saved_errno = errno;

	if (forward_target > 0)
		kill((pid_t)forward_target, sig);
	errno = saved_errno;
}

/*
 * 等待 pid 結束，並把它的狀態轉成 shell 風格的結束碼。
 *
 * 等待期間收到的 SIGTERM、SIGHUP、SIGUSR1、SIGUSR2 會轉送給 pid。所以
 * `kill <minibox 的 PID>` 會讓容器自己決定怎麼結束，minibox 也能照常清理，
 * 而不是 minibox 先死、容器被 PDEATHSIG 連帶殺掉、留下一堆殘骸。
 *
 * interactive（前景執行）時，Ctrl+C 和 Ctrl+\ 會送給整個前景行程群組，
 * pid 本來就收得到，所以 minibox 自己忽略 SIGINT / SIGQUIT 繼續等
 * （和 system(3) 的做法一樣）；背景執行時這兩個訊號也一樣轉送。
 * 這一步一定要在 clone() / fork() 之後做，不然子行程也會繼承這些設定。
 */
static int wait_for_child(pid_t pid, bool interactive)
{
	static const int signals[] = {
		SIGTERM, SIGHUP, SIGUSR1, SIGUSR2, SIGINT, SIGQUIT,
	};
	struct sigaction act, old[ARRAY_SIZE(signals)];
	int status, ret = MINIBOX_EXIT_FAILURE;
	size_t i;

	forward_target = pid;
	for (i = 0; i < ARRAY_SIZE(signals); i++) {
		bool ignore = interactive &&
			      (signals[i] == SIGINT || signals[i] == SIGQUIT);

		memset(&act, 0, sizeof(act));
		sigemptyset(&act.sa_mask);
		act.sa_flags = SA_RESTART;
		act.sa_handler = ignore ? SIG_IGN : forward_signal;
		sigaction(signals[i], &act, &old[i]);
	}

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
	for (i = 0; i < ARRAY_SIZE(signals); i++)
		sigaction(signals[i], &old[i], NULL);
	forward_target = 0;
	return ret;
}

/* 把 argv 接成一行字串存進紀錄。控制字元換成空白，紀錄檔才不會被換行打亂。 */
static void join_command(char *out, size_t size, char *const *argv)
{
	size_t used = 0, i, j;

	for (i = 0; argv[i] && used + 1 < size; i++) {
		if (i > 0)
			out[used++] = ' ';
		for (j = 0; argv[i][j] && used + 1 < size; j++) {
			unsigned char c = (unsigned char)argv[i][j];

			out[used++] = (c < 0x20 || c == 0x7f) ? ' ' : (char)c;
		}
	}
	out[used] = '\0';
}

static int open_log(const struct container_state *st)
{
	char path[PATH_MAX];
	int fd;

	if (state_file(st, "log", path) < 0)
		return -1;
	fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC,
		  0600);
	if (fd < 0)
		log_errno("create %s", path);
	return fd;
}

/* -d：讀 exec pipe。讀到 EOF 代表 exec 成功（pipe 被 O_CLOEXEC 關掉了）。 */
static bool wait_for_exec(int fd)
{
	char byte;
	ssize_t n;

	do {
		n = read(fd, &byte, 1);
	} while (n < 0 && errno == EINTR);
	return n == 0;
}

/*
 * -d：指令已經開始執行。把 ID 交給前景的 minibox（它印出 ID 後就結束），
 * 之後監控行程自己的訊息（例如 OOM）也寫進 log 檔，不再印到終端機。
 */
static void report_started(const struct container_config *cfg,
			   const struct container_state *st, int log_fd)
{
	/* MSG_NOSIGNAL：前景的 minibox 如果已經被 Ctrl+C 掉，不要收到 SIGPIPE */
	if (send(cfg->ready_fd, st->id, CONTAINER_ID_LEN, MSG_NOSIGNAL) < 0) {
		/* 沒人等也沒關係，容器照樣在背景執行 */
	}
	close(cfg->ready_fd);
	dup2(log_fd, STDOUT_FILENO);
	dup2(log_fd, STDERR_FILENO);
}

int container_run(const struct container_config *cfg)
{
	struct child_args args = {
		.cfg = cfg,
		.sync_fd = { -1, -1 },
		.exec_fd = { -1, -1 },
		.log_fd = -1,
	};
	int flags = CLONE_NEWUTS | CLONE_NEWPID | CLONE_NEWNS | SIGCHLD;
	bool use_cgroup = cgroup_limits_enabled(&cfg->limits);
	bool cgroup_attached = false, net_prepared = false, exec_ok = false;
	char cg_parent[PATH_MAX], cg_path[PATH_MAX];
	struct container_state st;
	struct overlay overlay;
	struct network net;
	int clone_errno, ret = MINIBOX_EXIT_FAILURE;
	void *stack;
	pid_t pid = -1;

	if (cfg->rootless)
		flags |= CLONE_NEWUSER;
	if (cfg->net_mode != NET_HOST)
		flags |= CLONE_NEWNET;

	/* 狀態紀錄：ps、exec、stop 都靠它找到這個容器（M6） */
	memset(&st, 0, sizeof(st));
	if (cfg->name)
		snprintf(st.name, sizeof(st.name), "%s", cfg->name);
	join_command(st.command, sizeof(st.command), cfg->argv);
	st.detached = cfg->detach;
	st.autoremove = cfg->autoremove;
	st.rootfs = (cfg->rootfs != NULL);
	st.security = cfg->security;
	if (cfg->image)
		snprintf(st.image, sizeof(st.image), "%s", cfg->image);
	ret = state_create(cfg->rootless, &st);
	/* 紀錄裡已經寫了映像檔，rmi 會看到，可以放開映像檔倉庫的鎖了 */
	if (cfg->image_lock_fd >= 0)
		close(cfg->image_lock_fd);
	if (ret < 0)
		return MINIBOX_EXIT_FAILURE;
	ret = MINIBOX_EXIT_FAILURE;
	/* 從這裡開始，失敗都要走 out 清理 */

	if (cfg->detach) {
		args.log_fd = open_log(&st);
		if (args.log_fd < 0)
			goto out;
	}

	/* 有 rootfs 就在容器目錄裡準備 overlay 的目錄 */
	if (cfg->rootfs) {
		if (overlay_create(cfg->rootfs, cfg->layers, cfg->nlayers,
				   cfg->rootless, st.dir, &overlay) < 0)
			goto out;
		args.overlay = &overlay;
	}

	/* host 端的網路準備（bridge 模式：bridge、NAT、分配 IP） */
	if (network_prepare(&net, cfg->net_mode, cfg->rootless, st.id) < 0)
		goto out;
	net_prepared = true;
	args.net = &net;

	/* 在 clone() 之前準備好 cgroup 的父目錄（rootless 時會移動 minibox 自己）。 */
	if (use_cgroup &&
	    cgroup_prepare(&cfg->limits, cfg->rootless, cg_parent) < 0)
		goto out;

	if (pipe2(args.sync_fd, O_CLOEXEC) < 0 ||
	    (cfg->detach && pipe2(args.exec_fd, O_CLOEXEC) < 0)) {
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

	pid = clone(child_entry, (char *)stack + CHILD_STACK_SIZE, flags,
		    &args);
	clone_errno = errno;

	/*
	 * 沒有 CLONE_VM，子行程拿到的是一份獨立的位址空間副本（包含這塊堆疊
	 * 和 args），所以父行程現在就可以釋放自己這份，並關掉子行程用的 fd。
	 */
	munmap(stack, CHILD_STACK_SIZE);
	close_fd(&args.sync_fd[0]);
	close_fd(&args.exec_fd[1]);

	if (pid < 0) {
		errno = clone_errno;
		log_errno("clone");
		if (clone_errno == EPERM)
			log_error("hint: run with sudo, or enable unprivileged "
				  "user namespaces for rootless mode");
		goto out;
	}

	/* 子行程還卡在 pipe 上，一定活著：記下它的啟動時間（防 PID 重複使用） */
	st.pid = pid;
	if (proc_stat(pid, NULL, &st.pid_start) < 0) {
		log_errno("read /proc/%d/stat", (int)pid);
		goto abort_child;
	}

	if (cfg->rootless && write_id_maps(pid) < 0)
		goto abort_child;

	/* 子行程還卡在 pipe 上，這時把它移進 cgroup，它執行的每一步都受限制。 */
	if (use_cgroup) {
		if (cgroup_attach(cg_parent, pid, &cfg->limits, cg_path) < 0)
			goto abort_child;
		cgroup_attached = true;
		snprintf(st.cgroup, sizeof(st.cgroup), "%s", cg_path);
	}

	/* 子行程的 network namespace 已經存在，把 veth 的一端放進去 */
	if (network_attach(&net, pid) < 0)
		goto abort_child;
	if (cfg->net_mode == NET_BRIDGE)
		inet_ntop(AF_INET, &net.ip, st.ip, sizeof(st.ip));

	/* 紀錄改成 running：從現在開始 ps 看得到、exec / stop 找得到這個容器 */
	st.status = STATUS_RUNNING;
	if (state_save(&st) < 0)
		goto abort_child;

	/* 設定完成：放行子行程。 */
	if (write(args.sync_fd[1], "1", 1) != 1) {
		log_errno("write sync pipe");
		goto abort_child;
	}
	close_fd(&args.sync_fd[1]);

	if (cfg->detach) {
		exec_ok = wait_for_exec(args.exec_fd[0]);
		if (exec_ok)
			report_started(cfg, &st, args.log_fd);
	}

	ret = wait_for_child(pid, !cfg->detach);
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
	close_fd(&args.exec_fd[0]);
	close_fd(&args.exec_fd[1]);
	close_fd(&args.log_fd);
	if (cgroup_attached)
		cgroup_destroy(cg_path);
	if (net_prepared)
		network_release(&net);
	if (args.overlay)
		overlay_destroy(args.overlay);

	/*
	 * 背景容器：保留紀錄和 log，等使用者看完結果再用 rm 刪除。
	 * 前景容器、--rm、或指令根本沒開始執行：整個刪掉（像 docker run --rm）。
	 */
	if (cfg->detach && !cfg->autoremove && exec_ok) {
		st.status = STATUS_EXITED;
		st.exit_code = ret;
		st.cgroup[0] = '\0'; /* 已經刪掉了 */
		state_save(&st);
	} else {
		state_remove(&st);
	}
	return ret;
}

/* ------------------------------------------------------------------------ */
/* exec：在執行中的容器裡執行指令。                                          */
/* ------------------------------------------------------------------------ */

/*
 * 要加入的 namespace，順序有意義：
 *   - user 一定要第一個。rootless 時其他 namespace 都屬於容器的 user
 *     namespace，要先加入它、拿到裡面的權限，才能加入其他的。
 *   - mnt 放最後。加入之後根目錄就換成容器的，/proc 也變成容器的了。
 */
static const struct {
	const char *name;
	int type;
} exec_namespaces[] = {
	{ "user", CLONE_NEWUSER },
	{ "uts", CLONE_NEWUTS },
	{ "net", CLONE_NEWNET },
	{ "pid", CLONE_NEWPID },
	{ "mnt", CLONE_NEWNS },
};

/*
 * 開啟容器 PID 1 的某個 namespace。如果和自己是同一個（例如 --net host
 * 的 network namespace，或 root 模式下沒有 user namespace）就不用加入，
 * *fd 設成 -1。
 */
static int open_namespace(pid_t pid, const char *name, int *fd)
{
	char path[64], self[64];
	struct stat target, mine;

	snprintf(path, sizeof(path), "/proc/%d/ns/%s", (int)pid, name);
	snprintf(self, sizeof(self), "/proc/self/ns/%s", name);

	*fd = open(path, O_RDONLY | O_CLOEXEC);
	if (*fd < 0) {
		log_errno("open %s", path);
		return -1;
	}
	if (fstat(*fd, &target) < 0 || stat(self, &mine) < 0) {
		log_errno("stat %s namespace", name);
		close_fd(fd);
		return -1;
	}
	if (target.st_dev == mine.st_dev && target.st_ino == mine.st_ino)
		close_fd(fd);
	return 0;
}

int container_exec(const struct container_state *st, char **argv)
{
	int fds[ARRAY_SIZE(exec_namespaces)];
	int ret = MINIBOX_EXIT_FAILURE;
	char hostname[HOST_NAME_MAX + 1];
	struct image img;
	size_t i;
	pid_t pid;

	for (i = 0; i < ARRAY_SIZE(fds); i++)
		fds[i] = -1;

	/*
	 * 用映像檔建立的容器：exec 也用映像檔的環境變數和工作目錄。要在加入
	 * mount namespace 之前讀，之後就看不到 host 上的映像檔倉庫了。
	 */
	memset(&img, 0, sizeof(img));
	if (st->image[0] &&
	    image_load_digest(geteuid() != 0, st->image, &img) < 0) {
		log_error("cannot read the image of container %s", st->id);
		return MINIBOX_EXIT_FAILURE;
	}

	/* 先加入容器的 cgroup：之後 fork 的行程和容器受同樣的資源限制 */
	if (st->cgroup[0] && cgroup_join(st->cgroup, geteuid() != 0) < 0)
		goto out;

	/* 一次把 namespace 都開好：加入 mnt namespace 之後就看不到 host 的 /proc */
	for (i = 0; i < ARRAY_SIZE(exec_namespaces); i++) {
		if (open_namespace(st->pid, exec_namespaces[i].name,
				   &fds[i]) < 0)
			goto out;
	}

	/* 開好之後再確認一次：PID 1 還是原本那個行程，不是剛好拿到同一個 PID 的別人 */
	if (!state_process_alive(st->pid, st->pid_start)) {
		log_error("container %s is not running", st->id);
		goto out;
	}

	for (i = 0; i < ARRAY_SIZE(exec_namespaces); i++) {
		if (fds[i] < 0)
			continue;
		if (setns(fds[i], exec_namespaces[i].type) < 0) {
			log_errno("setns(%s)", exec_namespaces[i].name);
			goto out;
		}
		close_fd(&fds[i]);
	}
	if (chdir("/") < 0) {
		log_errno("chdir /");
		goto out;
	}

	/*
	 * setns(CLONE_NEWPID) 不會改變呼叫者自己所在的 PID namespace，只影響
	 * 之後 fork 出來的子行程，所以要再 fork 一次，指令才真的跑在容器裡。
	 */
	pid = fork();
	if (pid < 0) {
		log_errno("fork");
		goto out;
	}
	if (pid == 0) {
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (st->rootfs) {
			if (gethostname(hostname, sizeof(hostname)) < 0)
				hostname[0] = '\0';
			hostname[sizeof(hostname) - 1] = '\0';
			if (setup_env(hostname, img.env) < 0)
				_exit(MINIBOX_EXIT_FAILURE);
		}
		/* 工作目錄不在了（例如被容器刪掉）就留在 "/" */
		if (img.workdir && chdir(img.workdir) < 0) {
			/* 和 docker exec 不同，這裡不當成錯誤 */
		}
		/*
		 * setns() 加入 user namespace 時會拿到裡面的全部 capability，
		 * 過濾器也只有容器自己的行程有。不重新套用的話，exec 就成了
		 * 繞過所有限制的後門。
		 */
		if (security_apply(&st->security) < 0)
			_exit(MINIBOX_EXIT_FAILURE);
		execvp(argv[0], argv);
		log_errno("exec \"%s\"", argv[0]);
		_exit((errno == ENOENT) ? 127 : 126);
	}

	ret = wait_for_child(pid, true);
out:
	for (i = 0; i < ARRAY_SIZE(fds); i++)
		close_fd(&fds[i]);
	image_free(&img);
	return ret;
}
