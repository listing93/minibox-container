#ifndef MINIBOX_CONTAINER_H
#define MINIBOX_CONTAINER_H

#include <stdbool.h>

#include "cgroup.h"
#include "network.h"

/* minibox 本身失敗時使用的結束碼（和 docker 的慣例相同）。 */
#define MINIBOX_EXIT_FAILURE 125

/* 容器 ID 的長度（十六進位字元），和 docker 顯示的短 ID 一樣長。 */
#define CONTAINER_ID_LEN 12

/* --layer 最多可以疊幾層。 */
#define CONTAINER_MAX_LAYERS 16

struct container_config {
	const char *hostname; /* 新 UTS namespace 裡的 hostname */
	const char *rootfs;   /* 容器的根目錄（絕對路徑）；NULL 表示沿用 host 的 */
	const char *layers[CONTAINER_MAX_LAYERS]; /* 疊在 rootfs 上的唯讀層 */
	int nlayers;          /* layers 的數量；越後面的層越上面 */
	char **argv;          /* 要執行的指令，以 NULL 結尾 */
	bool rootless;        /* 是否額外建立 user namespace（非 root 模式） */
	struct cgroup_limits limits; /* 資源限制；全部為 0 時不建立 cgroup */
	enum net_mode net_mode;      /* 網路模式（--net），預設 NET_NONE */
};

/*
 * 在新的 UTS、PID、mount namespace 裡執行 cfg->argv，並等待它結束。
 *
 * 回傳值：指令本身的結束碼（被訊號 N 終止時為 128 + N）；
 * 指令無法執行時為 126/127；容器設定失敗時為 MINIBOX_EXIT_FAILURE。
 */
int container_run(const struct container_config *cfg);

#endif /* MINIBOX_CONTAINER_H */
