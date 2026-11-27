#ifndef MINIBOX_CONTAINER_H
#define MINIBOX_CONTAINER_H

#include <stdbool.h>

#include "cgroup.h"
#include "network.h"
#include "state.h"

/* minibox 本身失敗時使用的結束碼（和 docker 的慣例相同）。 */
#define MINIBOX_EXIT_FAILURE 125

/* 唯讀層最多幾層（映像檔的 layer 加上 --layer）。 */
#define CONTAINER_MAX_LAYERS 128

struct container_config {
	const char *hostname; /* 新 UTS namespace 裡的 hostname */
	const char *name;     /* --name；NULL 表示沒有名稱 */
	const char *rootfs;   /* 容器的根目錄（絕對路徑）；NULL 表示沿用 host 的 */
	const char *layers[CONTAINER_MAX_LAYERS]; /* 疊在 rootfs 上的唯讀層 */
	int nlayers;          /* layers 的數量；越後面的層越上面 */
	char **argv;          /* 要執行的指令，以 NULL 結尾 */
	bool rootless;        /* 是否額外建立 user namespace（非 root 模式） */
	struct cgroup_limits limits; /* 資源限制；全部為 0 時不建立 cgroup */
	enum net_mode net_mode;      /* 網路模式（--net），預設 NET_NONE */
	struct security_opts security; /* capability、seccomp（security.h） */
	bool detach;         /* run -d：在背景執行，輸出寫到 log 檔 */
	bool autoremove;      /* run -d --rm：結束後自動刪除紀錄 */
	int ready_fd;         /* run -d：指令開始執行後，把容器 ID 寫到這裡
			       * 通知前景的 minibox；不是 -d 時為 -1 */

	/* --image 才有（否則是 NULL / -1），見 image.c */
	char **env;           /* 映像檔的環境變數（"KEY=VALUE"，以 NULL 結尾） */
	const char *workdir;  /* 映像檔的工作目錄 */
	const char *image;    /* manifest 的 digest，存進狀態紀錄給 exec、rmi 用 */
	int image_lock_fd;    /* 映像檔倉庫的 LOCK_SH，建好狀態紀錄就關掉 */
};

/*
 * 在新的 UTS、PID、mount（和 user、network）namespace 裡執行 cfg->argv，
 * 並等待它結束。執行期間在 <state>/containers/<id> 留有狀態紀錄。
 *
 * 回傳值：指令本身的結束碼（被訊號 N 終止時為 128 + N）；
 * 指令無法執行時為 126/127；容器設定失敗時為 MINIBOX_EXIT_FAILURE。
 */
int container_run(const struct container_config *cfg);

/*
 * 在執行中的容器 st 裡執行 argv（minibox exec）：加入容器的 cgroup 和
 * namespace，再 fork 出子行程執行指令並等它結束。回傳值和 container_run 相同。
 */
int container_exec(const struct container_state *st, char **argv);

#endif /* MINIBOX_CONTAINER_H */
