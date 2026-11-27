#ifndef MINIBOX_JSON_H
#define MINIBOX_JSON_H

#include <stdbool.h>
#include <stddef.h>

/*
 * 很小的 JSON 解析器，只用來讀 registry 回傳的 manifest、映像檔設定和 token。
 *
 * 解析後得到一串 token，依照在文件裡出現的順序排列（物件的 key 和 value
 * 各是一個 token）。token 用索引互相參照，0 是整份文件的根。
 * 例如 {"a":[1,2]} 會變成：
 *
 *   0 物件（1 個成員）  1 字串 "a"  2 陣列（2 個元素）  3 數字 1  4 數字 2
 */

enum json_type {
	JSON_OBJECT,
	JSON_ARRAY,
	JSON_STRING,
	JSON_NUMBER,
	JSON_TRUE,
	JSON_FALSE,
	JSON_NULL,
};

struct json_token {
	enum json_type type;
	size_t start, end; /* 在原文裡的範圍（字串不含引號） */
	int size;          /* 物件：成員數；陣列：元素數 */
	int next;          /* 這個值（包含它所有的子孫）之後的第一個 token */
};

struct json {
	const char *text;
	struct json_token *tok;
	int count, cap;
};

/* 解析 text（不需要以 '\0' 結尾）。成功回傳 0；失敗印出錯誤並回傳 -1。 */
int json_parse(struct json *j, const char *text, size_t len);
void json_free(struct json *j);

/* 物件 obj 裡 key 對應的值；沒有這個 key 或 obj 不是物件時回傳 -1。 */
int json_get(const struct json *j, int obj, const char *key);

/* 陣列 arr 的第 index 個元素；超出範圍或不是陣列時回傳 -1。 */
int json_at(const struct json *j, int arr, int index);

/* 陣列或物件的元素個數；其他型別（或 tok < 0）回傳 -1。 */
int json_len(const struct json *j, int tok);

/*
 * 把字串 token 解碼（處理 \n、é 這類跳脫字元）寫進 out。
 * 不是字串、太長、或含有 \u0000 時回傳 -1。
 */
int json_string(const struct json *j, int tok, char *out, size_t size);

/* 和 json_string 一樣，但結果用 malloc 配置（要 free）。失敗回傳 NULL。 */
char *json_strdup(const struct json *j, int tok);

/* 整數 token 的值。不是整數時回傳 false。 */
bool json_int(const struct json *j, int tok, long long *out);

#endif /* MINIBOX_JSON_H */
