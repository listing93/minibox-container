#ifndef MINIBOX_STATE_H
#define MINIBOX_STATE_H

#include <limits.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#include "registry.h"
#include "security.h"

/* 容器 ID 的長度（十六進位字元），和 docker 顯示的短 ID 一樣長。 */
#define CONTAINER_ID_LEN 12

/* --name 的最大長度。 */
#define STATE_NAME_MAX 63

/* 紀錄裡保存的指令字串最大長度（給 ps 顯示用）。 */
#define STATE_COMMAND_MAX 1024

enum container_status {
	STATUS_CREATED, /* 正在建立，指令還沒開始執行 */
	STATUS_RUNNING, /* 執行中 */
	STATUS_EXITED,  /* 已經結束（只有背景容器會保留這種紀錄） */
	STATUS_DEAD,    /* 只由 state_status() 回傳：紀錄說還在執行，但負責
			 * 它的 minibox 已經不在了（例如被 kill -9） */
};

/*
 * 一個容器的狀態紀錄，存在 <state>/containers/<id>/state。
 *
 * PID 會被重複使用，所以每個 PID 都搭配那個行程的啟動時間：
 * 兩個都對得上，才是當初那個行程。
 */
struct container_state {
	char id[CONTAINER_ID_LEN + 1];
	char name[STATE_NAME_MAX + 1];  /* --name，沒有名稱時是空字串 */
	enum container_status status;    /* 紀錄檔裡寫的狀態 */
	int exit_code;                   /* status 為 STATUS_EXITED 時的結束碼 */
	long long created;               /* 建立時間（Unix 時間，秒） */
	pid_t monitor;                   /* 負責這個容器、等它結束的 minibox */
	unsigned long long monitor_start;
	pid_t pid;                       /* 容器的 PID 1 在 host 上的 PID */
	unsigned long long pid_start;
	bool detached;                   /* run -d：輸出寫進 log 檔，結束後保留紀錄 */
	bool autoremove;                 /* run -d --rm：結束後自動刪除紀錄 */
	bool rootfs;                     /* 有沒有 --rootfs（exec 要不要換環境變數） */
	struct security_opts security;   /* exec 進去的行程也要套用同樣的限制 */
	char image[DIGEST_LEN + 1];      /* --image 的 manifest digest，否則是空字串 */
	char ip[INET_ADDRSTRLEN];        /* bridge 模式的 IP，否則是空字串 */
	char cgroup[PATH_MAX];           /* 容器的 cgroup，沒有資源限制時是空字串 */
	char command[STATE_COMMAND_MAX]; /* 執行的指令 */
	char dir[PATH_MAX];              /* 紀錄所在的目錄（不寫進檔案） */
};

/*
 * minibox 存放執行狀態的目錄（容器的紀錄、overlay 暫存、IP 分配紀錄等）：
 *
 *   環境變數 MINIBOX_STATE_DIR（有設定的話）
 *   root 模式：     /var/lib/minibox
 *   rootless 模式： $XDG_DATA_HOME/minibox 或 ~/.local/share/minibox
 *
 * 結果寫進 out（長度 PATH_MAX），一定是絕對路徑。目錄不一定已經存在。
 */
int state_dir(bool rootless, char *out);

/* 名稱是否合法：英數字開頭，之後只能是英數字或 "_.-"，最長 STATE_NAME_MAX。 */
bool state_valid_name(const char *name);

/*
 * 建立新容器的紀錄。呼叫前先填好 st 的 name、command、detached、autoremove、
 * rootfs、security、image；這個函式會產生 ID、建立目錄 <state>/containers/<id>，並以
 * STATUS_CREATED 寫入紀錄，監控行程（monitor）是呼叫者自己。
 * 名稱已經被使用時失敗。
 */
int state_create(bool rootless, struct container_state *st);

/* 把 st 寫回它的紀錄檔（整個檔案原子地換掉）。 */
int state_save(const struct container_state *st);

/* 列出所有容器的紀錄，新的在前。*list 要由呼叫者 free()。 */
int state_list(bool rootless, struct container_state **list, size_t *count);

/*
 * 用名稱、完整 ID 或 ID 開頭的幾碼找出一個容器。
 * 找不到或對到不只一個時印出錯誤並回傳 -1。
 */
int state_find(bool rootless, const char *ref, struct container_state *st);

/* 容器實際的狀態：紀錄說還在執行、但監控行程已經不在時回傳 STATUS_DEAD。 */
enum container_status state_status(const struct container_state *st);

/* "created"、"running"、"exited"、"dead"。 */
const char *state_status_name(enum container_status status);

/* 容器目錄底下某個檔案的路徑，例如 state_file(st, "log", out)。 */
int state_file(const struct container_state *st, const char *name, char *out);

/* 刪除整個容器目錄（紀錄、log、overlay 的暫存）。 */
void state_remove(const struct container_state *st);

/* PID 是 pid、啟動時間是 start 的行程是否還活著（zombie 不算）。 */
bool state_process_alive(pid_t pid, unsigned long long start);

/*
 * 送訊號給 PID 是 pid、啟動時間是 start 的行程。
 * 行程已經不在也算成功（回傳 0）；失敗回傳 -1 並設定 errno。
 */
int state_process_kill(pid_t pid, unsigned long long start, int sig);

#endif /* MINIBOX_STATE_H */
