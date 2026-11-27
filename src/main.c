/*
 * minibox - 用 C 寫的迷你 container runtime。
 *
 * 用法：
 *   minibox run [--hostname NAME] [--rootfs DIR] <command> [args...]
 */
#include "container.h"
#include "util.h"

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
		"  -h, --help            show this help\n"
		"\n"
		"When not started as root, minibox also creates a user namespace\n"
		"and maps your user to root inside the container (rootless mode).\n");
}

/*
 * 把 --rootfs 轉成絕對路徑並確認它是目錄。子行程會先 chdir 再
 * pivot_root，所以這裡一定要給絕對路徑。
 */
static const char *resolve_rootfs(const char *arg)
{
	static char resolved[PATH_MAX];
	struct stat st;

	if (!realpath(arg, resolved)) {
		log_errno("rootfs \"%s\"", arg);
		return NULL;
	}
	if (stat(resolved, &st) < 0 || !S_ISDIR(st.st_mode)) {
		log_error("rootfs \"%s\" is not a directory", arg);
		return NULL;
	}
	return resolved;
}

static int cmd_run(int argc, char **argv)
{
	static const struct option long_opts[] = {
		{ "hostname", required_argument, NULL, 'n' },
		{ "rootfs",   required_argument, NULL, 'r' },
		{ "help",     no_argument,       NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	struct container_config cfg = {
		.hostname = DEFAULT_HOSTNAME,
		.rootless = (geteuid() != 0),
	};
	const char *rootfs_arg = NULL;
	int opt;

	/* 開頭的 "+"：遇到第一個非選項參數就停止解析，
	 * 所以 `minibox run ls -l` 裡的 "-l" 是給 ls 的，不是給 minibox。 */
	while ((opt = getopt_long(argc, argv, "+n:r:h", long_opts, NULL)) != -1) {
		switch (opt) {
		case 'n':
			cfg.hostname = optarg;
			break;
		case 'r':
			rootfs_arg = optarg;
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

	if (rootfs_arg) {
		cfg.rootfs = resolve_rootfs(rootfs_arg);
		if (!cfg.rootfs)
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
