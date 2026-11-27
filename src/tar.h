#ifndef MINIBOX_TAR_H
#define MINIBOX_TAR_H

#include <stdbool.h>

#include "sha256.h"

/*
 * 從 fd 讀一個（已經解壓縮的）tar 串流，解開到目錄 dirfd 裡。用來解開
 * 映像檔的 layer，所以：
 *
 *   - 不會寫到 dirfd 以外：拒絕含有 ".." 的路徑，路徑上也不能經過 symlink
 *   - OCI 的 whiteout 轉成 overlayfs 的格式（".wh.<名稱>" 變成 0/0 字元
 *     裝置，".wh..wh..opq" 變成目錄的 opaque xattr）
 *   - rootless 時不設定擁有者（一般使用者不能 chown）
 *   - opaque 用 trusted.* 或 user.* xattr，和 overlay 掛載的方式一致
 *     （見 util.h 的 overlay_userxattr）
 *
 * hash 不是 NULL 時，讀到的每個位元組（包含結尾的填充）都會加進去，
 * 用來驗證解壓後的 digest（映像檔設定裡的 diff_id）。
 * 成功回傳 0；失敗印出錯誤並回傳 -1（dirfd 裡可能留下一部分的內容）。
 */
int tar_extract(int fd, int dirfd, bool rootless, struct sha256 *hash);

#endif /* MINIBOX_TAR_H */
