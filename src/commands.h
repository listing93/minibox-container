#ifndef MINIBOX_COMMANDS_H
#define MINIBOX_COMMANDS_H

/*
 * 管理容器的子指令（M6）。參數和 main() 一樣，argv[0] 是子指令的名稱。
 * 回傳值就是 minibox 的結束碼。
 */
int cmd_ps(int argc, char **argv);
int cmd_exec(int argc, char **argv);
int cmd_logs(int argc, char **argv);
int cmd_stop(int argc, char **argv);
int cmd_rm(int argc, char **argv);

#endif /* MINIBOX_COMMANDS_H */
