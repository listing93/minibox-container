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
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>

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
	 * 預設用 trusted.* xattr，只有真正的 root 能寫；rootless 模式（或在
	 * 別的 user namespace 裡）改用 user.* xattr（kernel 5.11 以上支援）。
	 * 映像檔的 layer 解開時也用同一種（見 tar.c 的 opaque 目錄）。
	 */
	if (overlay_userxattr(rootless) && append(opt, size, ",userxattr") < 0)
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
		   bool rootless, const char *dir, struct overlay *ov)
{
	/* 失敗時不用自己清理：整個容器目錄會由呼叫者刪除（見 container.c） */
	if (sub_path(ov->upper, dir, "upper") < 0 ||
	    sub_path(ov->work, dir, "work") < 0 ||
	    sub_path(ov->merged, dir, "merged") < 0)
		return -1;

	if (mkdir(ov->upper, 0755) < 0 || mkdir(ov->work, 0755) < 0 ||
	    mkdir(ov->merged, 0755) < 0) {
		log_errno("create overlay directories in %s", dir);
		return -1;
	}

	return build_options(ov, rootfs, layers, nlayers, ov->upper, ov->work,
			     rootless);
}

int overlay_mount(const struct overlay *ov)
{
	/*
	 * MS_NODEV：容器在自己的檔案系統上建出來的裝置檔（root 模式下有
	 * CAP_MKNOD）打不開，不能用來直接存取 host 的硬碟。見 rootfs.c。
	 */
	if (mount("overlay", ov->merged, "overlay", MS_NODEV,
		  ov->options) < 0) {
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
	const char *const dirs[] = { ov->upper, ov->work, ov->merged };
	size_t i;

	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		if (remove_tree(dirs[i]) < 0)
			log_errno("warning: could not fully remove %s",
				  dirs[i]);
	}
}
