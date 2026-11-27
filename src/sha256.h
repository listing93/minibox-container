#ifndef MINIBOX_SHA256_H
#define MINIBOX_SHA256_H

#include <stddef.h>
#include <stdint.h>

/* 十六進位的 SHA-256 長度（不含結尾的 '\0'）。 */
#define SHA256_HEX_LEN 64

struct sha256 {
	uint32_t state[8];
	uint64_t length;      /* 目前為止的位元組數 */
	uint8_t block[64];    /* 還沒湊滿 64 bytes 的資料 */
	size_t used;
};

void sha256_init(struct sha256 *ctx);
void sha256_update(struct sha256 *ctx, const void *data, size_t len);

/* 算出結果，寫成 64 個小寫十六進位字元加 '\0'（hex 至少要 65 bytes）。 */
void sha256_final_hex(struct sha256 *ctx, char *hex);

/* 一次算完一段記憶體。 */
void sha256_hex(const void *data, size_t len, char *hex);

/* 算整個檔案。失敗回傳 -1 並設定 errno。 */
int sha256_file(const char *path, char *hex);

#endif /* MINIBOX_SHA256_H */
