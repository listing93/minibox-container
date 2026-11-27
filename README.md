# minibox

用 C 從零打造的迷你 container runtime。只用 Linux 系統呼叫和 libc，
不依賴 Docker、runc 或任何第三方函式庫。

```console
$ make rootfs                 # 下載 Alpine minirootfs
$ ./build/minibox run --rootfs rootfs/alpine --hostname box1 /bin/sh
/ # cat /etc/alpine-release
3.24.4
/ # hostname
box1
/ # ps
PID   USER     TIME  COMMAND
    1 root      0:00 /bin/sh
    4 root      0:00 ps
```

## 進度

| 里程碑 | 功能 | 狀態 |
|---|---|---|
| **M1** | UTS / PID / mount namespace、獨立的 `/proc` | ✅ 完成 |
| **M2** | 獨立的根檔案系統（`pivot_root` 切換到 Alpine）、最小 `/dev` | ✅ 完成 |
| M3 | 用 cgroups v2 限制資源（記憶體、CPU、行程數） | ⏳ 下一步 |
| M4 | 用 overlayfs 做 copy-on-write 分層 | |
| M5 | 網路：network namespace、veth pair、bridge、NAT | |
| M6 | `run` / `ps` / `exec` / `stop` 子指令與容器狀態管理 | |
| 加分 | seccomp、capabilities、從 registry 拉 OCI 映像檔 | |

## 編譯與執行

需求：Linux（已在 Ubuntu 22.04、kernel 6.8 上測試）、`gcc`、`make`，
下載 rootfs 需要 `curl` 或 `wget`。

```sh
make                                              # 編譯出 build/minibox
make rootfs                                       # 下載 Alpine 到 rootfs/alpine
./build/minibox run --rootfs rootfs/alpine /bin/sh   # 在 Alpine 裡開 shell
./build/minibox run /bin/sh                       # 不指定 rootfs：沿用 host 的檔案系統
sudo ./build/minibox run ...                      # root 模式；不加 sudo 就是 rootless 模式
make test                                         # 執行整合測試
```

`run` 的選項：

| 選項 | 說明 |
|---|---|
| `-n`, `--hostname NAME` | 容器內的 hostname（預設 `minibox`） |
| `-r`, `--rootfs DIR` | 用 `DIR` 當容器的根檔案系統 |

結束碼沿用 shell 和 docker 的慣例：回傳指令本身的結束碼；被訊號 `N`
終止時回傳 `128 + N`；指令無法執行時回傳 `126` / `127`；minibox
本身失敗時回傳 `125`。

## 運作原理

### M1：namespace 與父子行程同步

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
                                           [--rootfs] 切換根目錄（見 M2）
                                           [否則] 重新掛載 /proc
                                           execvp(指令)
```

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

### M2：獨立的根檔案系統

```
mount(rootfs, rootfs, MS_BIND | MS_REC)   讓 rootfs 成為掛載點（pivot_root 的要求）
mount proc  → rootfs/proc                 趁 host 的 /proc 還在時掛（rootless 的限制）
mount tmpfs → rootfs/dev                  再從 host bind 進 null、zero、tty 等裝置
chdir(rootfs)
pivot_root(".", ".")                      rootfs 變成新的 "/"，舊根疊在上面
umount2(".", MNT_DETACH)                  拆掉舊根，容器裡再也碰不到 host 的檔案
```

- **為什麼用 `pivot_root` 而不是 `chroot`？** `chroot` 只改變路徑解析的
  起點，舊的根仍然掛在 mount namespace 裡，有權限的行程可以逃出去。
  `pivot_root` 換掉整個 mount namespace 的根，再把舊根卸載，容器裡就
  沒有任何路徑能通到 host。
- **`/proc` 的掛載順序。** 在 user namespace 裡，kernel 只允許「已經有一個
  完整可見的 `/proc`」時再掛新的 proc，所以必須在拆掉舊根之前掛。
- **rootless 的 `/dev`。** 非特權使用者不能用 `mknod` 建裝置檔，所以改成
  建一個 tmpfs，再把 host 的幾個基本裝置 bind mount 進來（rootless 的
  runc / podman 也是這樣做）。磁碟等其他裝置完全看不到。
- **乾淨的環境變數。** host 的 `PATH` 等環境變數在容器裡沒有意義，所以換成
  一組預設值（`PATH`、`HOME`、`HOSTNAME`，以及保留 `TERM`）。
- **目前的限制。** 容器的寫入會直接改到 rootfs 目錄；M4 會用 overlayfs
  讓 rootfs 保持唯讀、可以被多個容器共用。

## 專案結構

```
src/main.c              命令列解析與子指令
src/container.c         namespace、clone()、父子行程同步
src/rootfs.c            pivot_root、/proc、/dev（M2）
src/util.c              錯誤訊息與小工具函式
scripts/get-rootfs.sh   下載並驗證 Alpine minirootfs
tests/test_m1.sh        M1 整合測試
tests/test_m2.sh        M2 整合測試（需要先 make rootfs）
```
