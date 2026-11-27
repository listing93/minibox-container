/*
 * overlay.c - 用 overlayfs 讓容器有 copy-on-write 的根目錄（M4）。
 *
 * overlayfs 把好幾個目錄「疊」成一個：
 *
 *   merged/   容器看到的根目錄（pivot_root 到這裡）
 *     ↑ 合併
 *   upper/    可寫入層：容器新增、修改的檔案都放這裡（每個容器一份）
 *   layer N   唯讀層（--layer，越後面越上層）
 *   ...
 *   rootfs    最底層的唯讀層（--rootfs，例如 Alpine）
 *
 *   - 讀檔：從最上層往下找，找到的第一個就是結果。
 *   - 改檔：先把下層的檔案複製到 upper 再改（copy-up），下層不動。
 *   - 刪檔：在 upper 放一個 "whiteout"（裝置號碼 0/0 的字元裝置）把它遮住。
 *
 * 所以 rootfs 永遠保持原樣，可以讓很多容器同時共用；容器結束時刪掉
 * upper，就像什麼都沒發生過。Docker 的映像檔分層也是同一個原理。
 *
 * work/ 是 overlayfs 自己用的暫存區，必須和 upper 在同一個檔案系統上。
 */
#include "overlay.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>

/*
 * 容器暫存目錄的位置：
 *   環境變數 MINIBOX_STATE_DIR（有設定的話）
 *   root 模式：     /var/lib/minibox
 *   rootless 模式： $XDG_DATA_HOME/minibox 或 ~/.local/share/minibox
 */
static int state_dir(bool rootless, char *out)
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

/* overlay 的選項用 ',' 分隔、lowerdir 用 ':' 分隔，路徑裡不能有這兩個字元。 */
static int check_layer_path(const char *path)
{
	if (strpbrk(path, ",:")) {
		log_error("layer path must not contain ',' or ':': %s", path);
		return -1;
	}
	return 0;
}

/* 把字串接到 buf 後面；空間不夠就回報錯誤，不會截斷。 */
static int append(char *buf, size_t size, const char *str)
{
	size_t used = strlen(buf), len = strlen(str);

	if (used + len >= size) {
		log_error("overlay options too long (too many or too long layer "
			  "paths)");
		return -1;
	}
	memcpy(buf + used, str, len + 1);
	return 0;
}

static int build_options(struct overlay *ov, const char *rootfs,
			 const char *const *layers, int nlayers,
			 const char *upper, const char *work, bool rootless)
{
	char *opt = ov->options;
	size_t size = sizeof(ov->options);
	int i;

	/* lowerdir 的順序是「上層在前」：layerN:...:layer1:rootfs */
	opt[0] = '\0';
	if (append(opt, size, "lowerdir=") < 0)
		return -1;
	for (i = nlayers - 1; i >= 0; i--) {
		if (check_layer_path(layers[i]) < 0 ||
		    append(opt, size, layers[i]) < 0 ||
		    append(opt, size, ":") < 0)
			return -1;
	}
	if (check_layer_path(rootfs) < 0 || append(opt, size, rootfs) < 0)
		return -1;

	if (check_layer_path(upper) < 0 || check_layer_path(work) < 0 ||
	    append(opt, size, ",upperdir=") < 0 ||
	    append(opt, size, upper) < 0 ||
	    append(opt, size, ",workdir=") < 0 ||
	    append(opt, size, work) < 0)
		return -1;

	/*
	 * overlayfs 用 xattr 記錄「這個目錄被整個換掉了」之類的資訊。
	 * 預設用 trusted.* xattr，只有真正的 root 能寫；rootless 模式改用
	 * user.* xattr（kernel 5.11 以上支援）。
	 */
	if (rootless && append(opt, size, ",userxattr") < 0)
		return -1;
	return 0;
}

static int sub_path(char *out, const char *dir, const char *name)
{
	int n = snprintf(out, PATH_MAX, "%s/%s", dir, name);

	if (n < 0 || n >= PATH_MAX) {
		log_error("path too long: %s/%s", dir, name);
		return -1;
	}
	return 0;
}

int overlay_create(const char *rootfs, const char *const *layers, int nlayers,
		   bool rootless, const char *id, struct overlay *ov)
{
	char base[PATH_MAX], containers[PATH_MAX];
	char upper[PATH_MAX], work[PATH_MAX];

	if (state_dir(rootless, base) < 0 ||
	    sub_path(containers, base, "containers") < 0 ||
	    sub_path(ov->dir, containers, id) < 0 ||
	    sub_path(upper, ov->dir, "upper") < 0 ||
	    sub_path(work, ov->dir, "work") < 0 ||
	    sub_path(ov->merged, ov->dir, "merged") < 0)
		return -1;

	/* 0700：容器寫入的內容只有自己（或 root）看得到 */
	if (mkdir_p(containers, 0700) < 0) {
		log_errno("create state directory %s", containers);
		return -1;
	}
	/* 這裡不接受 EEXIST：同一個 ID 的目錄已經存在代表有問題 */
	if (mkdir(ov->dir, 0700) < 0) {
		log_errno("mkdir %s", ov->dir);
		return -1;
	}

	if (mkdir(upper, 0755) < 0 || mkdir(work, 0755) < 0 ||
	    mkdir(ov->merged, 0755) < 0) {
		log_errno("create overlay directories in %s", ov->dir);
		goto fail;
	}

	if (build_options(ov, rootfs, layers, nlayers, upper, work,
			  rootless) < 0)
		goto fail;
	return 0;

fail:
	remove_tree(ov->dir);
	return -1;
}

int overlay_mount(const struct overlay *ov)
{
	if (mount("overlay", ov->merged, "overlay", 0, ov->options) < 0) {
		log_errno("mount overlay on %s", ov->merged);
		if (errno == EPERM || errno == EINVAL)
			log_error("hint: rootless overlayfs needs Linux 5.11 or "
				  "newer");
		return -1;
	}
	return 0;
}

void overlay_destroy(const struct overlay *ov)
{
	if (remove_tree(ov->dir) < 0)
		log_errno("warning: could not fully remove %s", ov->dir);
}
