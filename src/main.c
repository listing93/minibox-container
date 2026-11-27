/*
 * minibox - 用 C 寫的迷你 container runtime。
 *
 * 用法：
 *   minibox run [-d] [--name NAME] [--rm] [--hostname NAME]
 *               [--rootfs DIR [--layer DIR]...]
 *               [--memory SIZE] [--cpus N] [--pids N]
 *               [--net none|host|bridge] [--cap-add CAP] [--cap-drop CAP]
 *               [--security-opt OPT] <command> [args...]
 *   minibox ps | exec | logs | stop | rm ...（見 commands.c）
 */
#include "caps.h"
#include "commands.h"
#include "container.h"
#include "security.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define DEFAULT_HOSTNAME "minibox"

/* 只有長選項、沒有單一字母的選項 */
enum {
	OPT_NAME = 256,
	OPT_RM,
	OPT_CAP_ADD,
	OPT_CAP_DROP,
	OPT_SECURITY_OPT,
};

static void usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  minibox run [options] <command> [args...]\n"
		"                     run a command in a new container\n"
		"  minibox ps [-a] [-q]\n"
		"                     list containers\n"
		"  minibox exec <container> <command> [args...]\n"
		"                     run a command in a running container\n"
		"  minibox logs [-f] <container>\n"
		"                     show the output of a detached container\n"
		"  minibox stop [-t SECONDS] <container>...\n"
		"                     stop running containers\n"
		"  minibox rm [-f] <container>...\n"
		"                     remove stopped containers\n"
		"\n"
		"<container> is a container name, ID, or a unique prefix of "
		"an ID.\n"
		"Run 'minibox <command> --help' for the options of a "
		"command.\n");
}

static void run_usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  minibox run [options] <command> [args...]\n"
		"\n"
		"Run <command> in new UTS, PID and mount namespaces.\n"
		"\n"
		"Options:\n"
		"  -d, --detach          run in the background and print the"
		" container ID;\n"
		"                        the output goes to 'minibox logs'\n"
		"      --name NAME       give the container a name\n"
		"      --rm              remove a detached container when it"
		" exits\n"
		"                        (containers in the foreground are"
		" always removed)\n"
		"  -n, --hostname NAME   hostname inside the container"
		" (default: " DEFAULT_HOSTNAME ")\n"
		"  -r, --rootfs DIR      use DIR as the container's root"
		" filesystem\n"
		"  -l, --layer DIR       add DIR as a read-only layer on top of"
		" the rootfs\n"
		"                        (repeatable; later layers are on top)\n"
		"  -m, --memory SIZE     memory limit, e.g. 64m or 1g"
		" (swap disabled)\n"
		"  -c, --cpus N          CPU limit, e.g. 0.5 for half a CPU\n"
		"  -p, --pids N          maximum number of processes\n"
		"  -N, --net MODE        network: none (default, loopback only),\n"
		"                        host (share the host network) or\n"
		"                        bridge (own IP on " NET_BRIDGE_NAME
		" with NAT, root only)\n"
		"      --cap-add CAP     keep a capability that is dropped by"
		" default,\n"
		"                        e.g. NET_ADMIN or SYS_TIME; ALL for"
		" all of them\n"
		"      --cap-drop CAP    drop a capability; ALL to drop every"
		" one\n"
		"                        (both repeatable or comma-separated)\n"
		"      --security-opt OPT\n"
		"                        seccomp=unconfined: no seccomp filter\n"
		"                        no-new-privileges: setuid programs do"
		" not gain\n"
		"                        privileges\n"
		"  -h, --help            show this help\n"
		"\n"
		"With --rootfs, the container writes to a temporary overlayfs\n"
		"layer that is deleted when it exits; the rootfs and layers are\n"
		"never modified.\n"
		"\n"
		"Root in the container keeps only the 14 capabilities that"
		" docker keeps,\n"
		"and a seccomp filter blocks dangerous system calls such as"
		" unshare,\n"
		"mount, keyctl and kexec_load.\n"
		"\n"
		"When not started as root, minibox also creates a user namespace\n"
		"and maps your user to root inside the container (rootless mode).\n"
		"Resource limits use cgroups v2; in rootless mode they need a\n"
		"delegated cgroup:\n"
		"  systemd-run --user --scope -p Delegate=yes minibox run ...\n");
}

/*
 * 把 --rootfs / --layer 轉成絕對路徑並確認它是目錄。子行程會在別的目錄
 * 掛載 overlay、再 pivot_root，所以這裡一定要給絕對路徑。
 */
static const char *resolve_dir(const char *what, const char *arg)
{
	char resolved[PATH_MAX];
	struct stat st;
	char *copy;

	if (!realpath(arg, resolved)) {
		log_errno("%s \"%s\"", what, arg);
		return NULL;
	}
	if (stat(resolved, &st) < 0 || !S_ISDIR(st.st_mode)) {
		log_error("%s \"%s\" is not a directory", what, arg);
		return NULL;
	}
	copy = strdup(resolved);
	if (!copy)
		log_errno("strdup");
	return copy;
}

/* 解析記憶體大小："64m"、"1g"、"512k" 或純數字（位元組）。以 1024 為單位。 */
static int parse_size(const char *s, long long *out)
{
	long long value, mult = 1;
	char *end;

	errno = 0;
	value = strtoll(s, &end, 10);
	if (errno || end == s || value <= 0)
		return -1;

	switch (*end) {
	case '\0':
		break;
	case 'k': case 'K':
		mult = 1024LL;
		end++;
		break;
	case 'm': case 'M':
		mult = 1024LL * 1024;
		end++;
		break;
	case 'g': case 'G':
		mult = 1024LL * 1024 * 1024;
		end++;
		break;
	default:
		return -1;
	}
	if (*end != '\0' || value > LLONG_MAX / mult)
		return -1;

	*out = value * mult;
	return 0;
}

/* 解析 CPU 數量（可以有小數，例如 0.5），換算成 cpu.max 的配額（微秒）。 */
static int parse_cpus(const char *s, long *quota_us)
{
	double cpus;
	char *end;

	errno = 0;
	cpus = strtod(s, &end);
	/* 寫成 !(cpus > 0) 才能順便擋掉 NaN */
	if (errno || end == s || *end != '\0' || !(cpus > 0) || cpus > 1024)
		return -1;

	*quota_us = (long)(cpus * CGROUP_CPU_PERIOD_US + 0.5);
	/* kernel 規定配額至少 1000 微秒（也就是 0.01 顆 CPU） */
	return (*quota_us >= 1000) ? 0 : -1;
}

/* 解析正整數。 */
static int parse_positive(const char *s, long *out)
{
	long value;
	char *end;

	errno = 0;
	value = strtol(s, &end, 10);
	if (errno || end == s || *end != '\0' || value <= 0)
		return -1;

	*out = value;
	return 0;
}

/* 讀滿 len 個位元組，或讀到 EOF 為止。回傳讀到的位元組數。 */
static size_t read_full(int fd, char *buf, size_t len)
{
	size_t got = 0;
	ssize_t n;

	while (got < len) {
		n = read(fd, buf + got, len - got);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		got += (size_t)n;
	}
	return got;
}

/*
 * run -d：fork 出一個「監控行程」在背景建立容器、等它結束並清理，
 * 前景的 minibox 只等它回報容器 ID，印出來就結束。
 *
 *   前景 minibox                        監控行程
 *   ------------                        --------
 *   socketpair()
 *   fork() ---------------------------> setsid()：脫離終端機
 *   read() 等待 ...                      stdin 換成 /dev/null
 *                                       container_run()：建立容器 ...
 *        <----------- 容器 ID ---------- 指令開始執行
 *   印出 ID，結束                         輸出改寫到 log 檔，等容器結束
 *
 * 如果監控行程在指令開始執行前就失敗，錯誤訊息它已經印到終端機了，
 * 前景的 minibox 讀到 EOF，就回收它並傳回它的結束碼。
 */
static int run_detached(struct container_config *cfg)
{
	char id[CONTAINER_ID_LEN + 1];
	int sv[2], status, null_fd;
	pid_t pid;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) {
		log_errno("socketpair");
		return MINIBOX_EXIT_FAILURE;
	}

	fflush(NULL);
	pid = fork();
	if (pid < 0) {
		log_errno("fork");
		close(sv[0]);
		close(sv[1]);
		return MINIBOX_EXIT_FAILURE;
	}

	if (pid == 0) {
		/* 監控行程：自己一個 session，關掉終端機也不會收到 SIGHUP */
		close(sv[0]);
		setsid();
		null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
		if (null_fd >= 0) {
			dup2(null_fd, STDIN_FILENO);
			close(null_fd);
		}
		if (chdir("/") < 0) {
			/* 不影響執行，只是原本的目錄會一直被佔用 */
		}
		cfg->ready_fd = sv[1];
		exit(container_run(cfg));
	}

	close(sv[1]);
	if (read_full(sv[0], id, CONTAINER_ID_LEN) == CONTAINER_ID_LEN) {
		close(sv[0]);
		id[CONTAINER_ID_LEN] = '\0';
		printf("%s\n", id);
		return 0;
	}
	close(sv[0]);

	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return MINIBOX_EXIT_FAILURE;
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) != 0)
		return WEXITSTATUS(status);
	return MINIBOX_EXIT_FAILURE;
}

static int cmd_run(int argc, char **argv)
{
	static const struct option long_opts[] = {
		{ "detach",   no_argument,       NULL, 'd' },
		{ "name",     required_argument, NULL, OPT_NAME },
		{ "rm",       no_argument,       NULL, OPT_RM },
		{ "hostname", required_argument, NULL, 'n' },
		{ "rootfs",   required_argument, NULL, 'r' },
		{ "layer",    required_argument, NULL, 'l' },
		{ "memory",   required_argument, NULL, 'm' },
		{ "cpus",     required_argument, NULL, 'c' },
		{ "pids",     required_argument, NULL, 'p' },
		{ "net",      required_argument, NULL, 'N' },
		{ "cap-add",  required_argument, NULL, OPT_CAP_ADD },
		{ "cap-drop", required_argument, NULL, OPT_CAP_DROP },
		{ "security-opt", required_argument, NULL, OPT_SECURITY_OPT },
		{ "help",     no_argument,       NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	struct container_config cfg = {
		.hostname = DEFAULT_HOSTNAME,
		.rootless = (geteuid() != 0),
		.ready_fd = -1,
	};
	const char *rootfs_arg = NULL;
	const char *layer_args[CONTAINER_MAX_LAYERS];
	uint64_t cap_add = 0, cap_drop = 0;
	int opt, i;

	security_defaults(&cfg.security);

	/* 開頭的 "+"：遇到第一個非選項參數就停止解析，
	 * 所以 `minibox run ls -l` 裡的 "-l" 是給 ls 的，不是給 minibox。 */
	while ((opt = getopt_long(argc, argv, "+dn:r:l:m:c:p:N:h", long_opts,
				  NULL)) != -1) {
		switch (opt) {
		case 'd':
			cfg.detach = true;
			break;
		case OPT_NAME:
			if (!state_valid_name(optarg)) {
				log_error("invalid --name \"%s\" (letters, digits"
					  " and _.- only, starting with a letter"
					  " or digit, at most %d characters)",
					  optarg, STATE_NAME_MAX);
				return 2;
			}
			cfg.name = optarg;
			break;
		case OPT_RM:
			cfg.autoremove = true;
			break;
		case 'n':
			cfg.hostname = optarg;
			break;
		case 'r':
			rootfs_arg = optarg;
			break;
		case 'l':
			if (cfg.nlayers >= CONTAINER_MAX_LAYERS) {
				log_error("too many --layer options (max %d)",
					  CONTAINER_MAX_LAYERS);
				return 2;
			}
			layer_args[cfg.nlayers++] = optarg;
			break;
		case 'm':
			if (parse_size(optarg, &cfg.limits.memory_bytes) < 0) {
				log_error("invalid --memory \"%s\" "
					  "(examples: 64m, 1g)", optarg);
				return 2;
			}
			break;
		case 'c':
			if (parse_cpus(optarg, &cfg.limits.cpu_quota_us) < 0) {
				log_error("invalid --cpus \"%s\" "
					  "(examples: 0.5, 2)", optarg);
				return 2;
			}
			break;
		case 'p':
			if (parse_positive(optarg, &cfg.limits.pids_max) < 0) {
				log_error("invalid --pids \"%s\" "
					  "(must be a positive integer)", optarg);
				return 2;
			}
			break;
		case 'N':
			if (network_parse_mode(optarg, &cfg.net_mode) < 0) {
				log_error("invalid --net \"%s\" "
					  "(none, host or bridge)", optarg);
				return 2;
			}
			break;
		case OPT_CAP_ADD:
			if (caps_parse(optarg, &cap_add) < 0)
				return 2;
			break;
		case OPT_CAP_DROP:
			if (caps_parse(optarg, &cap_drop) < 0)
				return 2;
			break;
		case OPT_SECURITY_OPT:
			if (security_parse_opt(optarg, &cfg.security) < 0)
				return 2;
			break;
		case 'h':
			run_usage(stdout);
			return 0;
		default:
			run_usage(stderr);
			return 2;
		}
	}

	if (optind >= argc) {
		log_error("run: missing command");
		run_usage(stderr);
		return 2;
	}
	cfg.argv = &argv[optind];
	cfg.security.caps = caps_resolve(cap_add, cap_drop);

	if (cfg.nlayers > 0 && !rootfs_arg) {
		log_error("run: --layer requires --rootfs");
		return 2;
	}

	if (rootfs_arg) {
		cfg.rootfs = resolve_dir("rootfs", rootfs_arg);
		if (!cfg.rootfs)
			return MINIBOX_EXIT_FAILURE;
	}
	for (i = 0; i < cfg.nlayers; i++) {
		cfg.layers[i] = resolve_dir("layer", layer_args[i]);
		if (!cfg.layers[i])
			return MINIBOX_EXIT_FAILURE;
	}

	if (cfg.detach)
		return run_detached(&cfg);
	return container_run(&cfg);
}

int main(int argc, char **argv)
{
	static const struct {
		const char *name;
		int (*fn)(int argc, char **argv);
	} commands[] = {
		{ "run", cmd_run },
		{ "ps", cmd_ps },
		{ "exec", cmd_exec },
		{ "logs", cmd_logs },
		{ "stop", cmd_stop },
		{ "rm", cmd_rm },
	};
	size_t i;

	if (argc < 2) {
		usage(stderr);
		return 2;
	}

	for (i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
		if (strcmp(argv[1], commands[i].name) == 0)
			return commands[i].fn(argc - 1, argv + 1);
	}

	if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
		usage(stdout);
		return 0;
	}

	log_error("unknown command \"%s\"", argv[1]);
	usage(stderr);
	return 2;
}
