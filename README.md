# minibox

用 C 從零打造的迷你 container runtime。只用 Linux 系統呼叫和 libc，
不依賴 Docker、runc 或任何第三方函式庫。

```console
$ ./build/minibox run --hostname box1 /bin/sh
# hostname
box1
# echo $$
1
# ps -e -o pid,comm
    PID COMMAND
      1 sh
      3 ps
# id
uid=0(root) gid=0(root) groups=0(root),65534(nogroup)
```

## 進度

| 里程碑 | 功能 | 狀態 |
|---|---|---|
| **M1** | UTS / PID / mount namespace、獨立的 `/proc` | ✅ 完成 |
| M2 | 獨立的根檔案系統（用 `pivot_root` 切換到 Alpine） | ⏳ 下一步 |
| M3 | 用 cgroups v2 限制資源（記憶體、CPU、行程數） | |
| M4 | 用 overlayfs 做 copy-on-write 分層 | |
| M5 | 網路：network namespace、veth pair、bridge、NAT | |
| M6 | `run` / `ps` / `exec` / `stop` 子指令與容器狀態管理 | |
| 加分 | seccomp、capabilities、從 registry 拉 OCI 映像檔 | |

## 編譯與執行

需求：Linux（已在 Ubuntu 22.04、kernel 6.8 上測試）、`gcc`、`make`。

```sh
make                                   # 編譯出 build/minibox
sudo ./build/minibox run /bin/sh       # root 模式
./build/minibox run /bin/sh            # rootless 模式（使用 user namespace）
make test                              # 執行整合測試
```

`run` 的選項：

| 選項 | 說明 |
|---|---|
| `-n`, `--hostname NAME` | 容器內的 hostname（預設 `minibox`） |

結束碼沿用 shell 和 docker 的慣例：回傳指令本身的結束碼；被訊號 `N`
終止時回傳 `128 + N`；指令無法執行時回傳 `126` / `127`；minibox
本身失敗時回傳 `125`。

## 運作原理（M1）

```
父行程（minibox，在 host 上）           子行程（新 namespace 裡的 PID 1）
-----------------------------           ---------------------------------
pipe2()
clone(CLONE_NEWUTS | CLONE_NEWPID
      | CLONE_NEWNS [| CLONE_NEWUSER]) ──► child_main()
                                           prctl(PR_SET_PDEATHSIG, SIGKILL)
[rootless] 寫入 uid_map / gid_map          read(pipe) 阻塞等待
write(pipe) ──────────────────────────────► 繼續執行
waitpid()                                  sethostname()
                                           mount("/", MS_REC | MS_PRIVATE)
                                           重新掛載 /proc
                                           execvp(指令)
```

重點：

- **用 `clone()` 搭配 namespace 旗標。** 子行程一開始就在全新的 UTS、PID、
  mount namespace 裡，所以可以改自己的 hostname、成為 PID 1，並擁有
  獨立的掛載表。
- **父子行程用 pipe 同步。** 有些設定（例如寫入 uid/gid map）必須由父行程
  在子行程建立之後、開始執行之前完成。子行程會卡在 pipe 上，直到父行程
  說「可以開始」；如果讀到 EOF，代表父行程失敗了，子行程就直接結束。
- **掛載 `/proc` 之前先設成 `MS_PRIVATE`。** systemd 把 `/` 設成 shared，
  不這樣做的話，新的 `/proc` 會傳播回 host，把 host 的 `/proc` 弄壞。
- **Rootless 模式。** 不是以 root 執行時，minibox 會多加 `CLONE_NEWUSER`，
  把目前的使用者對應成容器內的 uid 0。
- **不會留下孤兒容器。** 用 `PR_SET_PDEATHSIG`，minibox 被殺掉時容器也會
  跟著結束。
- **PID 1 的特殊行為。** 對 namespace 裡的 PID 1，kernel 只會送出它有註冊
  處理函式的訊號，連從容器內執行 `kill -9 1` 都會被忽略。測試裡有示範
  這一點，這也是為什麼真正的 runtime 會提供 init 行程（`docker run --init`）。

## 專案結構

```
src/main.c         命令列解析與子指令
src/container.c    namespace、clone()、父子行程同步
src/util.c         錯誤訊息與小工具函式
tests/test_m1.sh   整合測試（root 與 rootless 模式都能跑）
```
