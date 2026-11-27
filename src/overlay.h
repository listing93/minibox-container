#ifndef MINIBOX_OVERLAY_H
#define MINIBOX_OVERLAY_H

#include <limits.h>
#include <stdbool.h>

/* 傳給 mount(2) 的選項字串不能超過一個記憶體分頁（4096 位元組）。 */
#define OVERLAY_OPTIONS_MAX 4096

struct overlay {
	char upper[PATH_MAX];  /* 可寫入層：容器新增、修改的內容 */
	char work[PATH_MAX];   /* overlayfs 自己用的暫存區 */
	char merged[PATH_MAX]; /* 合併後的根目錄，容器會 pivot_root 到這裡 */
	char options[OVERLAY_OPTIONS_MAX]; /* overlay 的掛載選項 */
};

/*
 * 父行程在 clone() 之前呼叫：在容器目錄 dir（<state>/containers/<id>）裡
 * 建立 upper、work、merged 目錄，並組好掛載選項。
 *
 * 唯讀層由下到上是：rootfs、layers[0]、layers[1] ...，容器寫入的內容
 * 一律進到 upper。所有路徑都必須是絕對路徑。
 */
int overlay_create(const char *rootfs, const char *const *layers, int nlayers,
		   bool rootless, const char *dir, struct overlay *ov);

/* 子行程在自己的 mount namespace 裡呼叫：把 overlay 掛到 ov->merged。 */
int overlay_mount(const struct overlay *ov);

/* 容器結束後父行程呼叫：刪除 upper、work、merged，包含容器寫入的所有內容。 */
void overlay_destroy(const struct overlay *ov);

#endif /* MINIBOX_OVERLAY_H */
