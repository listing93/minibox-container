#ifndef MINIBOX_REGISTRY_H
#define MINIBOX_REGISTRY_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

/* "sha256:" 加上 64 個十六進位字元 */
#define DIGEST_LEN 71

/*
 * 完整映像檔名稱的最大長度，例如 "docker.io/library/alpine:3.20"。
 * 要放得下 struct image_ref 每個欄位都是最長的情況。
 */
#define IMAGE_NAME_MAX 1024

/*
 * 映像檔的名稱，規則和 docker 一樣：
 *
 *   alpine                 → docker.io/library/alpine:latest
 *   alpine:3.20            → docker.io/library/alpine:3.20
 *   user/app               → docker.io/user/app:latest
 *   ghcr.io/org/app:v1     → ghcr.io/org/app:v1（第一段有 "." 或 ":" 就是主機）
 *   alpine@sha256:<64 碼>  → 用 digest 指定，內容永遠不會變
 */
struct image_ref {
	char domain[256]; /* "docker.io" */
	char repo[256];   /* "library/alpine" */
	char tag[129];    /* "3.20"；只有 digest 時是空字串 */
	char digest[DIGEST_LEN + 1]; /* "sha256:..."；沒有時是空字串 */
};

/* 解析名稱。格式不對時印出錯誤並回傳 -1。 */
int ref_parse(const char *name, struct image_ref *ref);

/* 完整的名稱："docker.io/library/alpine:3.20" 或 "...@sha256:..."。 */
void ref_format(const struct image_ref *ref, char *out, size_t size);

/* "sha256:" 加上 64 個小寫十六進位字元？ */
bool digest_valid(const char *digest);

/* 和一個 registry 的連線狀態（其實是 token，每個 HTTP 請求都是一次 curl）。 */
struct registry {
	const struct image_ref *ref;
	char host[256];         /* 實際連線的主機，docker.io 是 registry-1.docker.io */
	char tmpdir[PATH_MAX];  /* 放 HTTP header 等暫存檔的目錄 */
	char *token;            /* Bearer token，第一次收到 401 時才去拿 */
};

/* 準備連到 ref 所在的 registry；暫存檔放在 tmpdir（呼叫者負責刪除）。 */
void registry_init(struct registry *r, const struct image_ref *ref,
		   const char *tmpdir);
void registry_free(struct registry *r);

/*
 * 下載 manifest（reference 是 tag 或 digest），內容用 malloc 放進 *body，
 * Content-Type 寫進 type。不驗證 digest，由呼叫者自己比對。
 */
int registry_get_manifest(struct registry *r, const char *reference,
			  char **body, size_t *len, char *type, size_t type_size);

/* 下載 blob 到 path，確認大小和 SHA-256 都和 digest 相符才算成功。 */
int registry_get_blob(struct registry *r, const char *digest, long long size,
		      const char *path);

#endif /* MINIBOX_REGISTRY_H */
