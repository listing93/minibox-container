/*
 * state.c - 容器的狀態紀錄（M6）。
 *
 * 每個容器在 <state>/containers/<id>/ 有一個目錄：
 *
 *   state                 狀態紀錄（key=value 純文字）
 *   log                   背景容器（run -d）的輸出
 *   upper/ work/ merged/  overlayfs 用的目錄（有 --rootfs 時，見 overlay.c）
 *
 * ps、exec、stop、rm、logs 都是讀這份紀錄找到容器的。
 *
 * 寫入時先寫到 state.tmp 再 rename()。rename 是原子操作，讀的一方只會
 * 看到完整的舊版或新版，所以讀取不需要上鎖。只有「檢查名稱沒有重複 +
 * 建立新紀錄」需要 flock()，避免兩個 minibox 同時拿到同一個名稱。
 *
 * PID 會被重複使用：容器結束後，同一個 PID 可能已經是別的行程。所以紀錄
 * 裡每個 PID 都搭配它的啟動時間（/proc/<pid>/stat 的 starttime），送訊號
 * 前也先用 pidfd 鎖定行程，不會誤殺別人。
 */
#include "state.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define STATE_FILE     "state"
#define STATE_FILE_TMP "state.tmp"
#define STATE_FILE_MAX 8192

static const char *const status_names[] = {
	[STATUS_CREATED] = "created",
	[STATUS_RUNNING] = "running",
	[STATUS_EXITED] = "exited",
	[STATUS_DEAD] = "dead",
};

const char *state_status_name(enum container_status status)
{
	return status_names[status];
}

int state_dir(bool rootless, char *out)
{
	const char *env = getenv("MINIBOX_STATE_DIR");
	int n;

	if (env && *env)
		n = snprintf(out, PATH_MAX, "%s", env);
	else if (!rootless)
		n = snprintf(out, PATH_MAX, "/var/lib/minibox");
	else if ((env = getenv("XDG_DATA_HOME")) && *env)
		n = snprintf(out, PATH_MAX, "%s/minibox", env);
	else if ((env = getenv("HOME")) && *env)
		n = snprintf(out, PATH_MAX, "%s/.local/share/minibox", env);
	else {
		log_error("cannot find a state directory; set MINIBOX_STATE_DIR");
		return -1;
	}

	if (n < 0 || n >= PATH_MAX) {
		log_error("state directory path too long");
		return -1;
	}
	if (out[0] != '/') {
		log_error("state directory must be an absolute path: %s", out);
		return -1;
	}
	return 0;
}

static int join_path(char *out, const char *dir, const char *name)
{
	int n = snprintf(out, PATH_MAX, "%s/%s", dir, name);

	if (n < 0 || n >= PATH_MAX) {
		log_error("path too long: %s/%s", dir, name);
		return -1;
	}
	return 0;
}

/* 複製字串，超過 size - 1 的部分截掉。 */
static void copy_str(char *dst, size_t size, const char *src)
{
	size_t len = strnlen(src, size - 1);

	memcpy(dst, src, len);
	dst[len] = '\0';
}

int state_file(const struct container_state *st, const char *name, char *out)
{
	return join_path(out, st->dir, name);
}

bool state_valid_name(const char *name)
{
	size_t i, len = strlen(name);

	if (len == 0 || len > STATE_NAME_MAX ||
	    !isalnum((unsigned char)name[0]))
		return false;
	for (i = 1; i < len; i++) {
		unsigned char c = (unsigned char)name[i];

		if (!isalnum(c) && c != '_' && c != '.' && c != '-')
			return false;
	}
	return true;
}

/* ------------------------------------------------------------------------ */
/* 讀寫紀錄檔                                                                */
/* ------------------------------------------------------------------------ */

int state_save(const struct container_state *st)
{
	char path[PATH_MAX], tmp[PATH_MAX];
	FILE *f;
	int fd, err;

	if (join_path(path, st->dir, STATE_FILE) < 0 ||
	    join_path(tmp, st->dir, STATE_FILE_TMP) < 0)
		return -1;

	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
		  0644);
	if (fd < 0) {
		log_errno("create %s", tmp);
		return -1;
	}
	f = fdopen(fd, "w");
	if (!f) {
		log_errno("fdopen %s", tmp);
		close(fd);
		goto fail;
	}

	/* 寫進來的值都不含換行：名稱有檢查過，指令的控制字元已經換成空白 */
	fprintf(f,
		"id=%s\nname=%s\nstatus=%s\nexit_code=%d\ncreated=%lld\n"
		"monitor=%d\nmonitor_start=%llu\npid=%d\npid_start=%llu\n"
		"detached=%d\nautoremove=%d\nrootfs=%d\n"
		"caps=%llx\nseccomp=%d\nno_new_privs=%d\nimage=%s\n"
		"ip=%s\ncgroup=%s\ncommand=%s\n",
		st->id, st->name, status_names[st->status], st->exit_code,
		st->created, (int)st->monitor, st->monitor_start,
		(int)st->pid, st->pid_start, st->detached, st->autoremove,
		st->rootfs, (unsigned long long)st->security.caps,
		st->security.seccomp, st->security.no_new_privs, st->image,
		st->ip, st->cgroup, st->command);

	err = ferror(f);
	if (fclose(f) != 0 || err) {
		log_errno("write %s", tmp);
		goto fail;
	}
	if (rename(tmp, path) < 0) {
		log_errno("rename %s", tmp);
		goto fail;
	}
	return 0;

fail:
	unlink(tmp);
	return -1;
}

static enum container_status parse_status(const char *s)
{
	if (strcmp(s, "running") == 0)
		return STATUS_RUNNING;
	if (strcmp(s, "exited") == 0)
		return STATUS_EXITED;
	return STATUS_CREATED;
}

/* 讀取 dir 裡的紀錄。沒有紀錄檔（例如目錄正在建立）時回傳 -1，不印錯誤。 */
static int state_load(const char *dir, struct container_state *st)
{
	char path[PATH_MAX], buf[STATE_FILE_MAX];
	char *line, *value, *save;

	memset(st, 0, sizeof(*st));
	if (join_path(path, dir, STATE_FILE) < 0 ||
	    read_file(path, buf, sizeof(buf)) < 0)
		return -1;
	copy_str(st->dir, sizeof(st->dir), dir);

	for (line = strtok_r(buf, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		value = strchr(line, '=');
		if (!value)
			continue;
		*value++ = '\0';

		if (strcmp(line, "id") == 0)
			copy_str(st->id, sizeof(st->id), value);
		else if (strcmp(line, "name") == 0)
			copy_str(st->name, sizeof(st->name), value);
		else if (strcmp(line, "status") == 0)
			st->status = parse_status(value);
		else if (strcmp(line, "exit_code") == 0)
			st->exit_code = (int)strtol(value, NULL, 10);
		else if (strcmp(line, "created") == 0)
			st->created = strtoll(value, NULL, 10);
		else if (strcmp(line, "monitor") == 0)
			st->monitor = (pid_t)strtol(value, NULL, 10);
		else if (strcmp(line, "monitor_start") == 0)
			st->monitor_start = strtoull(value, NULL, 10);
		else if (strcmp(line, "pid") == 0)
			st->pid = (pid_t)strtol(value, NULL, 10);
		else if (strcmp(line, "pid_start") == 0)
			st->pid_start = strtoull(value, NULL, 10);
		else if (strcmp(line, "detached") == 0)
			st->detached = (value[0] == '1');
		else if (strcmp(line, "autoremove") == 0)
			st->autoremove = (value[0] == '1');
		else if (strcmp(line, "rootfs") == 0)
			st->rootfs = (value[0] == '1');
		else if (strcmp(line, "caps") == 0)
			st->security.caps = strtoull(value, NULL, 16);
		else if (strcmp(line, "seccomp") == 0)
			st->security.seccomp = (value[0] == '1');
		else if (strcmp(line, "no_new_privs") == 0)
			st->security.no_new_privs = (value[0] == '1');
		else if (strcmp(line, "image") == 0 && digest_valid(value))
			copy_str(st->image, sizeof(st->image), value);
		else if (strcmp(line, "ip") == 0)
			copy_str(st->ip, sizeof(st->ip), value);
		else if (strcmp(line, "cgroup") == 0)
			copy_str(st->cgroup, sizeof(st->cgroup), value);
		else if (strcmp(line, "command") == 0)
			copy_str(st->command, sizeof(st->command), value);
	}

	if (strlen(st->id) != CONTAINER_ID_LEN) {
		errno = EINVAL;
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------------ */
/* 列出與尋找                                                                */
/* ------------------------------------------------------------------------ */

static int containers_dir(bool rootless, char *out)
{
	char base[PATH_MAX];

	if (state_dir(rootless, base) < 0)
		return -1;
	return join_path(out, base, "containers");
}

/* 新建立的在前；同一秒建立的依 ID 排序，結果才固定。 */
static int newest_first(const void *a, const void *b)
{
	const struct container_state *x = a, *y = b;

	if (x->created != y->created)
		return (x->created < y->created) ? 1 : -1;
	return strcmp(x->id, y->id);
}

static int list_dir(const char *containers, struct container_state **list,
		    size_t *count)
{
	struct container_state *items = NULL, *grown;
	size_t n = 0, cap = 0;
	struct dirent *entry;
	char dir[PATH_MAX];
	DIR *d;

	*list = NULL;
	*count = 0;

	d = opendir(containers);
	if (!d) {
		if (errno == ENOENT)
			return 0; /* 還沒有任何容器 */
		log_errno("open %s", containers);
		return -1;
	}

	while ((entry = readdir(d)) != NULL) {
		if (entry->d_name[0] == '.')
			continue;
		if (n == cap) {
			cap = cap ? cap * 2 : 16;
			grown = realloc(items, cap * sizeof(*items));
			if (!grown) {
				log_errno("realloc");
				free(items);
				closedir(d);
				return -1;
			}
			items = grown;
		}
		if (join_path(dir, containers, entry->d_name) == 0 &&
		    state_load(dir, &items[n]) == 0)
			n++;
	}
	closedir(d);

	if (n > 0)
		qsort(items, n, sizeof(*items), newest_first);
	*list = items;
	*count = n;
	return 0;
}

int state_list(bool rootless, struct container_state **list, size_t *count)
{
	char containers[PATH_MAX];

	if (containers_dir(rootless, containers) < 0)
		return -1;
	return list_dir(containers, list, count);
}

int state_find(bool rootless, const char *ref, struct container_state *st)
{
	struct container_state *list;
	size_t n, i, found = 0, matches = 0, len = strlen(ref);

	if (state_list(rootless, &list, &n) < 0)
		return -1;

	/* 名稱優先，再來是 ID（完整的 ID 也是一種「開頭的幾碼」） */
	for (i = 0; i < n; i++) {
		if (strcmp(list[i].name, ref) == 0) {
			*st = list[i];
			free(list);
			return 0;
		}
	}
	for (i = 0; i < n && len > 0; i++) {
		if (strncmp(list[i].id, ref, len) == 0) {
			found = i;
			matches++;
		}
	}

	if (matches == 1)
		*st = list[found];
	else if (matches == 0)
		log_error("no such container: %s", ref);
	else
		log_error("\"%s\" matches more than one container; "
			  "use more characters of the ID", ref);
	free(list);
	return (matches == 1) ? 0 : -1;
}

/* ------------------------------------------------------------------------ */
/* 建立與刪除                                                                */
/* ------------------------------------------------------------------------ */

/* 名稱是否已經被某個紀錄（包含已經結束、還沒 rm 的）使用。 */
static int check_name_free(const char *containers, const char *name)
{
	struct container_state *list;
	size_t n, i;
	int ret = 0;

	if (list_dir(containers, &list, &n) < 0)
		return -1;
	for (i = 0; i < n; i++) {
		if (strcmp(list[i].name, name) == 0) {
			log_error("the name \"%s\" is already in use by "
				  "container %s; remove it first with "
				  "minibox rm", name, list[i].id);
			ret = -1;
			break;
		}
	}
	free(list);
	return ret;
}

int state_create(bool rootless, struct container_state *st)
{
	char base[PATH_MAX], containers[PATH_MAX], lock[PATH_MAX];
	int lock_fd, tries, ret = -1;

	if (state_dir(rootless, base) < 0 ||
	    join_path(containers, base, "containers") < 0 ||
	    join_path(lock, base, "containers.lock") < 0)
		return -1;

	/* 0700：容器的紀錄和寫入的內容只有自己（或 root）看得到 */
	if (mkdir_p(containers, 0700) < 0) {
		log_errno("create state directory %s", containers);
		return -1;
	}

	lock_fd = open(lock, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (lock_fd < 0) {
		log_errno("open %s", lock);
		return -1;
	}
	if (flock(lock_fd, LOCK_EX) < 0) {
		log_errno("lock %s", lock);
		goto out;
	}

	if (st->name[0] && check_name_free(containers, st->name) < 0)
		goto out;

	/* ID 是隨機的，撞號的機率極低，但還是處理一下 */
	for (tries = 0;; tries++) {
		if (random_id(st->id, CONTAINER_ID_LEN) < 0) {
			log_errno("generate container id");
			goto out;
		}
		if (join_path(st->dir, containers, st->id) < 0)
			goto out;
		if (mkdir(st->dir, 0700) == 0)
			break;
		if (errno != EEXIST || tries >= 5) {
			log_errno("mkdir %s", st->dir);
			goto out;
		}
	}

	st->status = STATUS_CREATED;
	st->created = (long long)time(NULL);
	st->monitor = getpid();
	if (proc_stat(st->monitor, NULL, &st->monitor_start) < 0) {
		log_errno("read /proc/self/stat");
		remove_tree(st->dir);
		goto out;
	}
	if (state_save(st) < 0) {
		remove_tree(st->dir);
		goto out;
	}
	ret = 0;

out:
	close(lock_fd); /* 關閉 fd 就會釋放 flock */
	return ret;
}

void state_remove(const struct container_state *st)
{
	if (remove_tree(st->dir) < 0)
		log_errno("warning: could not fully remove %s", st->dir);
}

/* ------------------------------------------------------------------------ */
/* 行程                                                                      */
/* ------------------------------------------------------------------------ */

bool state_process_alive(pid_t pid, unsigned long long start)
{
	unsigned long long now;
	char state;

	if (pid <= 0 || proc_stat(pid, &state, &now) < 0)
		return false;
	return now == start && state != 'Z' && state != 'X';
}

enum container_status state_status(const struct container_state *st)
{
	if (st->status == STATUS_EXITED)
		return STATUS_EXITED;
	if (!state_process_alive(st->monitor, st->monitor_start))
		return STATUS_DEAD;
	return st->status;
}

int state_process_kill(pid_t pid, unsigned long long start, int sig)
{
	int fd, saved_errno, ret = 0;

	/*
	 * 先用 pidfd_open() 拿到「指向這個行程」的 fd，再確認啟動時間。
	 * 確認之後就算行程剛好結束、PID 被別人拿去用，pidfd 也還是指向原本
	 * 那個行程，訊號不會送錯人。直接 kill(pid) 做不到這一點。
	 */
	fd = (int)syscall(SYS_pidfd_open, pid, 0);
	if (fd < 0)
		return (errno == ESRCH) ? 0 : -1;

	if (state_process_alive(pid, start) &&
	    syscall(SYS_pidfd_send_signal, fd, sig, NULL, 0) < 0 &&
	    errno != ESRCH)
		ret = -1;

	saved_errno = errno;
	close(fd);
	errno = saved_errno;
	return ret;
}
