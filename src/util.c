#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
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
