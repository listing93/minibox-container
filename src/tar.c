/*
 * tar.c - 安全地解開映像檔的 layer（tar 格式）。
 *
 * tar 是一連串 512 bytes 的區塊：每個檔案先有一個 header 區塊（檔名、
 * 權限、大小、類型……），後面接著檔案內容，補滿到 512 的倍數。結尾是
 * 兩個全是 0 的區塊。檔名太長時，前面會多一個 PAX（'x'）或 GNU（'L'）
 * 的 entry，內容就是下一個檔案真正的檔名。
 *
 * layer 是從網路下載的，要當成不可信任的輸入。常見的攻擊：
 *
 *   ../../etc/cron.d/x       用 ".." 寫到解壓目錄外面        → 拒絕
 *   /etc/passwd              絕對路徑                        → 當成相對路徑
 *   etc -> /etc，接著 etc/x   先放一個 symlink 再「穿過」它   → 拒絕
 *   硬連結指向 ../../secret    把外面的檔案連進來              → 拒絕
 *
 * 做法是從 layer 的根目錄開始，用 openat(O_NOFOLLOW | O_DIRECTORY)
 * 一層一層打開路徑上的目錄，最後只用「目錄 fd + 單一檔名」的 *at()
 * 系統呼叫建立檔案。路徑上任何一層是 symlink，openat 就會失敗（ELOOP），
 * 不會被帶到別的地方。
 */
#include "tar.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <unistd.h>

#define BLOCK 512
#define META_MAX (1024 * 1024) /* PAX header、GNU 長檔名的大小上限 */

/* OCI 的 whiteout：layer 裡用特別的檔名表示「刪除下層的檔案」 */
#define WHITEOUT_PREFIX ".wh."
#define WHITEOUT_OPAQUE ".wh..wh..opq"

#define DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)

struct reader {
	int fd;
	struct sha256 *hash;
};

/* 一個 entry 解析後的資訊 */
struct entry {
	char path[PATH_MAX]; /* 整理過的相對路徑 */
	char link[PATH_MAX]; /* symlink 的目標，或硬連結指向的路徑 */
	char type;
	mode_t mode;
	unsigned long long uid, gid, size;
};

/* PAX / GNU 長檔名 entry 留給下一個 entry 的值 */
struct pending {
	char *path, *link;
	bool has_size, has_uid, has_gid;
	unsigned long long size, uid, gid;
};

/* 目錄的權限最後才設定：先設成唯讀的話，裡面的檔案就寫不進去了 */
struct dir_mode {
	char *path;
	mode_t mode;
	unsigned long long uid, gid;
};

struct extractor {
	struct reader r;
	int root;
	bool rootless;
	struct pending pend;
	struct dir_mode *dirs;
	size_t ndirs, capdirs;
};

/* ------------------------------------------------------------------------ */
/* 讀取                                                                      */
/* ------------------------------------------------------------------------ */

/* 讀滿 len bytes。回傳 0；在開頭就遇到 EOF 且 eof_ok 時回傳 1；失敗 -1。 */
static int read_exact(struct reader *r, void *buf, size_t len, bool eof_ok)
{
	size_t got = 0;
	ssize_t n;

	while (got < len) {
		n = read(r->fd, (char *)buf + got, len - got);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			log_errno("read layer");
			return -1;
		}
		if (n == 0)
			break;
		got += (size_t)n;
	}
	if (got > 0 && r->hash)
		sha256_update(r->hash, buf, got);
	if (got == len)
		return 0;
	if (got == 0 && eof_ok)
		return 1;
	log_error("layer is truncated");
	return -1;
}

static int skip_bytes(struct reader *r, unsigned long long n)
{
	char buf[16384];
	size_t chunk;

	while (n > 0) {
		chunk = (n < sizeof(buf)) ? (size_t)n : sizeof(buf);
		if (read_exact(r, buf, chunk, false) < 0)
			return -1;
		n -= chunk;
	}
	return 0;
}

/* 讀到 EOF 為止：結尾的區塊也要算進 diff_id */
static int drain(struct reader *r)
{
	char buf[16384];
	ssize_t n;

	for (;;) {
		n = read(r->fd, buf, sizeof(buf));
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			log_errno("read layer");
			return -1;
		}
		if (n == 0)
			return 0;
		if (r->hash)
			sha256_update(r->hash, buf, (size_t)n);
	}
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

/* ------------------------------------------------------------------------ */
/* header                                                                   */
/* ------------------------------------------------------------------------ */

/*
 * 數字欄位：一般是 8 進位的 ASCII（前後可能有空白或 '\0'）。太大放不下時
 * GNU 格式改用 base-256：第一個 byte 的最高位元是 1，後面是大端序的數字。
 */
static int parse_num(const unsigned char *f, size_t n, unsigned long long *out)
{
	unsigned long long v = 0;
	size_t i = 0;

	if (f[0] & 0x80) {
		if (f[0] == 0xff) /* 負數 */
			return -1;
		v = f[0] & 0x7f;
		for (i = 1; i < n; i++) {
			if (v >> 56)
				return -1;
			v = v << 8 | f[i];
		}
		*out = v;
		return 0;
	}

	while (i < n && (f[i] == ' ' || f[i] == '\0'))
		i++;
	for (; i < n && f[i] >= '0' && f[i] <= '7'; i++) {
		if (v >> 60)
			return -1;
		v = v * 8 + (unsigned)(f[i] - '0');
	}
	for (; i < n; i++)
		if (f[i] != ' ' && f[i] != '\0')
			return -1;
	*out = v;
	return 0;
}

/* header 的 checksum：所有 byte 的總和，計算時 checksum 欄位本身當成空白 */
static bool checksum_ok(const unsigned char *h)
{
	unsigned long long want;
	unsigned long sum = 0;
	int i;

	if (parse_num(h + 148, 8, &want) < 0)
		return false;
	for (i = 0; i < BLOCK; i++)
		sum += (i >= 148 && i < 156) ? ' ' : h[i];
	return sum == want;
}

static bool is_zero_block(const unsigned char *h)
{
	for (int i = 0; i < BLOCK; i++)
		if (h[i])
			return false;
	return true;
}

/* 欄位不一定有 '\0' 結尾（剛好填滿時） */
static void copy_field(char *out, size_t size, const unsigned char *f,
		       size_t n)
{
	size_t len = strnlen((const char *)f, n);

	if (len >= size)
		len = size - 1;
	memcpy(out, f, len);
	out[len] = '\0';
}

/*
 * 整理路徑：去掉開頭的 "/"、"./" 和多餘的 "/"，遇到 ".." 就拒絕。
 * 結果可能是空字串（代表 layer 的根目錄）。
 */
static int clean_path(const char *in, char *out, size_t size)
{
	const char *p = in, *slash;
	size_t used = 0, len;

	while (*p) {
		slash = strchr(p, '/');
		len = slash ? (size_t)(slash - p) : strlen(p);
		if (len == 2 && p[0] == '.' && p[1] == '.')
			return -1;
		if (len > 0 && !(len == 1 && p[0] == '.')) {
			if (used + 1 + len >= size)
				return -1;
			if (used > 0)
				out[used++] = '/';
			memcpy(out + used, p, len);
			used += len;
		}
		p += len;
		if (*p == '/')
			p++;
	}
	out[used] = '\0';
	return 0;
}

/*
 * PAX extended header：一筆一筆的 "<長度> <key>=<value>\n"，長度包含整筆。
 * 只用到 path、linkpath、size、uid、gid，其他的（例如 mtime、xattr）略過。
 */
static int parse_pax_num(const char *value, unsigned long long *out,
			 bool *has)
{
	char *end;

	errno = 0;
	*out = strtoull(value, &end, 10);
	if (errno || end == value || *end)
		return -1;
	*has = true;
	return 0;
}

static int parse_pax(struct pending *pend, char *data, size_t len)
{
	size_t pos = 0, reclen;
	char *rec, *key, *value, *end, **str;

	while (pos < len) {
		rec = data + pos;
		errno = 0;
		reclen = strtoul(rec, &end, 10);
		if (errno || end == rec || *end != ' ' || reclen == 0 ||
		    reclen > len - pos || data[pos + reclen - 1] != '\n')
			return -1;
		data[pos + reclen - 1] = '\0';
		key = end + 1;
		value = strchr(key, '=');
		if (!value)
			return -1;
		*value++ = '\0';
		pos += reclen;

		str = NULL;
		if (strcmp(key, "path") == 0)
			str = &pend->path;
		else if (strcmp(key, "linkpath") == 0)
			str = &pend->link;
		else if (strcmp(key, "size") == 0 &&
			 parse_pax_num(value, &pend->size, &pend->has_size) < 0)
			return -1;
		else if (strcmp(key, "uid") == 0 &&
			 parse_pax_num(value, &pend->uid, &pend->has_uid) < 0)
			return -1;
		else if (strcmp(key, "gid") == 0 &&
			 parse_pax_num(value, &pend->gid, &pend->has_gid) < 0)
			return -1;

		if (str) {
			free(*str);
			*str = strdup(value);
			if (!*str)
				return -1;
		}
	}
	return 0;
}

/* 讀一個 PAX 或 GNU 長檔名 entry 的內容（後面補一個 '\0'） */
static char *read_meta(struct extractor *x, unsigned long long size)
{
	char *data;

	if (size > META_MAX) {
		log_error("tar metadata entry too large (%llu bytes)", size);
		return NULL;
	}
	data = malloc((size_t)size + 1);
	if (!data) {
		log_errno("malloc");
		return NULL;
	}
	if (read_exact(&x->r, data, (size_t)size, false) < 0) {
		free(data);
		return NULL;
	}
	data[size] = '\0';
	return data;
}

/* ------------------------------------------------------------------------ */
/* 安全地建立檔案                                                            */
/* ------------------------------------------------------------------------ */

/*
 * 打開 path 的上一層目錄（相對於 root），把最後一段檔名寫進 name。
 * 路徑上每一層都用 O_NOFOLLOW 打開，經過 symlink 或一般檔案就失敗；
 * 還不存在的目錄會自動建立（tar 不一定先列出上層目錄）。
 * 回傳目錄的 fd（要由呼叫者關閉），失敗回傳 -1。
 */
static int open_parent(int root, const char *path, char *name)
{
	char comp[NAME_MAX + 1];
	const char *p = path, *slash;
	size_t len;
	int fd, next;

	fd = openat(root, ".", DIR_FLAGS);
	if (fd < 0) {
		log_errno("open the layer directory");
		return -1;
	}

	while ((slash = strchr(p, '/')) != NULL) {
		len = (size_t)(slash - p);
		if (len > NAME_MAX)
			goto too_long;
		memcpy(comp, p, len);
		comp[len] = '\0';

		next = openat(fd, comp, DIR_FLAGS);
		if (next < 0 && errno == ENOENT) {
			if (mkdirat(fd, comp, 0755) < 0 && errno != EEXIST) {
				log_errno("create directory for %s", path);
				close(fd);
				return -1;
			}
			next = openat(fd, comp, DIR_FLAGS);
		}
		if (next < 0) {
			if (errno == ELOOP || errno == ENOTDIR)
				log_error("refusing unsafe path in layer (it goes "
					  "through a symlink or a file): %s", path);
			else
				log_errno("open directory for %s", path);
			close(fd);
			return -1;
		}
		close(fd);
		fd = next;
		p = slash + 1;
	}

	if (strlen(p) > NAME_MAX)
		goto too_long;
	strcpy(name, p);
	return fd;

too_long:
	log_error("file name too long in layer: %s", path);
	close(fd);
	return -1;
}

/*
 * 同一個路徑在 tar 裡可以出現不只一次，後面的蓋掉前面的。新的也是目錄
 * 時保留原本的目錄（回傳 1），否則先刪掉原本的（回傳 0）。
 */
static int remove_existing(int dirfd, const char *name, bool new_is_dir,
			   const char *path)
{
	struct stat st;

	if (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
		if (errno == ENOENT)
			return 0;
		log_errno("stat %s", path);
		return -1;
	}
	if (S_ISDIR(st.st_mode) && new_is_dir)
		return 1;
	if (unlinkat(dirfd, name, S_ISDIR(st.st_mode) ? AT_REMOVEDIR : 0) < 0) {
		log_errno("replace %s", path);
		return -1;
	}
	return 0;
}

/*
 * 設定擁有者。rootless 模式不能 chown，所有檔案都屬於自己（也就是容器裡的
 * root）。在 user namespace 裡（例如測試用的 unshare 沙盒）沒有對應的 uid
 * 會得到 EINVAL，也一樣略過。
 */
static int set_owner(struct extractor *x, int dirfd, const char *name,
		     int flags, const struct entry *e)
{
	if (x->rootless)
		return 0;
	if (fchownat(dirfd, name, (uid_t)e->uid, (gid_t)e->gid, flags) < 0 &&
	    errno != EINVAL) {
		log_errno("chown %s", e->path);
		return -1;
	}
	return 0;
}

static int extract_file(struct extractor *x, int dirfd, const char *name,
			const struct entry *e)
{
	char buf[65536];
	unsigned long long left = e->size;
	size_t chunk;
	int fd;

	fd = openat(dirfd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
		    O_CLOEXEC, 0600);
	if (fd < 0) {
		log_errno("create %s", e->path);
		return -1;
	}
	while (left > 0) {
		chunk = (left < sizeof(buf)) ? (size_t)left : sizeof(buf);
		if (read_exact(&x->r, buf, chunk, false) < 0)
			goto fail;
		if (write_all(fd, buf, chunk) < 0) {
			log_errno("write %s", e->path);
			goto fail;
		}
		left -= chunk;
	}
	/* chown 會清掉 setuid 位元，所以要在 chmod 之前 */
	if (set_owner(x, fd, "", AT_EMPTY_PATH, e) < 0)
		goto fail;
	if (fchmod(fd, e->mode) < 0) {
		log_errno("chmod %s", e->path);
		goto fail;
	}
	close(fd);
	return 0;

fail:
	close(fd);
	return -1;
}

static int extract_hardlink(struct extractor *x, int dirfd, const char *name,
			    const struct entry *e)
{
	char target[PATH_MAX], tname[NAME_MAX + 1];
	int tdir, ret;

	if (clean_path(e->link, target, sizeof(target)) < 0 || !target[0]) {
		log_error("refusing unsafe hard link in layer: %s -> %s",
			  e->path, e->link);
		return -1;
	}
	tdir = open_parent(x->root, target, tname);
	if (tdir < 0)
		return -1;
	/* flags 是 0：不跟著 symlink 走，連到的是 symlink 本身 */
	ret = linkat(tdir, tname, dirfd, name, 0);
	if (ret < 0)
		log_errno("hard link %s -> %s", e->path, target);
	close(tdir);
	return ret;
}

static int remember_dir(struct extractor *x, const struct entry *e)
{
	struct dir_mode *grown;

	if (x->ndirs == x->capdirs) {
		size_t cap = x->capdirs ? x->capdirs * 2 : 64;

		grown = realloc(x->dirs, cap * sizeof(*grown));
		if (!grown) {
			log_errno("realloc");
			return -1;
		}
		x->dirs = grown;
		x->capdirs = cap;
	}
	x->dirs[x->ndirs].path = strdup(e->path);
	if (!x->dirs[x->ndirs].path) {
		log_errno("strdup");
		return -1;
	}
	x->dirs[x->ndirs].mode = e->mode;
	x->dirs[x->ndirs].uid = e->uid;
	x->dirs[x->ndirs].gid = e->gid;
	x->ndirs++;
	return 0;
}

/* 最後才設定目錄的權限；倒著做，子目錄比上層目錄先處理 */
static int apply_dir_modes(struct extractor *x)
{
	char name[NAME_MAX + 1];
	struct entry e;
	size_t i;
	int parent, fd;

	for (i = x->ndirs; i-- > 0;) {
		parent = open_parent(x->root, x->dirs[i].path, name);
		if (parent < 0)
			return -1;
		fd = openat(parent, name, DIR_FLAGS);
		close(parent);
		if (fd < 0) {
			log_errno("open %s", x->dirs[i].path);
			return -1;
		}
		snprintf(e.path, sizeof(e.path), "%s", x->dirs[i].path);
		e.uid = x->dirs[i].uid;
		e.gid = x->dirs[i].gid;
		if (set_owner(x, fd, "", AT_EMPTY_PATH, &e) < 0) {
			close(fd);
			return -1;
		}
		if (fchmod(fd, x->dirs[i].mode) < 0) {
			log_errno("chmod %s", x->dirs[i].path);
			close(fd);
			return -1;
		}
		close(fd);
	}
	return 0;
}

/*
 * whiteout：".wh.<名稱>" 代表下層的 <名稱> 被刪掉了，轉成 overlayfs 認得的
 * 0/0 字元裝置（Linux 5.8 起一般使用者也能建立這種裝置）。
 * ".wh..wh..opq" 代表整個目錄被換掉了（下層的內容都不要），轉成目錄的
 * opaque xattr。overlay 掛載時有 userxattr 的話讀的是 user.*（見 overlay.c）。
 */
static int extract_whiteout(struct extractor *x, int dirfd, const char *name,
			    const struct entry *e)
{
	const char *xattr = overlay_userxattr(x->rootless) ?
				    "user.overlay.opaque" :
				    "trusted.overlay.opaque";
	const char *real = name + strlen(WHITEOUT_PREFIX);

	if (strcmp(name, WHITEOUT_OPAQUE) == 0) {
		if (fsetxattr(dirfd, xattr, "y", 1, 0) < 0) {
			log_errno("mark %s as opaque", e->path);
			return -1;
		}
		return 0;
	}
	/* 其他 ".wh..wh." 開頭的是 aufs 的內部檔案，不需要 */
	if (strncmp(real, WHITEOUT_PREFIX, strlen(WHITEOUT_PREFIX)) == 0)
		return 0;
	if (!real[0] || strcmp(real, ".") == 0 || strcmp(real, "..") == 0) {
		log_error("invalid whiteout in layer: %s", e->path);
		return -1;
	}
	if (remove_existing(dirfd, real, false, e->path) < 0)
		return -1;
	if (mknodat(dirfd, real, S_IFCHR | 0000, makedev(0, 0)) < 0) {
		log_errno("create whiteout for %s", e->path);
		return -1;
	}
	return 0;
}

/* 建立一個 entry。回傳前一定剛好讀完它的內容（不含補齊的部分）。 */
static int extract_entry(struct extractor *x, const struct entry *e)
{
	char name[NAME_MAX + 1];
	const char *base;
	bool data_read = false;
	int dirfd, ret = -1, rc;

	if (!e->path[0]) /* layer 的根目錄本身（"./"） */
		return skip_bytes(&x->r, e->size);

	dirfd = open_parent(x->root, e->path, name);
	if (dirfd < 0)
		return -1;

	base = strrchr(e->path, '/');
	base = base ? base + 1 : e->path;
	if (strncmp(base, WHITEOUT_PREFIX, strlen(WHITEOUT_PREFIX)) == 0) {
		ret = extract_whiteout(x, dirfd, name, e);
		goto out;
	}

	rc = remove_existing(dirfd, name, e->type == '5', e->path);
	if (rc < 0)
		goto out;

	switch (e->type) {
	case '0': case '\0': case '7': /* 一般檔案（'7' 是很少見的連續檔案） */
		ret = extract_file(x, dirfd, name, e);
		data_read = true;
		break;
	case '1':
		ret = extract_hardlink(x, dirfd, name, e);
		break;
	case '2':
		if (symlinkat(e->link, dirfd, name) < 0) {
			log_errno("symlink %s", e->path);
			break;
		}
		ret = set_owner(x, dirfd, name, AT_SYMLINK_NOFOLLOW, e);
		break;
	case '5':
		if (rc == 0 && mkdirat(dirfd, name, 0700) < 0) {
			log_errno("mkdir %s", e->path);
			break;
		}
		ret = remember_dir(x, e);
		break;
	case '6':
		if (mkfifoat(dirfd, name, 0600) < 0) {
			log_errno("mkfifo %s", e->path);
			break;
		}
		ret = set_owner(x, dirfd, name, AT_SYMLINK_NOFOLLOW, e);
		if (ret == 0 && fchmodat(dirfd, name, e->mode, 0) < 0) {
			log_errno("chmod %s", e->path);
			ret = -1;
		}
		break;
	case '3': case '4':
		/* 裝置檔：容器的 /dev 是另外建的，檔案系統也是 nodev，用不到 */
		ret = 0;
		break;
	default:
		log_error("unsupported tar entry type '%c' in layer: %s",
			  e->type, e->path);
		break;
	}

out:
	close(dirfd);
	if (ret == 0 && !data_read)
		ret = skip_bytes(&x->r, e->size);
	return ret;
}

static void clear_pending(struct pending *p)
{
	free(p->path);
	free(p->link);
	memset(p, 0, sizeof(*p));
}

/* 從 header 和前面的 PAX / GNU entry 組出完整的 entry */
static int build_entry(struct extractor *x, const unsigned char *h,
		       struct entry *e)
{
	char name[PATH_MAX], raw[PATH_MAX], prefix[156], field[101];
	unsigned long long mode;

	e->type = (char)h[156];
	if (parse_num(h + 100, 8, &mode) < 0 ||
	    parse_num(h + 108, 8, &e->uid) < 0 ||
	    parse_num(h + 116, 8, &e->gid) < 0 ||
	    parse_num(h + 124, 12, &e->size) < 0) {
		log_error("layer is corrupt (bad number in tar header)");
		return -1;
	}
	e->mode = (mode_t)(mode & 07777);
	if (x->pend.has_size)
		e->size = x->pend.size;
	if (x->pend.has_uid)
		e->uid = x->pend.uid;
	if (x->pend.has_gid)
		e->gid = x->pend.gid;

	if (x->pend.path) {
		snprintf(raw, sizeof(raw), "%s", x->pend.path);
	} else {
		copy_field(field, sizeof(field), h, 100);
		/* POSIX ustar：檔名放不下時，前半段放在 prefix 欄位 */
		if (memcmp(h + 257, "ustar\0", 6) == 0 && h[345]) {
			copy_field(prefix, sizeof(prefix), h + 345, 155);
			snprintf(raw, sizeof(raw), "%s/%s", prefix, field);
		} else {
			snprintf(raw, sizeof(raw), "%s", field);
		}
	}
	if (x->pend.link) {
		snprintf(e->link, sizeof(e->link), "%s", x->pend.link);
	} else {
		copy_field(field, sizeof(field), h + 157, 100);
		snprintf(e->link, sizeof(e->link), "%s", field);
	}
	clear_pending(&x->pend);

	if (clean_path(raw, name, sizeof(name)) < 0) {
		log_error("refusing unsafe path in layer: %s", raw);
		return -1;
	}
	snprintf(e->path, sizeof(e->path), "%s", name);
	return 0;
}

int tar_extract(int fd, int dirfd, bool rootless, struct sha256 *hash)
{
	struct extractor x = {
		.r = { .fd = fd, .hash = hash },
		.root = dirfd,
		.rootless = rootless,
	};
	unsigned char h[BLOCK];
	unsigned long long size;
	struct entry *e;
	char *data;
	int rc, ret = -1;
	size_t i;

	e = malloc(sizeof(*e));
	if (!e) {
		log_errno("malloc");
		return -1;
	}

	for (;;) {
		rc = read_exact(&x.r, h, BLOCK, true);
		if (rc < 0)
			goto out;
		if (rc == 1 || is_zero_block(h)) /* 結尾 */
			break;
		if (!checksum_ok(h)) {
			log_error("layer is corrupt (bad tar header checksum)");
			goto out;
		}
		if (parse_num(h + 124, 12, &size) < 0) {
			log_error("layer is corrupt (bad size in tar header)");
			goto out;
		}

		switch (h[156]) {
		case 'x': /* PAX：下一個 entry 的檔名、大小等 */
			data = read_meta(&x, size);
			if (!data)
				goto out;
			rc = parse_pax(&x.pend, data, (size_t)size);
			free(data);
			if (rc < 0) {
				log_error("layer is corrupt (bad PAX header)");
				goto out;
			}
			break;
		case 'L': /* GNU：下一個 entry 的長檔名 */
		case 'K': /* GNU：下一個 entry 的長連結目標 */
			data = read_meta(&x, size);
			if (!data)
				goto out;
			if (h[156] == 'L') {
				free(x.pend.path);
				x.pend.path = data;
			} else {
				free(x.pend.link);
				x.pend.link = data;
			}
			break;
		case 'g': /* PAX 全域 header：用不到 */
			if (skip_bytes(&x.r, size) < 0)
				goto out;
			break;
		default:
			if (build_entry(&x, h, e) < 0 || extract_entry(&x, e) < 0)
				goto out;
			size = e->size;
			break;
		}
		/* 內容補滿到 512 的倍數 */
		if (skip_bytes(&x.r, (BLOCK - size % BLOCK) % BLOCK) < 0)
			goto out;
	}

	if (drain(&x.r) < 0 || apply_dir_modes(&x) < 0)
		goto out;
	ret = 0;

out:
	clear_pending(&x.pend);
	for (i = 0; i < x.ndirs; i++)
		free(x.dirs[i].path);
	free(x.dirs);
	free(e);
	return ret;
}
