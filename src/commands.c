/*
 * commands.c - 管理容器的子指令（M6）：ps、exec、logs、stop、rm。
 *
 * 這些指令都不需要和負責容器的 minibox（監控行程）溝通，而是讀 state.c
 * 的紀錄找到容器，再直接操作 kernel 提供的介面：
 *
 *   ps    列出紀錄，用 /proc 確認行程還在不在
 *   exec  用紀錄裡的 PID 找到 /proc/<pid>/ns/ 底下的 namespace，
 *         setns() 加入後執行指令
 *   logs  印出背景容器的 log 檔
 *   stop  送 SIGTERM 給容器的 PID 1，逾時再送 SIGKILL，等監控行程清理完
 *   rm    刪除已經結束的容器（-f：先用 SIGKILL 停掉）
 *
 * 映像檔的 pull、images、rmi 只是 image.c 的薄包裝。
 */
#include "commands.h"
#include "cgroup.h"
#include "container.h"
#include "image.h"
#include "network.h"
#include "registry.h"
#include "state.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define POLL_MS          50     /* 等容器停止時多久檢查一次 */
#define KILL_TIMEOUT_MS  10000  /* 送出 SIGKILL 之後最多等多久 */
#define DEFAULT_STOP_SEC 10     /* stop 預設等 SIGTERM 生效的秒數（和 docker 相同） */
#define PS_COMMAND_WIDTH 40     /* ps 的 COMMAND 欄最多顯示幾個字元 */

#define PS_FORMAT "%-12s  %-16s  %-12s  %-7s  %-12s  %-16s  %s\n"

static bool rootless(void)
{
	return geteuid() != 0;
}

/* 每個子指令都支援 -h / --help。 */
#define HELP_OPTION { "help", no_argument, NULL, 'h' }

/* ------------------------------------------------------------------------ */
/* 等待與停止                                                                */
/* ------------------------------------------------------------------------ */

/* 等監控行程結束（容器結束後它會清理完才結束）。逾時回傳 false。 */
static bool wait_for_monitor(const struct container_state *st, long timeout_ms)
{
	long waited;

	for (waited = 0;; waited += POLL_MS) {
		if (!state_process_alive(st->monitor, st->monitor_start))
			return true;
		if (waited >= timeout_ms)
			return false;
		sleep_ms(POLL_MS);
	}
}

/* 送 SIGKILL 給容器，等監控行程清理完。 */
static int kill_container(const struct container_state *st)
{
	if (state_process_kill(st->pid, st->pid_start, SIGKILL) < 0) {
		log_errno("kill container %s", st->id);
		return -1;
	}
	if (!wait_for_monitor(st, KILL_TIMEOUT_MS)) {
		log_error("container %s did not stop", st->id);
		return -1;
	}
	return 0;
}

/*
 * 先送 SIGTERM，讓容器有機會自己收尾；timeout_ms 內沒結束再送 SIGKILL。
 *
 * 注意 PID 1 的特性：kernel 不會把「預設動作」的訊號送給 namespace 的
 * init，所以沒有自己處理 SIGTERM 的 PID 1（例如 sleep）會忽略它，只能等
 * 逾時後用 SIGKILL。docker stop 也是一樣。
 */
static int stop_container(const struct container_state *st, long timeout_ms)
{
	switch (state_status(st)) {
	case STATUS_RUNNING:
		break;
	case STATUS_CREATED:
		log_error("container %s is still starting", st->id);
		return -1;
	default:
		return 0; /* 已經停止了 */
	}

	if (state_process_kill(st->pid, st->pid_start, SIGTERM) < 0) {
		log_errno("kill container %s", st->id);
		return -1;
	}
	if (wait_for_monitor(st, timeout_ms))
		return 0;
	return kill_container(st);
}

/* ------------------------------------------------------------------------ */
/* ps                                                                        */
/* ------------------------------------------------------------------------ */

static void ps_usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  minibox ps [options]\n"
		"\n"
		"List running containers.\n"
		"\n"
		"Options:\n"
		"  -a, --all     also show containers that have exited\n"
		"  -q, --quiet   only print container IDs\n"
		"  -h, --help    show this help\n");
}

/* 例如 "5 seconds ago"、"1 hour ago"。 */
static void format_age(long long created, char *buf, size_t size)
{
	static const struct {
		long long seconds;
		const char *unit;
	} units[] = {
		{ 86400, "day" }, { 3600, "hour" }, { 60, "minute" },
		{ 1, "second" },
	};
	long long age = (long long)time(NULL) - created, n;
	size_t i = 0;

	if (age < 0)
		age = 0;
	while (i < 3 && age < units[i].seconds)
		i++;
	n = age / units[i].seconds;
	snprintf(buf, size, "%lld %s%s ago", n, units[i].unit,
		 (n == 1) ? "" : "s");
}

/* 太長的指令截斷成 "前面的部分..."。 */
static void shorten(char *out, size_t size, const char *command)
{
	if (strlen(command) <= PS_COMMAND_WIDTH)
		snprintf(out, size, "%s", command);
	else
		snprintf(out, size, "%.*s...", PS_COMMAND_WIDTH - 3, command);
}

int cmd_ps(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "all", no_argument, NULL, 'a' },
		{ "quiet", no_argument, NULL, 'q' },
		HELP_OPTION,
		{ NULL, 0, NULL, 0 },
	};
	struct container_state *list;
	char status[32], pid[16], age[32], command[PS_COMMAND_WIDTH + 1];
	bool all = false, quiet = false;
	enum container_status s;
	size_t n, i;
	int opt;

	while ((opt = getopt_long(argc, argv, "+aqh", opts, NULL)) != -1) {
		switch (opt) {
		case 'a':
			all = true;
			break;
		case 'q':
			quiet = true;
			break;
		case 'h':
			ps_usage(stdout);
			return 0;
		default:
			ps_usage(stderr);
			return 2;
		}
	}
	if (optind < argc) {
		log_error("ps: unexpected argument \"%s\"", argv[optind]);
		return 2;
	}

	if (state_list(rootless(), &list, &n) < 0)
		return 1;

	if (!quiet)
		printf(PS_FORMAT, "CONTAINER ID", "NAME", "STATUS", "PID", "IP",
		       "CREATED", "COMMAND");
	for (i = 0; i < n; i++) {
		const struct container_state *st = &list[i];

		s = state_status(st);
		if (!all && s != STATUS_RUNNING && s != STATUS_CREATED)
			continue;
		if (quiet) {
			puts(st->id);
			continue;
		}

		if (s == STATUS_EXITED)
			snprintf(status, sizeof(status), "exited (%d)",
				 st->exit_code);
		else
			snprintf(status, sizeof(status), "%s",
				 state_status_name(s));
		if (s == STATUS_RUNNING)
			snprintf(pid, sizeof(pid), "%d", (int)st->pid);
		else
			snprintf(pid, sizeof(pid), "-");
		format_age(st->created, age, sizeof(age));
		shorten(command, sizeof(command), st->command);

		printf(PS_FORMAT, st->id, st->name[0] ? st->name : "-", status,
		       pid, (s == STATUS_RUNNING && st->ip[0]) ? st->ip : "-",
		       age, command);
	}
	free(list);
	return 0;
}

/* ------------------------------------------------------------------------ */
/* exec                                                                      */
/* ------------------------------------------------------------------------ */

static void exec_usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  minibox exec <container> <command> [args...]\n"
		"\n"
		"Run <command> inside a running container: in its namespaces,\n"
		"its root filesystem and its cgroup.\n");
}

int cmd_exec(int argc, char **argv)
{
	static const struct option opts[] = {
		HELP_OPTION,
		{ NULL, 0, NULL, 0 },
	};
	struct container_state st;
	int opt;

	while ((opt = getopt_long(argc, argv, "+h", opts, NULL)) != -1) {
		if (opt == 'h') {
			exec_usage(stdout);
			return 0;
		}
		exec_usage(stderr);
		return 2;
	}
	if (argc - optind < 2) {
		log_error("exec: need a container and a command");
		exec_usage(stderr);
		return 2;
	}

	if (state_find(rootless(), argv[optind], &st) < 0)
		return MINIBOX_EXIT_FAILURE;
	if (state_status(&st) != STATUS_RUNNING) {
		log_error("container %s is not running", argv[optind]);
		return MINIBOX_EXIT_FAILURE;
	}
	return container_exec(&st, &argv[optind + 1]);
}

/* ------------------------------------------------------------------------ */
/* logs                                                                      */
/* ------------------------------------------------------------------------ */

static void logs_usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  minibox logs [options] <container>\n"
		"\n"
		"Show the output of a container started with run -d.\n"
		"\n"
		"Options:\n"
		"  -f, --follow   keep printing new output until the container"
		" exits\n"
		"  -h, --help     show this help\n");
}

static int write_all(int fd, const char *buf, size_t len)
{
	ssize_t n;

	while (len > 0) {
		n = write(fd, buf, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return -1;
		buf += n;
		len -= (size_t)n;
	}
	return 0;
}

int cmd_logs(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "follow", no_argument, NULL, 'f' },
		HELP_OPTION,
		{ NULL, 0, NULL, 0 },
	};
	struct container_state st;
	char path[PATH_MAX], buf[8192];
	bool follow = false, last_read = false;
	int opt, fd, ret = 0;
	ssize_t n;

	while ((opt = getopt_long(argc, argv, "+fh", opts, NULL)) != -1) {
		switch (opt) {
		case 'f':
			follow = true;
			break;
		case 'h':
			logs_usage(stdout);
			return 0;
		default:
			logs_usage(stderr);
			return 2;
		}
	}
	if (argc - optind != 1) {
		log_error("logs: need exactly one container");
		logs_usage(stderr);
		return 2;
	}

	if (state_find(rootless(), argv[optind], &st) < 0 ||
	    state_file(&st, "log", path) < 0)
		return 1;
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		if (errno == ENOENT)
			log_error("container %s has no logs (only containers "
				  "started with run -d have logs)",
				  argv[optind]);
		else
			log_errno("open %s", path);
		return 1;
	}

	for (;;) {
		n = read(fd, buf, sizeof(buf));
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			log_errno("read %s", path);
			ret = 1;
			break;
		}
		if (n > 0) {
			if (write_all(STDOUT_FILENO, buf, (size_t)n) < 0) {
				ret = 1;
				break;
			}
			continue;
		}

		/* 讀到檔尾 */
		if (!follow || last_read)
			break;
		/* 容器結束了（監控行程不在了）就再讀最後一次，把剩下的印完 */
		if (!state_process_alive(st.monitor, st.monitor_start))
			last_read = true;
		else
			sleep_ms(100);
	}
	close(fd);
	return ret;
}

/* ------------------------------------------------------------------------ */
/* stop                                                                      */
/* ------------------------------------------------------------------------ */

static void stop_usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  minibox stop [options] <container>...\n"
		"\n"
		"Send SIGTERM to the container's main process, and SIGKILL if\n"
		"it is still running after the timeout.\n"
		"\n"
		"Options:\n"
		"  -t, --time SECONDS   timeout before SIGKILL (default: %d)\n"
		"  -h, --help           show this help\n",
		DEFAULT_STOP_SEC);
}

int cmd_stop(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "time", required_argument, NULL, 't' },
		HELP_OPTION,
		{ NULL, 0, NULL, 0 },
	};
	struct container_state st;
	long timeout = DEFAULT_STOP_SEC;
	int opt, ret = 0;
	char *end;

	while ((opt = getopt_long(argc, argv, "+t:h", opts, NULL)) != -1) {
		switch (opt) {
		case 't':
			errno = 0;
			timeout = strtol(optarg, &end, 10);
			if (errno || end == optarg || *end != '\0' ||
			    timeout < 0 || timeout > 86400) {
				log_error("invalid --time \"%s\"", optarg);
				return 2;
			}
			break;
		case 'h':
			stop_usage(stdout);
			return 0;
		default:
			stop_usage(stderr);
			return 2;
		}
	}
	if (optind >= argc) {
		log_error("stop: need at least one container");
		stop_usage(stderr);
		return 2;
	}

	for (; optind < argc; optind++) {
		if (state_find(rootless(), argv[optind], &st) < 0 ||
		    stop_container(&st, timeout * 1000) < 0) {
			ret = 1;
			continue;
		}
		puts(argv[optind]);
	}
	return ret;
}

/* ------------------------------------------------------------------------ */
/* rm                                                                        */
/* ------------------------------------------------------------------------ */

static void rm_usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  minibox rm [options] <container>...\n"
		"\n"
		"Remove stopped containers and their logs.\n"
		"\n"
		"Options:\n"
		"  -f, --force   kill running containers first\n"
		"  -h, --help    show this help\n");
}

/*
 * 監控行程被 kill -9 之類的方式殺掉，沒機會清理。容器本身已經被
 * PDEATHSIG 帶走，overlay 也隨著容器的 mount namespace 消失了，剩下
 * host 上的 cgroup 目錄和 IP 分配紀錄要在這裡收拾（容器目錄由呼叫者刪除）。
 */
static void cleanup_dead(const struct container_state *st)
{
	if (strncmp(st->cgroup, "/sys/fs/cgroup/", 15) == 0)
		cgroup_destroy(st->cgroup);
	if (st->ip[0])
		network_release_stale(rootless(), st->ip, st->id);
}

static int remove_container(const struct container_state *st, bool force)
{
	enum container_status s = state_status(st);

	if (s == STATUS_RUNNING || s == STATUS_CREATED) {
		if (!force) {
			log_error("container %s is running; stop it first or "
				  "use rm -f", st->id);
			return -1;
		}
		if (s == STATUS_RUNNING) {
			/* 監控行程會照常清理；有些紀錄（前景、--rm）它會自己刪掉 */
			if (kill_container(st) < 0)
				return -1;
		} else {
			/* 還在建立，沒有 PID 1 可以殺：殺掉監控行程，容器會被
			 * PDEATHSIG 帶走，剩下的當成 dead 處理 */
			if (state_process_kill(st->monitor, st->monitor_start,
					       SIGKILL) < 0 ||
			    !wait_for_monitor(st, KILL_TIMEOUT_MS)) {
				log_error("could not stop container %s", st->id);
				return -1;
			}
			s = STATUS_DEAD;
		}
	}

	if (s == STATUS_DEAD)
		cleanup_dead(st);
	state_remove(st);
	return 0;
}

int cmd_rm(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "force", no_argument, NULL, 'f' },
		HELP_OPTION,
		{ NULL, 0, NULL, 0 },
	};
	struct container_state st;
	bool force = false;
	int opt, ret = 0;

	while ((opt = getopt_long(argc, argv, "+fh", opts, NULL)) != -1) {
		switch (opt) {
		case 'f':
			force = true;
			break;
		case 'h':
			rm_usage(stdout);
			return 0;
		default:
			rm_usage(stderr);
			return 2;
		}
	}
	if (optind >= argc) {
		log_error("rm: need at least one container");
		rm_usage(stderr);
		return 2;
	}

	for (; optind < argc; optind++) {
		if (state_find(rootless(), argv[optind], &st) < 0 ||
		    remove_container(&st, force) < 0) {
			ret = 1;
			continue;
		}
		puts(argv[optind]);
	}
	return ret;
}

/* ------------------------------------------------------------------------ */
/* pull、images、rmi                                                         */
/* ------------------------------------------------------------------------ */

/* 只有 -h / --help 的子指令共用的選項解析。回傳 -1 表示繼續執行。 */
static int parse_help_only(int argc, char **argv, void (*usage)(FILE *))
{
	static const struct option opts[] = {
		HELP_OPTION,
		{ NULL, 0, NULL, 0 },
	};
	int opt;

	while ((opt = getopt_long(argc, argv, "+h", opts, NULL)) != -1) {
		if (opt == 'h') {
			usage(stdout);
			return 0;
		}
		usage(stderr);
		return 2;
	}
	return -1;
}

static void pull_usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  minibox pull <image>\n"
		"\n"
		"Download an image from a registry, for example:\n"
		"  minibox pull alpine\n"
		"  minibox pull python:3.12-alpine\n"
		"  minibox pull ghcr.io/<owner>/<image>:<tag>\n"
		"  minibox pull alpine@sha256:<digest>\n");
}

int cmd_pull(int argc, char **argv)
{
	int ret = parse_help_only(argc, argv, pull_usage);

	if (ret >= 0)
		return ret;
	if (argc - optind != 1) {
		log_error("pull: need exactly one image");
		pull_usage(stderr);
		return 2;
	}
	return image_pull(rootless(), argv[optind], stdout) == 0 ? 0 : 1;
}

static void images_usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  minibox images [-q]\n"
		"\n"
		"List downloaded images. SIZE is the compressed (download) size.\n"
		"\n"
		"Options:\n"
		"  -q, --quiet   only print image names\n"
		"  -h, --help    show this help\n");
}

#define IMAGES_FORMAT "%-36s  %-16s  %-12.12s  %-16s  %s\n"

/* docker 習慣的寫法：docker.io/library/alpine → alpine */
static void short_repo(const struct image_ref *ref, char *out, size_t size)
{
	if (strcmp(ref->domain, "docker.io") == 0) {
		if (strncmp(ref->repo, "library/", 8) == 0)
			snprintf(out, size, "%s", ref->repo + 8);
		else
			snprintf(out, size, "%s", ref->repo);
	} else {
		snprintf(out, size, "%s/%s", ref->domain, ref->repo);
	}
}

int cmd_images(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "quiet", no_argument, NULL, 'q' },
		HELP_OPTION,
		{ NULL, 0, NULL, 0 },
	};
	char repo[IMAGE_NAME_MAX], age[32], size[32];
	struct image_ref ref;
	struct image *list;
	bool quiet = false;
	size_t n, i;
	int opt;

	while ((opt = getopt_long(argc, argv, "+qh", opts, NULL)) != -1) {
		switch (opt) {
		case 'q':
			quiet = true;
			break;
		case 'h':
			images_usage(stdout);
			return 0;
		default:
			images_usage(stderr);
			return 2;
		}
	}
	if (image_list(rootless(), &list, &n) < 0)
		return 1;

	if (!quiet)
		printf(IMAGES_FORMAT, "REPOSITORY", "TAG", "IMAGE ID", "CREATED",
		       "SIZE");
	for (i = 0; i < n; i++) {
		if (quiet) {
			puts(list[i].name);
			continue;
		}
		if (ref_parse(list[i].name, &ref) < 0)
			continue;
		short_repo(&ref, repo, sizeof(repo));
		if (list[i].created)
			format_age(list[i].created, age, sizeof(age));
		else
			snprintf(age, sizeof(age), "-");
		snprintf(size, sizeof(size), "%.1f MB",
			 (double)list[i].size / (1024 * 1024));
		/* IMAGE ID 是設定檔 digest 的前 12 碼（去掉 "sha256:"） */
		printf(IMAGES_FORMAT, repo, ref.tag[0] ? ref.tag : "<none>",
		       list[i].config + 7, age, size);
	}
	image_free_list(list, n);
	return 0;
}

static void rmi_usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  minibox rmi <image>...\n"
		"\n"
		"Remove images. Layers that no other image uses are deleted.\n"
		"An image used by a container (even a stopped one) cannot be\n"
		"removed until the container is removed.\n");
}

int cmd_rmi(int argc, char **argv)
{
	int ret = parse_help_only(argc, argv, rmi_usage);

	if (ret >= 0)
		return ret;
	if (optind >= argc) {
		log_error("rmi: need at least one image");
		rmi_usage(stderr);
		return 2;
	}
	ret = 0;
	for (; optind < argc; optind++)
		if (image_remove(rootless(), argv[optind]) < 0)
			ret = 1;
	return ret;
}
