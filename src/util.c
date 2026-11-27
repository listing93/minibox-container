#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

__attribute__((format(printf, 1, 0)))
static void vlog(const char *fmt, va_list ap, int errnum)
{
	fputs("minibox: ", stderr);
	vfprintf(stderr, fmt, ap);
	if (errnum)
		fprintf(stderr, ": %s", strerror(errnum));
	fputc('\n', stderr);
}

void log_error(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vlog(fmt, ap, 0);
	va_end(ap);
}

void log_errno(const char *fmt, ...)
{
	int saved_errno = errno;
	va_list ap;

	va_start(ap, fmt);
	vlog(fmt, ap, saved_errno);
	va_end(ap);
	errno = saved_errno;
}

int write_file(const char *path, const char *content)
{
	size_t len = strlen(content);
	ssize_t n;
	int fd, saved_errno;

	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;

	do {
		n = write(fd, content, len);
	} while (n < 0 && errno == EINTR);

	if (n != (ssize_t)len) {
		saved_errno = (n < 0) ? errno : EIO;
		close(fd);
		errno = saved_errno;
		return -1;
	}
	return close(fd);
}

int read_file(const char *path, char *buf, size_t size)
{
	size_t total = 0;
	ssize_t n;
	int fd, saved_errno;

	if (size == 0) {
		errno = EINVAL;
		return -1;
	}

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;

	while (total < size - 1) {
		n = read(fd, buf + total, size - 1 - total);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			saved_errno = errno;
			close(fd);
			errno = saved_errno;
			return -1;
		}
		if (n == 0)
			break;
		total += (size_t)n;
	}
	buf[total] = '\0';
	close(fd);
	return (int)total;
}

int random_id(char *buf, size_t len)
{
	static const char hex[] = "0123456789abcdef";
	unsigned char bytes[32];
	size_t i, nbytes = (len + 1) / 2;

	if (nbytes > sizeof(bytes)) {
		errno = EINVAL;
		return -1;
	}
	if (getrandom(bytes, nbytes, 0) != (ssize_t)nbytes)
		return -1;

	for (i = 0; i < len; i++)
		buf[i] = hex[(bytes[i / 2] >> ((i % 2) ? 0 : 4)) & 0xf];
	buf[len] = '\0';
	return 0;
}

int mkdir_p(const char *path, mode_t mode)
{
	char buf[PATH_MAX];
	size_t len = strlen(path);
	char *p;

	if (len == 0 || len >= sizeof(buf)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	memcpy(buf, path, len + 1);

	/* 依序建立每一層：/a、/a/b、/a/b/c ... */
	for (p = buf + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(buf, mode) < 0 && errno != EEXIST)
			return -1;
		*p = '/';
	}
	if (mkdir(buf, mode) < 0 && errno != EEXIST)
		return -1;
	return 0;
}

/* 刪除 parent_fd 底下名為 name 的項目（如果是目錄就遞迴刪除）。 */
static int remove_tree_at(int parent_fd, const char *name)
{
	struct dirent *entry;
	struct stat st;
	DIR *dir;
	int fd, ret = 0;

	/* AT_SYMLINK_NOFOLLOW：symlink 本身當成一般檔案處理，不會刪到它指向的東西 */
	if (fstatat(parent_fd, name, &st, AT_SYMLINK_NOFOLLOW) < 0)
		return (errno == ENOENT) ? 0 : -1;

	if (!S_ISDIR(st.st_mode))
		return unlinkat(parent_fd, name, 0);

	if ((st.st_mode & 0700) != 0700 &&
	    fchmodat(parent_fd, name, 0700, 0) < 0) {
		/* 改權限失敗也先繼續，真的進不去的話下面的 openat 會回報 */
	}

	fd = openat(parent_fd, name,
		    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return -1;
	dir = fdopendir(fd);
	if (!dir) {
		close(fd);
		return -1;
	}

	while ((entry = readdir(dir)) != NULL) {
		if (strcmp(entry->d_name, ".") == 0 ||
		    strcmp(entry->d_name, "..") == 0)
			continue;
		if (remove_tree_at(fd, entry->d_name) < 0)
			ret = -1;
	}
	closedir(dir);

	if (unlinkat(parent_fd, name, AT_REMOVEDIR) < 0)
		ret = -1;
	return ret;
}

int remove_tree(const char *path)
{
	return remove_tree_at(AT_FDCWD, path);
}

int run_command(const char *const argv[], bool quiet)
{
	pid_t pid;
	int status, null_fd;

	pid = fork();
	if (pid < 0)
		return -1;

	if (pid == 0) {
		if (quiet) {
			null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
			if (null_fd >= 0) {
				dup2(null_fd, STDOUT_FILENO);
				dup2(null_fd, STDERR_FILENO);
			}
		}
		/* execvp 的參數型別是 char *const[]，內容不會被修改，可以安全轉型 */
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}

	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int proc_stat(pid_t pid, char *state, unsigned long long *starttime)
{
	char path[64], buf[1024], *p;
	unsigned long long start;
	char s;

	snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	if (read_file(path, buf, sizeof(buf)) < 0)
		return -1;

	/*
	 * 格式是 "pid (指令名稱) 狀態 ppid ..."，啟動時間是第 22 個欄位。
	 * 指令名稱裡可能有空白或括號，所以從最後一個 ')' 之後開始解析。
	 */
	p = strrchr(buf, ')');
	if (!p || sscanf(p + 1,
			 " %c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u"
			 " %*d %*d %*d %*d %*d %*d %llu",
			 &s, &start) != 2) {
		errno = EINVAL;
		return -1;
	}
	if (state)
		*state = s;
	if (starttime)
		*starttime = start;
	return 0;
}

bool overlay_userxattr(bool rootless)
{
	unsigned long inside, outside, count;
	char buf[256];

	if (rootless)
		return true;
	/* 最外層的 user namespace：uid_map 是 "0 0 4294967295" 這一行 */
	if (read_file("/proc/self/uid_map", buf, sizeof(buf)) < 0 ||
	    sscanf(buf, "%lu %lu %lu", &inside, &outside, &count) != 3)
		return false;
	return !(inside == 0 && outside == 0 && count == 4294967295UL);
}

void sleep_ms(long ms)
{
	struct timespec ts = { .tv_sec = ms / 1000,
			       .tv_nsec = (ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
		;
}
