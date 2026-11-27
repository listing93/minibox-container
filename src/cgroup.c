/*
 * cgroup.c - 用 cgroups v2 限制容器的資源（M3）。
 *
 * cgroups v2 是一棵掛在 /sys/fs/cgroup 的目錄樹，每個目錄是一個 cgroup：
 *
 *   cgroup.procs            寫入 PID，就把那個行程移進這個 cgroup
 *   cgroup.controllers      這個 cgroup 可以使用的 controller
 *   cgroup.subtree_control  開放給「子 cgroup」使用的 controller
 *   memory.max / cpu.max / pids.max   各 controller 的限制
 *
 * 兩條規則決定了這個檔案的寫法：
 *
 *   1. 子 cgroup 要用某個 controller，父 cgroup 必須先在 subtree_control
 *      開啟它，而且這條路徑上每一層都要開。
 *   2. 「內部行程限制」：一個 cgroup 一旦開啟了 subtree_control，自己就
 *      不能再有行程（根 cgroup 例外）。行程只能待在葉節點。
 *
 * root 模式把容器放在 /sys/fs/cgroup/minibox/<pid>。
 *
 * rootless 模式不能寫系統的 cgroup，只能用 systemd 委派給使用者的子樹
 * （systemd-run --user --scope -p Delegate=yes）。minibox 一開始就待在
 * 那個 scope 裡，因為規則 2，要先把 scope 裡的行程移到 <scope>/supervisor
 * 這個葉節點，scope 才能開啟 controller，容器再放進 <scope>/<pid>：
 *
 *   <scope>/                 subtree_control: +memory +pids
 *   ├── supervisor/          minibox 自己（run -d 時還有前景的 minibox）
 *   └── <pid>/               容器（memory.max、pids.max ...）
 */
#include "cgroup.h"
#include "util.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CGROUP_ROOT "/sys/fs/cgroup"

bool cgroup_limits_enabled(const struct cgroup_limits *limits)
{
	return limits->memory_bytes > 0 || limits->cpu_quota_us > 0 ||
	       limits->pids_max > 0;
}

/* list 是用空白分隔的字串（例如 "cpu memory pids"），檢查裡面有沒有 word。 */
static bool has_word(const char *list, const char *word)
{
	size_t len = strlen(word);
	const char *p = list;

	while ((p = strstr(p, word)) != NULL) {
		bool start_ok = (p == list || p[-1] == ' ');
		bool end_ok = (p[len] == '\0' || p[len] == ' ' || p[len] == '\n');

		if (start_ok && end_ok)
			return true;
		p += len;
	}
	return false;
}

static int cg_path(char *buf, const char *dir, const char *file)
{
	int n = snprintf(buf, PATH_MAX, "%s/%s", dir, file);

	if (n < 0 || n >= PATH_MAX) {
		log_error("cgroup path too long: %s/%s", dir, file);
		return -1;
	}
	return 0;
}

static int cg_write(const char *dir, const char *file, const char *value)
{
	char path[PATH_MAX];

	if (cg_path(path, dir, file) < 0)
		return -1;
	if (write_file(path, value) < 0) {
		log_errno("write \"%s\" to %s", value, path);
		return -1;
	}
	return 0;
}

/* 在 dir 的 subtree_control 開啟某個 controller，讓 dir 的子 cgroup 可以用。 */
static int enable_controller(const char *dir, const char *name)
{
	char path[PATH_MAX], buf[256], cmd[32];

	if (cg_path(path, dir, "cgroup.controllers") < 0)
		return -1;
	if (read_file(path, buf, sizeof(buf)) < 0) {
		log_errno("read %s", path);
		return -1;
	}
	if (!has_word(buf, name)) {
		log_error("cgroup controller \"%s\" is not available in %s",
			  name, dir);
		if (strcmp(name, "cpu") == 0)
			log_error("hint: by default systemd only delegates "
				  "memory and pids to normal users; see README");
		return -1;
	}

	if (cg_path(path, dir, "cgroup.subtree_control") < 0)
		return -1;
	if (read_file(path, buf, sizeof(buf)) >= 0 && has_word(buf, name))
		return 0; /* 已經開啟了 */

	snprintf(cmd, sizeof(cmd), "+%s", name);
	if (write_file(path, cmd) < 0) {
		log_errno("enable \"%s\" in %s", name, path);
		if (errno == EBUSY)
			log_error("hint: other processes share this cgroup; "
				  "run minibox as the only process of its scope");
		return -1;
	}
	return 0;
}

static int enable_controllers(const char *dir,
			      const struct cgroup_limits *limits)
{
	if (limits->memory_bytes > 0 && enable_controller(dir, "memory") < 0)
		return -1;
	if (limits->cpu_quota_us > 0 && enable_controller(dir, "cpu") < 0)
		return -1;
	if (limits->pids_max > 0 && enable_controller(dir, "pids") < 0)
		return -1;
	return 0;
}

static int ensure_dir(const char *path)
{
	if (mkdir(path, 0755) < 0 && errno != EEXIST) {
		log_errno("mkdir %s", path);
		return -1;
	}
	return 0;
}

/* 從 /proc/self/cgroup（格式 "0::/路徑"）找出自己所在的 cgroup 目錄。 */
static int own_cgroup(char *dir)
{
	char buf[PATH_MAX];
	char *nl;
	int n;

	if (read_file("/proc/self/cgroup", buf, sizeof(buf)) < 0) {
		log_errno("read /proc/self/cgroup");
		return -1;
	}
	if (strncmp(buf, "0::", 3) != 0) {
		log_error("cgroups v2 (unified hierarchy) is required");
		return -1;
	}
	nl = strchr(buf, '\n');
	if (nl)
		*nl = '\0';

	n = snprintf(dir, PATH_MAX, "%s%s", CGROUP_ROOT, buf + 3);
	if (n < 0 || n >= PATH_MAX) {
		log_error("cgroup path too long");
		return -1;
	}
	return 0;
}

static int prepare_root(const struct cgroup_limits *limits, char *parent)
{
	/* 根 cgroup 不受「內部行程限制」，可以直接開啟 controller。 */
	if (enable_controllers(CGROUP_ROOT, limits) < 0)
		return -1;

	snprintf(parent, PATH_MAX, "%s/minibox", CGROUP_ROOT);
	if (ensure_dir(parent) < 0)
		return -1;
	return enable_controllers(parent, limits);
}

/* 把 from 裡的所有行程移到 to。途中結束的行程（ESRCH）直接略過。 */
static int move_procs(const char *from, const char *to)
{
	char path[PATH_MAX], buf[4096], *line, *save;

	if (cg_path(path, from, "cgroup.procs") < 0)
		return -1;
	if (read_file(path, buf, sizeof(buf)) < 0) {
		log_errno("read %s", path);
		return -1;
	}
	if (cg_path(path, to, "cgroup.procs") < 0)
		return -1;

	for (line = strtok_r(buf, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		if (write_file(path, line) < 0 && errno != ESRCH) {
			log_errno("move process %s to %s", line, to);
			return -1;
		}
	}
	return 0;
}

static int prepare_rootless(const struct cgroup_limits *limits, char *parent)
{
	char path[PATH_MAX];

	if (own_cgroup(parent) < 0)
		return -1;

	/* 必須是 systemd 委派給我們、自己有寫入權限的 cgroup。 */
	if (cg_path(path, parent, "cgroup.subtree_control") < 0)
		return -1;
	if (access(path, W_OK) < 0) {
		log_error("no write access to cgroup %s", parent);
		log_error("hint: in rootless mode, resource limits need a "
			  "delegated cgroup:");
		log_error("  systemd-run --user --scope -p Delegate=yes "
			  "minibox run ...");
		return -1;
	}

	/*
	 * 把 scope 裡的行程都移到葉節點，父 cgroup 才能開啟 controller
	 * （規則 2）。通常只有 minibox 自己；run -d 時還有等著印出容器 ID 的
	 * 前景 minibox（見 main.c）。
	 */
	if (cg_path(path, parent, "supervisor") < 0 || ensure_dir(path) < 0 ||
	    move_procs(parent, path) < 0)
		return -1;

	return enable_controllers(parent, limits);
}

int cgroup_prepare(const struct cgroup_limits *limits, bool rootless,
		   char *parent)
{
	return rootless ? prepare_rootless(limits, parent)
			: prepare_root(limits, parent);
}

static int write_limits(const char *dir, const struct cgroup_limits *limits)
{
	char value[64], path[PATH_MAX];

	if (limits->memory_bytes > 0) {
		snprintf(value, sizeof(value), "%lld", limits->memory_bytes);
		if (cg_write(dir, "memory.max", value) < 0)
			return -1;

		/*
		 * 不允許使用 swap，超過上限就直接觸發 OOM。否則行程會被換到
		 * swap 繼續跑，限制的效果就不明確。沒有 swap 的系統沒有這個檔案。
		 */
		if (cg_path(path, dir, "memory.swap.max") < 0)
			return -1;
		if (write_file(path, "0") < 0 && errno != ENOENT) {
			log_errno("write \"0\" to %s", path);
			return -1;
		}
	}

	if (limits->cpu_quota_us > 0) {
		snprintf(value, sizeof(value), "%ld %d", limits->cpu_quota_us,
			 CGROUP_CPU_PERIOD_US);
		if (cg_write(dir, "cpu.max", value) < 0)
			return -1;
	}

	if (limits->pids_max > 0) {
		snprintf(value, sizeof(value), "%ld", limits->pids_max);
		if (cg_write(dir, "pids.max", value) < 0)
			return -1;
	}
	return 0;
}

int cgroup_attach(const char *parent, pid_t pid,
		  const struct cgroup_limits *limits, char *path)
{
	char pid_str[32];
	int n;

	n = snprintf(path, PATH_MAX, "%s/%d", parent, (int)pid);
	if (n < 0 || n >= PATH_MAX) {
		log_error("cgroup path too long");
		return -1;
	}
	if (mkdir(path, 0755) < 0) {
		log_errno("mkdir %s", path);
		return -1;
	}

	/* 先寫限制再移入行程，容器一開始執行就已經受到限制。 */
	snprintf(pid_str, sizeof(pid_str), "%d", (int)pid);
	if (write_limits(path, limits) < 0 ||
	    cg_write(path, "cgroup.procs", pid_str) < 0) {
		rmdir(path);
		return -1;
	}
	return 0;
}

int cgroup_join(const char *path, bool rootless)
{
	char pid[32];

	snprintf(pid, sizeof(pid), "%d", (int)getpid());
	if (cg_write(path, "cgroup.procs", pid) == 0)
		return 0;

	/*
	 * 移動行程需要「來源和目的地共同的上層 cgroup」的寫入權限。rootless
	 * 時一般的 shell 在 session scope 裡，和容器所在的 scope 共同的上層
	 * 是 user-<uid>.slice，屬於 root，所以要從 systemd 委派的 scope 執行。
	 */
	if (rootless && (errno == EACCES || errno == EPERM))
		log_error("hint: in rootless mode, exec into a container with "
			  "resource limits must also run in a delegated cgroup:\n"
			  "  systemd-run --user --scope -p Delegate=yes "
			  "minibox exec ...");
	return -1;
}

bool cgroup_oom_killed(const char *path)
{
	char file[PATH_MAX], buf[512];
	const char *p;

	/* memory.events 有一行 "oom_kill <次數>"；沒限制記憶體時沒有這個檔案。 */
	if (cg_path(file, path, "memory.events") < 0 ||
	    read_file(file, buf, sizeof(buf)) < 0)
		return false;

	p = strstr(buf, "oom_kill ");
	if (!p || (p != buf && p[-1] != '\n'))
		return false;
	return strtoll(p + strlen("oom_kill "), NULL, 10) > 0;
}

void cgroup_destroy(const char *path)
{
	int i;

	/*
	 * PID 1 結束時 kernel 會殺掉 namespace 裡的其他行程，但它們離開
	 * cgroup 可能還差一點時間，所以 EBUSY 時稍等再試。
	 */
	for (i = 0; i < 100; i++) {
		if (rmdir(path) == 0 || errno == ENOENT)
			return;
		if (errno != EBUSY)
			break;
		usleep(10 * 1000);
	}
	log_errno("warning: could not remove cgroup %s", path);
}
