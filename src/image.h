#ifndef MINIBOX_IMAGE_H
#define MINIBOX_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "registry.h"

/* 一個已經下載到本機的映像檔 */
struct image {
	char name[IMAGE_NAME_MAX];     /* "docker.io/library/alpine:3.20" */
	char manifest[DIGEST_LEN + 1]; /* 這個平台的 manifest 的 digest */
	char config[DIGEST_LEN + 1];   /* 設定檔的 digest（IMAGE ID 就是它的前 12 碼） */
	int nlayers;
	char **layers;     /* 解開的 layer 目錄（絕對路徑），最底層在前 */
	char **env;        /* "KEY=VALUE"，以 NULL 結尾；沒有時是 NULL */
	char **entrypoint; /* 以 NULL 結尾；沒有時是 NULL */
	char **cmd;        /* 以 NULL 結尾；沒有時是 NULL */
	char *workdir;     /* 預設的工作目錄；沒有時是 NULL */
	char *user;        /* 映像檔指定的使用者；沒有時是 NULL */
	long long created; /* 建立時間（Unix 時間）；不知道時是 0 */
	long long size;    /* 所有 layer 壓縮後的大小（下載的大小） */
};

/*
 * 從 registry 下載映像檔，進度印到 out。本機已經有的 layer 不會重新下載。
 * （run 自動下載時印到 stderr，stdout 只留給 run -d 印出的容器 ID。）
 */
int image_pull(bool rootless, const char *name, FILE *out);

/*
 * 從本機讀出映像檔。本機沒有這個名稱時回傳 -1、errno 設成 ENOENT，
 * 而且不印錯誤（讓 run 可以自動 pull）。
 */
int image_load(bool rootless, const char *name, struct image *img);

/* 用 manifest 的 digest 讀出映像檔（exec 用：容器紀錄裡存的是 digest）。 */
int image_load_digest(bool rootless, const char *manifest, struct image *img);

void image_free(struct image *img);

/* 列出本機所有的映像檔，用完要呼叫 image_free_list。 */
int image_list(bool rootless, struct image **list, size_t *count);
void image_free_list(struct image *list, size_t count);

/*
 * 刪除一個映像檔名稱（minibox rmi）。沒有別的名稱指向同一個映像檔、也沒有
 * 容器在用時，把用不到的 manifest、設定檔和 layer 一起刪掉。
 */
int image_remove(bool rootless, const char *name);

/*
 * 鎖住本機的映像檔倉庫（op 是 LOCK_SH 或 LOCK_EX），回傳 fd，close 就解鎖。
 * pull 和 rmi 拿 LOCK_EX；run 從找到映像檔到建好容器紀錄之間拿 LOCK_SH，
 * 這段時間 rmi 就不會把它的 layer 刪掉。
 */
int image_lock(bool rootless, int op);

#endif /* MINIBOX_IMAGE_H */
