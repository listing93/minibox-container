#ifndef MINIBOX_UTIL_H
#define MINIBOX_UTIL_H

/* 在 stderr 印出 "minibox: <訊息>"。 */
void log_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* 和 log_error() 一樣，但結尾加上 ": <strerror(errno)>"，且不改變 errno。 */
void log_errno(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/*
 * 用一次 write(2) 把字串寫進一個已存在的檔案（例如 /proc 底下的檔案）。
 * 有些 kernel 檔案（例如 /proc/<pid>/uid_map）規定必須一次寫完。
 * 成功回傳 0；失敗回傳 -1 並設定 errno。
 */
int write_file(const char *path, const char *content);

#endif /* MINIBOX_UTIL_H */
