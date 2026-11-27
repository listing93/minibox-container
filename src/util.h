#ifndef MINIBOX_UTIL_H
#define MINIBOX_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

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

/*
 * 讀取小檔案（例如 cgroup 的設定檔）到 buf，並在結尾補上 '\0'。
 * 超過 size - 1 的部分會被截斷。成功回傳讀到的位元組數；失敗回傳 -1
 * 並設定 errno。
 */
int read_file(const char *path, char *buf, size_t size);

/* 產生 len 個十六進位字元的隨機字串（buf 至少要有 len + 1 個位元組）。 */
int random_id(char *buf, size_t len);

/* 和 mkdir -p 一樣：建立目錄，以及路徑上所有還不存在的上層目錄。 */
int mkdir_p(const char *path, mode_t mode);

/*
 * 和 rm -rf 一樣刪除整個目錄樹，但：
 *   - 不會跟著 symlink 走，只刪除 symlink 本身
 *   - 遇到沒有權限的目錄（例如 overlayfs 的 work/work，權限是 000）
 *     會先把權限改成 0700 再進去
 * 全部刪除成功回傳 0，否則回傳 -1。
 */
int remove_tree(const char *path);

/*
 * 執行外部指令並等它結束。不經過 shell，所以參數不會被 shell 解讀。
 * quiet 為 true 時丟掉它的 stdout / stderr。
 * 回傳指令的結束碼；指令不存在回傳 127；無法執行回傳 -1。
 */
int run_command(const char *const argv[], bool quiet);

/*
 * 讀取 /proc/<pid>/stat 裡行程的狀態（'R'、'S'、'Z' ...）和啟動時間
 * （開機後經過的 clock tick 數）。不需要的欄位可以傳 NULL。
 * 成功回傳 0；行程不存在時回傳 -1 並設定 errno。
 */
int proc_stat(pid_t pid, char *state, unsigned long long *starttime);

/* 睡 ms 毫秒。 */
void sleep_ms(long ms);

/*
 * overlayfs 要不要用 user.* xattr（userxattr 選項）。trusted.* xattr 只有
 * 最外層 user namespace 的 root 能寫，所以 rootless 模式、或是以 root 身分
 * 跑在別的 user namespace 裡（例如另一個容器、unshare 沙盒）都要用 user.*。
 */
bool overlay_userxattr(bool rootless);

#endif /* MINIBOX_UTIL_H */
