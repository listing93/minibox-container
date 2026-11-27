#ifndef MINIBOX_CAPS_H
#define MINIBOX_CAPS_H

#include <stdint.h>

/*
 * capability 的集合用 64 位元的遮罩表示：第 N 個位元代表 capability N
 * （例如 CAP_NET_ADMIN 是 12）。CAPS_ALL 代表「全部」，套用時只會保留
 * 目前 kernel 支援的部分。
 */
#define CAPS_ALL (~(uint64_t)0)

/* 容器預設保留的 capability（和 docker 的預設值相同，共 14 個）。 */
uint64_t caps_default(void);

/* 目前 kernel 支援的所有 capability。 */
uint64_t caps_supported(void);

/*
 * 解析 --cap-add / --cap-drop 的參數，加進 *mask。可以用逗號分隔多個，
 * 大小寫都可以，"CAP_" 開頭可以省略："NET_ADMIN"、"cap_sys_time,mknod"。
 * "ALL" 代表全部。有不認得的名稱時印出錯誤並回傳 -1。
 */
int caps_parse(const char *list, uint64_t *mask);

/*
 * 算出容器最後保留的 capability（規則和 docker 一樣）：
 *   - drop 是 ALL：只保留 add 裡的
 *   - 否則：預設值加上 add，再拿掉 drop（同時出現在兩邊時以 drop 為準）
 */
uint64_t caps_resolve(uint64_t add, uint64_t drop);

/*
 * 限制 bounding set 並清空 ambient set：之後不論 exec 什麼程式（包括
 * setuid 或有 file capability 的程式），都不可能拿到 keep 以外的 capability。
 * 需要 CAP_SETPCAP。
 */
int caps_limit(uint64_t keep);

/* 把自己的 effective 和 permitted set 設成 keep，inheritable set 清空。 */
int caps_set(uint64_t keep);

#endif /* MINIBOX_CAPS_H */
