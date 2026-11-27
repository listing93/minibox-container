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
| **M3** | 用 cgroups v2 限制資源（記憶體、CPU、行程數），支援 rootless | ✅ 完成 |
| **M4** | 用 overlayfs 做 copy-on-write 根目錄與分層（`--layer`） | ✅ 完成 |
| **M5** | 網路：network namespace、veth pair、bridge、NAT（自己實作 rtnetlink） | ✅ 完成 |
| M6 | `run` / `ps` / `exec` / `stop` 子指令與容器狀態管理 | ⏳ 下一步 |
| 加分 | seccomp、capabilities、從 registry 拉 OCI 映像檔 | |

## 編譯與執行

需求：Linux（已在 Ubuntu 22.04、kernel 6.8 上測試）、`gcc`、`make`，
下載 rootfs 需要 `curl` 或 `wget`。

```sh
make                                              # 編譯出 build/minibox
make rootfs                                       # 下載 Alpine 到 rootfs/alpine
./build/minibox run --rootfs rootfs/alpine /bin/sh   # 在 Alpine 裡開 shell
./build/minibox run -r rootfs/alpine -l myapp /bin/sh  # 再疊一層 myapp 目錄
./build/minibox run /bin/sh                       # 不指定 rootfs：沿用 host 的檔案系統
sudo ./build/minibox run ...                      # root 模式；不加 sudo 就是 rootless 模式
sudo ./build/minibox run -m 64m -c 0.5 -p 50 ...  # 限制記憶體、CPU、行程數
sudo ./build/minibox run -r rootfs/alpine --net bridge /bin/sh  # 有自己 IP、可以連外
make test                                         # 執行整合測試
```

`run` 的選項：

| 選項 | 說明 |
|---|---|
| `-n`, `--hostname NAME` | 容器內的 hostname（預設 `minibox`） |
| `-r`, `--rootfs DIR` | 用 `DIR` 當容器的根檔案系統（唯讀，容器的寫入另外存放） |
| `-l`, `--layer DIR` | 在 rootfs 上面再疊一層唯讀的 `DIR`，可以重複指定，越後面越上層 |
| `-m`, `--memory SIZE` | 記憶體上限，例如 `64m`、`1g`（同時禁用 swap） |
| `-c`, `--cpus N` | CPU 上限，例如 `0.5` 代表半顆 CPU |
| `-p`, `--pids N` | 容器內最多可以有幾個行程 |
| `-N`, `--net MODE` | 網路模式：`none`（預設，只有 lo）、`host`（和 host 共用）、`bridge`（自己的 IP，經過 NAT 連外，需要 root） |

### rootless 模式的資源限制

非 root 使用者不能修改系統的 cgroup，要透過 systemd 取得一個「委派」給
自己的 cgroup：

```sh
systemd-run --user --scope -p Delegate=yes ./build/minibox run -m 64m -p 50 /bin/sh
```

Ubuntu 22.04 的 systemd 預設只委派 `memory` 和 `pids` 給一般使用者，所以
rootless 模式下 `--cpus` 會回報錯誤。想要 rootless 也能限制 CPU，可以
（用 sudo）加上這個設定，然後登出再登入：

```sh
sudo mkdir -p /etc/systemd/system/user@.service.d
printf '[Service]\nDelegate=cpu cpuset io memory pids\n' |
	sudo tee /etc/systemd/system/user@.service.d/delegate.conf
sudo systemctl daemon-reload
```

結束碼沿用 shell 和 docker 的慣例：回傳指令本身的結束碼；被訊號 `N`
終止時回傳 `128 + N`；指令無法執行時回傳 `126` / `127`；minibox
本身失敗時回傳 `125`。

使用 `--rootfs` 時，每個容器的寫入會暫存在
`~/.local/share/minibox/containers/<容器 ID>/`（root 模式是
`/var/lib/minibox/containers/<容器 ID>/`），容器結束就刪除。可以用環境變數
`MINIBOX_STATE_DIR` 換到別的位置。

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
[有限制] 移進 cgroup（見 M3）
[bridge] 建立 veth 接上 bridge（見 M5）
write(pipe) ──────────────────────────────► 繼續執行
waitpid()                                  sethostname()
                                           設定自己的網路（見 M5）
                                           mount("/", MS_REC | MS_PRIVATE)
                                           [--rootfs] 掛載 overlay（見 M4）
                                                      切換根目錄（見 M2）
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
- **rootfs 不會被修改。** 從 M4 開始，容器切換進去的其實是 overlayfs
  合併後的目錄，寫入都進到每個容器自己的可寫入層（見 M4）。

### M3：用 cgroups v2 限制資源

cgroups v2 是掛在 `/sys/fs/cgroup` 的一棵目錄樹。建一個目錄就是建一個
cgroup，寫入 `memory.max`、`cpu.max`、`pids.max` 就是設定限制，把 PID
寫進 `cgroup.procs` 就是把行程放進去。

```
root 模式                               rootless 模式（systemd 委派的 scope）
/sys/fs/cgroup/                         .../run-xxxx.scope/   subtree_control: +memory +pids
└── minibox/   subtree_control: ...     ├── supervisor/       minibox 自己
    └── <pid>/ memory.max ...           └── <pid>/            容器：memory.max、pids.max
```

- **先放進 cgroup，再放行。** 子行程還卡在同步 pipe 上時，父行程就把它
  移進 cgroup，所以容器從第一個指令開始就受到限制。
- **「內部行程限制」。** cgroup 一旦把 controller 開放給子 cgroup，自己就
  不能再有行程。rootless 模式下 minibox 本來就待在 scope 裡，所以要先把
  自己移到 `supervisor` 這個葉節點，scope 才能開啟 controller。
- **controller 要一層一層開。** 子 cgroup 要用 `memory`，路徑上每一層的
  `cgroup.subtree_control` 都要先開啟 `+memory`。
- **記憶體上限禁用 swap。** 同時把 `memory.swap.max` 設成 0，超過上限就
  直接被 OOM killer 終止，minibox 會從 `memory.events` 看出原因並提示。
- **用完就清掉。** 容器結束後刪除它的 cgroup 目錄；沒有指定任何限制時
  完全不建立 cgroup。

### M4：overlayfs 與分層

overlayfs 把好幾個目錄疊成一個。下面的層都是唯讀的，容器的所有寫入都
進到最上面的 `upper`：

```
merged/    容器看到的根目錄（pivot_root 到這裡）
  ↑ 合併
upper/     可寫入層：每個容器一份，容器結束就刪除
--layer    唯讀層（可以有好幾層，越後面越上層）
--rootfs   最底層的唯讀層（例如 Alpine）
```

- **讀檔**從最上層往下找；**改檔**先把下層的檔案複製到 `upper` 再改
  （copy-up）；**刪檔**在 `upper` 放一個 whiteout（裝置號碼 0/0 的字元
  裝置）把下層的檔案遮住。所以 rootfs 永遠保持原樣，可以讓很多容器同時
  共用，Docker 映像檔的分層也是同一個原理。
- **rootless 的 overlayfs。** Linux 5.11 起可以在 user namespace 裡掛載
  overlayfs。真正的 root 用 `trusted.*` xattr 記錄目錄狀態，一般使用者寫
  不了，所以 rootless 模式要加 `userxattr` 選項改用 `user.*` xattr。
- **清理的陷阱。** overlayfs 會在 `work/` 裡建一個權限 `000` 的目錄，
  連 `rm -rf` 都刪不掉。minibox 的清理函式會先把權限改回來，而且不會
  跟著 symlink 走，避免容器在 `upper` 裡放 symlink 誘導它刪到別的地方。
- **每次執行都是乾淨的。** 每個容器有一個隨機的 12 碼 ID 和自己的
  `upper`，同時執行的容器互不影響；不管正常結束、失敗或指令找不到，
  都會刪掉暫存目錄。

### M5：網路

| 模式 | 說明 |
|---|---|
| `none`（預設） | 自己的 network namespace，只有啟用的 `lo`，完全連不出去 |
| `host` | 不建立 network namespace，和 host 共用網路與 DNS 設定 |
| `bridge` | 和 Docker 預設的網路一樣，需要 root |

```
容器 A  eth0 10.200.0.2 ─┐ veth pair
容器 B  eth0 10.200.0.3 ─┼──── minibox0 bridge (10.200.0.1) ── IP 轉送 + NAT ── 外部網路
                         ┘
```

- **自己實作 rtnetlink。** 建立 bridge、veth pair、設定 IP 和路由，都是
  直接透過 netlink socket 送訊息給 kernel（`src/netlink.c`），也就是
  `ip` 指令底層做的事，不依賴任何外部函式庫。只有 NAT 規則是呼叫
  `iptables` 指令設定。
- **一次建好 veth 的兩端。** 建立 veth pair 時，直接把另一端放進容器的
  network namespace 並命名成 `eth0`。host 端由父行程接上 bridge，容器端的
  IP、路由由子行程在自己的 namespace 裡設定，兩邊用同一條同步 pipe 協調。
- **IP 分配不會撞號。** 每個分配出去的 IP 是 `<state>/network/leases/` 裡的
  一個檔案，用 `O_EXCL` 建立，兩個容器同時啟動也不會拿到同一個 IP。
  minibox 被 `kill -9` 來不及釋放時，下次會發現持有者的 PID 不在了，把
  IP 收回來。
- **DNS 的陷阱。** Ubuntu 的 `/etc/resolv.conf` 指向 `127.0.0.53`
  （systemd-resolved），但在容器自己的 network namespace 裡 `127.0.0.53`
  是容器自己。所以 bridge 模式改用 systemd-resolved 背後真正的 DNS
  伺服器，寫進容器的 `/etc/resolv.conf`，並在 `/etc/hosts` 加上容器的
  hostname。
- **用完就清掉，設定可以重複使用。** 容器的 network namespace 消失時，
  veth 會跟著消失，minibox 再釋放 IP。bridge、NAT 規則和 IP 轉送會保留給
  之後的容器使用；iptables 規則會先檢查，不會重複加。
- **沒有 root 也能測。** `unshare --user --map-root-user --net` 會建立一個
  有自己網路的沙盒，裡面的使用者可以建立 bridge 和 NAT 規則，但不會動到
  真正的 host。rootless 模式下 `make test` 會自動在沙盒裡測 bridge 模式。

## 專案結構

```
src/main.c              命令列解析與子指令
src/container.c         namespace、clone()、父子行程同步
src/rootfs.c            pivot_root、/proc、/dev（M2）
src/cgroup.c            cgroups v2 資源限制（M3）
src/overlay.c           overlayfs 與分層（M4）
src/network.c           網路模式、IP 分配、NAT、DNS（M5）
src/netlink.c           rtnetlink：bridge、veth、IP、路由（M5）
src/state.c             狀態目錄的位置
src/util.c              錯誤訊息、檔案與目錄的小工具函式
scripts/get-rootfs.sh   下載並驗證 Alpine minirootfs
tests/test_m1.sh        M1 整合測試
tests/test_m2.sh        M2 整合測試（需要先 make rootfs）
tests/test_m3.sh        M3 整合測試（rootless 模式會用 systemd-run）
tests/test_m4.sh        M4 整合測試（需要先 make rootfs）
tests/test_m5.sh        M5 整合測試（bridge 部分在 test_m5_bridge.sh）
```
