/*
 * minibox - 用 C 寫的迷你 container runtime。
 *
 * 用法：
 *   minibox run [--hostname NAME] [--rootfs DIR [--layer DIR]...]
 *               [--memory SIZE] [--cpus N] [--pids N]
 *               [--net none|host|bridge] <command> [args...]
 */
#include "container.h"
#include "util.h"

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DEFAULT_HOSTNAME "minibox"

static void usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  minibox run [options] <command> [args...]\n"
		"\n"
		"Run <command> in new UTS, PID and mount namespaces.\n"
		"\n"
		"Options:\n"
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
		"  -h, --help            show this help\n"
		"\n"
		"With --rootfs, the container writes to a temporary overlayfs\n"
		"layer that is deleted when it exits; the rootfs and layers are\n"
		"never modified.\n"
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

static int cmd_run(int argc, char **argv)
{
	static const struct option long_opts[] = {
		{ "hostname", required_argument, NULL, 'n' },
		{ "rootfs",   required_argument, NULL, 'r' },
		{ "layer",    required_argument, NULL, 'l' },
		{ "memory",   required_argument, NULL, 'm' },
		{ "cpus",     required_argument, NULL, 'c' },
		{ "pids",     required_argument, NULL, 'p' },
		{ "net",      required_argument, NULL, 'N' },
		{ "help",     no_argument,       NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	struct container_config cfg = {
		.hostname = DEFAULT_HOSTNAME,
		.rootless = (geteuid() != 0),
	};
	const char *rootfs_arg = NULL;
	const char *layer_args[CONTAINER_MAX_LAYERS];
	int opt, i;

	/* 開頭的 "+"：遇到第一個非選項參數就停止解析，
	 * 所以 `minibox run ls -l` 裡的 "-l" 是給 ls 的，不是給 minibox。 */
	while ((opt = getopt_long(argc, argv, "+n:r:l:m:c:p:N:h", long_opts,
				  NULL)) != -1) {
		switch (opt) {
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
		case 'h':
			usage(stdout);
			return 0;
		default:
			usage(stderr);
			return 2;
		}
	}

	if (optind >= argc) {
		log_error("run: missing command");
		usage(stderr);
		return 2;
	}
	cfg.argv = &argv[optind];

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

	return container_run(&cfg);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage(stderr);
		return 2;
	}

	if (strcmp(argv[1], "run") == 0)
		return cmd_run(argc - 1, argv + 1);

	if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
		usage(stdout);
		return 0;
	}

	log_error("unknown command \"%s\"", argv[1]);
	usage(stderr);
	return 2;
}
