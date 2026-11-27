#ifndef MINIBOX_ROOTFS_H
#define MINIBOX_ROOTFS_H

/*
 * 在子行程裡呼叫（已經在新的 mount namespace，且掛載已設為 private）：
 * 把 rootfs 變成容器的根目錄，並在裡面準備好 /proc 和 /dev。
 *
 * rootfs 必須是絕對路徑。成功回傳 0，失敗回傳 -1（已印出錯誤訊息）。
 */
int rootfs_enter(const char *rootfs);

#endif /* MINIBOX_ROOTFS_H */
