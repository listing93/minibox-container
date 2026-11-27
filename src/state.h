#ifndef MINIBOX_STATE_H
#define MINIBOX_STATE_H

#include <stdbool.h>

/*
 * minibox 存放執行狀態的目錄（容器的 overlay 暫存、IP 分配紀錄等）：
 *
 *   環境變數 MINIBOX_STATE_DIR（有設定的話）
 *   root 模式：     /var/lib/minibox
 *   rootless 模式： $XDG_DATA_HOME/minibox 或 ~/.local/share/minibox
 *
 * 結果寫進 out（長度 PATH_MAX），一定是絕對路徑。目錄不一定已經存在。
 */
int state_dir(bool rootless, char *out);

#endif /* MINIBOX_STATE_H */
