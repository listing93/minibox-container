# minibox

用 C 從零打造的迷你 container runtime。只用 Linux 系統呼叫和 libc，
不依賴 Docker、runc 或任何第三方函式庫。可以直接執行 Docker Hub 上的映像檔：

```console
$ ./build/minibox pull python:3.12-alpine
Pulling docker.io/library/python:3.12-alpine (linux/amd64)
  881fc932939e: downloading 3.7 MB
  881fc932939e: done
  aa121b1b1cdb: downloading 402.3 kB
  aa121b1b1cdb: done
  113b91713f05: downloading 13.1 MB
  113b91713f05: done
  cc36311dc778: downloading 0.2 kB
  cc36311dc778: done
Digest: sha256:a61cbd76a882645de7f91423329fe43a67eed60d7da24f9e5331414bb3618b20
Pulled docker.io/library/python:3.12-alpine (image ID 4076016aea54)
$ ./build/minibox run --image python:3.12-alpine python3 -c "import platform; print(platform.python_version())"
3.12.16
$ ./build/minibox run --image alpine cat /etc/alpine-release   # 本機沒有就自動下載
Unable to find image 'alpine' locally
Pulling docker.io/library/alpine:latest (linux/amd64)
  881fc932939e: already exists                                  # 和 python 共用最底層
Digest: sha256:0f49f331d9212aff11b932863be4eb01cdf962969aa86dab7d1ee21ac6f5f52b
Pulled docker.io/library/alpine:latest (image ID 3ea06e4cb95e)
3.24.4
$ ./build/minibox images
REPOSITORY                            TAG               IMAGE ID      CREATED           SIZE
python                                3.12-alpine       4076016aea54  21 days ago       17.2 MB
alpine                                latest            3ea06e4cb95e  21 days ago       3.7 MB
```

也可以直接用一個目錄當根檔案系統：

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

像 Docker 一樣在背景執行、查看、進入和停止容器：

```console
$ ./build/minibox run -d --name web --rootfs rootfs/alpine sh -c 'echo web started; exec sleep 1000'
f9a227971187
$ ./build/minibox ps
CONTAINER ID  NAME              STATUS        PID      IP            CREATED           COMMAND
f9a227971187  web               running       620678   -             1 second ago      sh -c echo web started; exec sleep 1000
$ ./build/minibox exec web ps
PID   USER     TIME  COMMAND
    1 root      0:00 sleep 1000
    2 root      0:00 ps
$ ./build/minibox logs web
web started
$ ./build/minibox stop web       # sleep 不處理 SIGTERM，10 秒後改送 SIGKILL
web
$ ./build/minibox ps -a
CONTAINER ID  NAME              STATUS        PID      IP            CREATED           COMMAND
f9a227971187  web               exited (137)  -        -             11 seconds ago    sh -c echo web started; exec sleep 1000
$ ./build/minibox rm web
web
```

容器裡的 root 只保留必要的權限，危險的系統呼叫被 seccomp 擋下：

```console
$ ./build/minibox run --rootfs rootfs/alpine sh -c 'setpriv -d | tail -1; hostname evil; unshare -U sh; cat /proc/kcore | wc -c'
Capability bounding set: chown,dac_override,fowner,fsetid,kill,setgid,setuid,setpcap,net_bind_service,net_raw,sys_chroot,mknod,audit_write,setfcap
hostname: sethostname: Operation not permitted
unshare: unshare(0x10000000): Operation not permitted
0
$ ./build/minibox run --rootfs rootfs/alpine --cap-drop ALL --cap-add NET_BIND_SERVICE setpriv -d | tail -1
Capability bounding set: net_bind_service
```

## 進度

| 里程碑 | 功能 | 狀態 |
|---|---|---|
| **M1** | UTS / PID / mount namespace、獨立的 `/proc` | ✅ 完成 |
| **M2** | 獨立的根檔案系統（`pivot_root` 切換到 Alpine）、最小 `/dev` | ✅ 完成 |
| **M3** | 用 cgroups v2 限制資源（記憶體、CPU、行程數），支援 rootless | ✅ 完成 |
| **M4** | 用 overlayfs 做 copy-on-write 根目錄與分層（`--layer`） | ✅ 完成 |
| **M5** | 網路：network namespace、veth pair、bridge、NAT（自己實作 rtnetlink） | ✅ 完成 |
| **M6** | 背景執行與 `ps` / `exec` / `logs` / `stop` / `rm` 子指令、容器狀態管理 | ✅ 完成 |
| 加分 | capabilities、seccomp、`/proc` 與裝置檔的保護 | ✅ 完成 |
| 加分 | 從 registry 下載 OCI 映像檔（`pull` / `images` / `rmi`、`run --image`） | ✅ 完成 |

## 編譯與執行

需求：Linux（已在 Ubuntu 22.04、kernel 6.8 上測試）、`gcc`、`make`。
下載映像檔需要 `curl`（HTTPS）和 `gzip`；`make rootfs` 需要 `curl` 或
`wget`。測試另外用到 `python3`。

```sh
make                                              # 編譯出 build/minibox
./build/minibox run --image alpine /bin/sh        # 執行 Docker Hub 的映像檔
./build/minibox run --image redis:7-alpine        # 執行映像檔的預設指令
make rootfs                                       # 下載 Alpine 到 rootfs/alpine
./build/minibox run --rootfs rootfs/alpine /bin/sh   # 在 Alpine 裡開 shell
./build/minibox run -r rootfs/alpine -l myapp /bin/sh  # 再疊一層 myapp 目錄
./build/minibox run /bin/sh                       # 不指定 rootfs：沿用 host 的檔案系統
sudo ./build/minibox run ...                      # root 模式；不加 sudo 就是 rootless 模式
sudo ./build/minibox run -m 64m -c 0.5 -p 50 ...  # 限制記憶體、CPU、行程數
sudo ./build/minibox run -r rootfs/alpine --net bridge /bin/sh  # 有自己 IP、可以連外
./build/minibox run -d --name web -r rootfs/alpine sleep 1000  # 在背景執行
./build/minibox exec web /bin/sh                  # 進入執行中的容器
./build/minibox run --cap-add NET_ADMIN ...       # 多保留一個 capability
make test                                         # 執行整合測試
```

子指令：

| 子指令 | 說明 |
|---|---|
| `run [選項] <指令>` | 在新的容器裡執行指令（選項見下表） |
| `ps [-a] [-q]` | 列出執行中的容器；`-a` 包含已經結束的，`-q` 只印 ID |
| `exec <容器> <指令>` | 在執行中的容器裡執行指令（同樣的 namespace、根目錄、cgroup） |
| `logs [-f] <容器>` | 印出背景容器的輸出；`-f` 持續輸出直到容器結束 |
| `stop [-t 秒數] <容器>...` | 先送 SIGTERM，逾時（預設 10 秒）再送 SIGKILL |
| `rm [-f] <容器>...` | 刪除已經結束的容器；`-f` 先停掉執行中的容器 |
| `pull <映像檔>` | 從 registry 下載映像檔，例如 `alpine`、`python:3.12-alpine`、`quay.io/prometheus/busybox`、`alpine@sha256:...` |
| `images [-q]` | 列出下載好的映像檔（SIZE 是下載的大小） |
| `rmi <映像檔>...` | 刪除映像檔；沒有別的映像檔在用的 layer 一起刪掉 |

`<容器>` 可以是名稱、完整 ID，或是 ID 開頭不重複的幾碼。

`run` 的選項：

| 選項 | 說明 |
|---|---|
| `-d`, `--detach` | 在背景執行，印出容器 ID；輸出寫進 log，用 `logs` 查看 |
| `--name NAME` | 幫容器取名字，之後可以用名字指定它 |
| `--rm` | 背景容器結束後自動刪除（前景容器結束後一律自動刪除） |
| `-n`, `--hostname NAME` | 容器內的 hostname（預設 `minibox`） |
| `--image IMAGE` | 執行映像檔（本機沒有就先下載）；指令可以省略，給了參數就取代映像檔的 `CMD` |
| `--entrypoint CMD` | 換掉映像檔的 `ENTRYPOINT`（`""` 代表不要） |
| `-r`, `--rootfs DIR` | 用 `DIR` 當容器的根檔案系統（唯讀，容器的寫入另外存放） |
| `-l`, `--layer DIR` | 在 rootfs 或映像檔上面再疊一層唯讀的 `DIR`，可以重複指定，越後面越上層 |
| `-m`, `--memory SIZE` | 記憶體上限，例如 `64m`、`1g`（同時禁用 swap） |
| `-c`, `--cpus N` | CPU 上限，例如 `0.5` 代表半顆 CPU |
| `-p`, `--pids N` | 容器內最多可以有幾個行程 |
| `-N`, `--net MODE` | 網路模式：`none`（預設，只有 lo）、`host`（和 host 共用）、`bridge`（自己的 IP，經過 NAT 連外，需要 root） |
| `--cap-add CAP` | 多保留一個預設會拿掉的 capability，例如 `NET_ADMIN`；`ALL` 代表全部 |
| `--cap-drop CAP` | 再拿掉一個 capability；`ALL` 代表全部拿掉（兩者都可以重複指定或用逗號分隔） |
| `--security-opt OPT` | `seccomp=unconfined`：不載入 seccomp 過濾器；`no-new-privileges`：setuid 程式拿不到額外權限 |

### rootless 模式的資源限制

非 root 使用者不能修改系統的 cgroup，要透過 systemd 取得一個「委派」給
自己的 cgroup：

```sh
systemd-run --user --scope -p Delegate=yes ./build/minibox run -m 64m -p 50 /bin/sh
```

`exec` 進入有資源限制的容器時也一樣：要把行程移進容器的 cgroup，必須
從委派的 cgroup 出發（`systemd-run --user --scope -p Delegate=yes
./build/minibox exec ...`），否則 minibox 會回報錯誤並提示這個指令。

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

每個容器在 `~/.local/share/minibox/containers/<容器 ID>/`（root 模式是
`/var/lib/minibox/containers/<容器 ID>/`）有一個目錄，放狀態紀錄、背景
容器的 log，以及 `--rootfs` 時容器寫入的內容。前景容器結束就刪除；背景
容器結束後保留紀錄和 log，直到執行 `rm`。下載的映像檔放在同一個位置的
`images/` 底下。可以用環境變數 `MINIBOX_STATE_DIR` 換到別的位置。root 和
一般使用者的容器、映像檔分開管理，`sudo minibox ps` 只看得到 root 的容器。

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
                                           限制 capability、載入 seccomp（見「安全性」）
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
                                          再把危險的檔案設成唯讀或蓋掉（見「安全性」）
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
  scope 裡的行程（minibox 自己；`run -d` 時還有等著印出 ID 的前景
  minibox）移到 `supervisor` 這個葉節點，scope 才能開啟 controller。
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

### M6：容器的生命週期

```
<state>/containers/<id>/
├── state      狀態紀錄（id、名稱、狀態、PID、IP、cgroup、指令 ...）
├── log        背景容器的輸出
└── upper/ work/ merged/   overlayfs（見 M4）

minibox run -d                          監控行程（背景）
--------------                          ----------------
socketpair()
fork() ───────────────────────────────► setsid()，stdin 換成 /dev/null
read() 等待 ...                          建立紀錄、clone() 容器（見 M1）
     ◄──────────── 容器 ID ───────────── 確認指令開始執行
印出 ID，結束                              輸出改寫到 log，等容器結束
                                         清理，紀錄改成 exited
```

- **狀態紀錄是純文字檔，寫入是原子的。** 先寫到 `state.tmp` 再
  `rename()`，讀的一方只會看到完整的舊版或新版，所以 `ps` 讀取不需要
  上鎖。只有「檢查名稱沒有重複 + 建立紀錄」這一步用 `flock()` 保護，
  兩個 minibox 同時搶同一個名稱也只有一個會成功。
- **怎麼知道指令真的開始執行了？** 監控行程多開一條 `O_CLOEXEC` 的 pipe
  給容器：`exec` 成功時 kernel 自動關閉它，監控行程讀到 EOF；失敗時容器
  先寫入 1 個 byte。所以 `run -d /no/such/command` 會像前景執行一樣回傳
  127，而不是印出一個馬上就死掉的容器 ID。
- **`exec` 用 `setns()` 加入容器。** 從紀錄裡的 PID 找到
  `/proc/<pid>/ns/` 底下的 namespace，依序加入。user namespace 一定要
  第一個：rootless 時其他 namespace 都屬於它，先加入才有權限；mount
  namespace 放最後，因為加入後根目錄和 `/proc` 都換成容器的。加入
  PID namespace 只影響之後 fork 的子行程，所以最後還要再 fork 一次。
  開始之前也會先加入容器的 cgroup，`exec` 的指令受同樣的資源限制。
- **PID 會被重複使用。** 容器結束後，同一個 PID 可能已經是別的行程。紀錄
  裡每個 PID 都搭配它的啟動時間（`/proc/<pid>/stat` 第 22 個欄位）；
  `stop` 送訊號前先用 `pidfd_open()` 鎖定行程再確認啟動時間，就算行程
  剛好結束、PID 被別人拿走，訊號也不會送錯人。
- **`stop` 和 PID 1。** 先送 SIGTERM，逾時再送 SIGKILL，然後等監控行程
  清理完才返回。kernel 不會把「預設動作」的訊號送給 namespace 的 PID 1，
  所以沒有處理 SIGTERM 的 PID 1（例如 `sleep`）會等到逾時，這和
  `docker stop` 的行為一樣。
- **`kill <minibox 的 PID>` 也能正常收尾。** 監控行程收到 SIGTERM、SIGHUP
  等訊號時會轉送給容器，等容器結束後照常清理，而不是自己先死掉、留下
  殘骸。
- **minibox 被 `kill -9` 時。** 容器會被 `PR_SET_PDEATHSIG` 帶走，但沒有人
  更新紀錄。`ps` 發現監控行程已經不在，就顯示 `dead`；`rm` 會收拾剩下的
  cgroup 目錄和 IP 分配紀錄。

### 安全性：capabilities、seccomp 與 /proc 的保護

namespace 讓容器「看不到」host，但容器裡的 root 原本擁有全部 41 個
capability，root 模式下就是 host 真正的 root。這一步把它的權限收緊，
做法和 Docker 的預設值相同：

```
容器的 PID 1（和 exec 進去的每個行程），在 execvp() 之前：

1. prctl(PR_CAPBSET_DROP)   bounding set 只留 14 個：之後 exec 什麼程式都拿不回來
   清空 ambient set
2. [no-new-privileges]      prctl(PR_SET_NO_NEW_PRIVS)
3. seccomp(過濾器)           沒有 no_new_privs 時需要 CAP_SYS_ADMIN，所以要趁還有
4. capset()                 effective / permitted 也縮小，inheritable 清空
5. execvp()                 過濾器不擋 capset、prctl、execve，3 到 5 步才做得到
```

- **為什麼一定要縮小 bounding set？** 只用 `capset()` 降低 effective set
  沒有用：uid 0 一 `exec`，kernel 就把 permitted set 重新算成 bounding set
  的全部。bounding set 只能減少、不能加回來，是真正的那道牆。
  inheritable set 刻意清空：CVE-2022-24769 就是 Docker 把它設成預設值，讓
  容器裡的一般使用者能透過有 file capability 的程式拿到權限。
- **capabilities 擋不住的，交給 seccomp。** 建立 user namespace
  （`unshare -U`）、`keyctl`、`io_uring` 都不需要任何 capability，卻是很多
  kernel 提權漏洞的入口。seccomp 過濾器是一段 BPF 程式，kernel 處理每個
  系統呼叫之前先執行它，看編號和參數決定放行、回傳 `EPERM` 或殺掉行程。
  規則和 Docker 一樣跟著 capability 走：`--cap-add SYS_ADMIN` 時 `mount`、
  `unshare` 才會放行。
- **黑名單一定要檢查架構。** x86_64 的程式也能用 `int $0x80` 走 i386 的系統
  呼叫入口，同一個編號在兩邊是不同的系統呼叫（`unshare` 在 x86_64 是 272，
  在 i386 是 310）。只比對編號的話換個入口就繞過了，所以架構不對、或編號
  帶有 x32 旗標的，一律殺掉（測試裡真的用 `int $0x80` 試過）。
- **seccomp 只看得到暫存器。** `clone()` 的旗標在暫存器裡，所以可以只擋
  「建立 namespace 的 clone」，一般的 `fork` 和 thread 不受影響。`clone3()`
  的旗標放在記憶體裡的 struct，seccomp 讀不到，所以讓它回傳 `ENOSYS`
  （「kernel 不支援」），glibc 就會自動改用舊的 `clone()`。Docker 也是這樣做。
- **`exec` 要重新套用一次。** `setns()` 加入 user namespace 時會拿到裡面的
  全部 capability，過濾器也只有容器自己的行程有。不重新套用，`exec` 就成了
  繞過所有限制的後門。所以限制的設定存在狀態紀錄裡，`exec` 讀出來照樣套用。
- **`/proc` 裡有些檔案只看 uid，不看 capability。** 例如寫入
  `/proc/sysrq-trigger` 會讓 host 立刻重開機，`/proc/sys` 底下是整台機器的
  kernel 參數。所以 `/proc/sys`、`/proc/sysrq-trigger` 等改成唯讀，
  `/proc/kcore`（host 的記憶體）、`/proc/keys` 等用 `/dev/null` 或空的
  tmpfs 蓋掉，清單和 Docker 相同。
- **裝置檔。** root 模式下容器有 `CAP_MKNOD`，可以自己建一個 `/dev/sda`
  直接讀 host 的硬碟。Docker 用 cgroup 的 device controller 擋；minibox
  把 overlay 和 `/dev` 的 tmpfs 掛成 `nodev`，上面的裝置檔都打不開，從
  host bind 進來的 `/dev/null` 等是各自獨立的掛載，照常可以用。
- **測試直接發系統呼叫。** `tests/secprobe.c` 是一個小程式，直接用
  `syscall()` 和內嵌組語呼叫 `keyctl`、`clone(CLONE_NEWUSER)`、`clone3`、
  i386 的 `getpid` 等等，確認每一條規則都有效，而且 `--security-opt
  seccomp=unconfined` 時同樣的呼叫會成功（證明擋下它的是 seccomp）。
- **還沒做的。** 過濾器是黑名單（45 條規則），Docker 是白名單（只放行三百多個），
  新 kernel 加了危險的系統呼叫要記得補；沒有 AppArmor / SELinux；不指定
  `--rootfs` 或 `--image` 時容器和 host 共用檔案系統，只適合示範 namespace。
  最安全的用法是 rootless 模式：就算容器逃了出來，也只是一般使用者。

### 加分：OCI 映像檔

Docker Hub 上的映像檔是 OCI 格式：一堆用內容的 SHA-256 命名的檔案。
`minibox pull python:3.12-alpine` 做的事：

```
GET /v2/library/python/manifests/3.12-alpine    → 401，WWW-Authenticate 說去哪裡拿 token
GET https://auth.docker.io/token?scope=...       → 匿名的 token
GET /v2/library/python/manifests/3.12-alpine    → index：每個平台一份 manifest
        選出 linux/amd64
GET /v2/library/python/manifests/sha256:...     → manifest：一個設定檔 + 4 個 layer
GET /v2/library/python/blobs/sha256:...（設定檔） → CMD、ENV、WORKDIR，和每層的 diff_id
GET /v2/library/python/blobs/sha256:...（layer）  → tar.gz，一邊解壓一邊解開、算 SHA-256
```

```
<state>/images/
├── repositories            名稱 → manifest 的 digest，例如 docker.io/library/python:3.12-alpine sha256:a61c...
├── blobs/sha256/<hex>      manifest 和設定檔
├── layers/<diff_id>/       解開的 layer，不同映像檔共用
└── tmp/                    下載和解壓中的暫存檔
```

`run --image` 把映像檔的 layer 由下往上當成 overlayfs 的 lowerdir（見 M4），
再套用設定檔裡的 `ENTRYPOINT`、`CMD`、`Env` 和 `WorkingDir`。

- **內容定址，每一層都自己驗證。** manifest、設定檔和壓縮的 layer 下載後
  都要算 SHA-256，和它的 digest 比對；layer 解壓後的串流也一邊解開一邊算，
  和設定檔裡的 `diff_id` 比對。就算 registry 或中間的 CDN 被竄改，也不會
  用到錯的內容。用 digest 指定（`alpine@sha256:...`）時，拿到的內容永遠一樣。
- **layer 是不可信任的 tar。** 惡意的 layer 可能用 `../../etc/cron.d/x`、
  或先放一個 `etc -> /etc` 的 symlink 再寫 `etc/x`，騙解壓程式寫到 layer
  外面（真實的 CVE 很多）。所以不用系統的 `tar`，而是自己實作：從 layer 的
  根目錄開始，用 `openat(O_NOFOLLOW | O_DIRECTORY)` 一層一層打開目錄，
  最後只用「目錄 fd + 檔名」的 `*at()` 系統呼叫建立檔案。路徑上任何一層
  是 symlink 就會失敗，不可能被帶到別的地方。測試裡用 Python 產生了好幾種
  惡意的 tar 確認這一點。
- **whiteout 轉成 overlayfs 的格式。** layer 裡 `.wh.<名稱>` 代表「刪掉下層的
  這個檔案」，轉成 overlayfs 認得的 0/0 字元裝置（Linux 5.8 起一般使用者也能
  建立）；`.wh..wh..opq` 代表「整個目錄換掉」，轉成目錄的 opaque xattr。
  root 用 `trusted.*`、rootless 用 `user.*`，和 M4 掛載 overlay 時的
  `userxattr` 選項一致。
- **layer 共用。** layer 用解壓後的 digest 命名，`python:3.12-alpine` 是用
  alpine 做的，所以之後再下載 `alpine` 時最底層顯示 `already exists`，
  不用重新下載，磁碟上也只有一份。
- **不會留下下載到一半的映像檔。** layer 先解到 `tmp/`，驗證通過才
  `rename()` 進 `layers/`；manifest 和名稱最後才寫入。中途失敗或被中斷，
  `images` 都不會看到壞掉的映像檔。
- **token 不放在命令列。** HTTPS 交給 `curl` 指令，但 token 寫在權限 `0600`
  的檔案裡，用 `curl -H @檔案` 傳過去。命令列會出現在 `/proc/<pid>/cmdline`，
  同一台機器的其他使用者都看得到。轉址到 CDN 時，curl 也不會把 token 帶過去。
- **`rmi` 是標記再清除（mark and sweep）。** 把所有名稱和容器（包括已經結束
  的）用到的 manifest、設定檔和 layer 標成要保留，其他的刪掉。有容器在用的
  映像檔不能刪，因為它的 layer 是容器的 lowerdir。`run` 從找到映像檔到寫好
  容器紀錄之間拿著 `flock(LOCK_SH)`，`rmi` 要拿 `LOCK_EX`，所以不會在這
  中間被刪掉。
- **自己寫的部分。** JSON 解析器（`src/json.c`）、SHA-256（`src/sha256.c`）、
  tar 解壓（`src/tar.c`）和 registry 協定都是自己寫的；只有 TLS 交給 `curl`、
  gzip 解壓交給 `gzip` 指令（和 NAT 交給 `iptables` 一樣）。
- **還沒做的。** 映像檔的 `USER` 不支援，一律以 root 執行（會印出警告）；
  需要登入的私有映像檔；zstd 壓縮的 layer；rootless 模式下所有檔案的擁有者
  都是容器裡的 root；layer 裡的 xattr（例如 file capability）和修改時間
  不會保留。

## 專案結構

```
src/main.c              命令列解析、run 與背景執行（run -d）
src/commands.c          ps、exec、logs、stop、rm（M6）與 pull、images、rmi 子指令
src/container.c         namespace、clone()、父子行程同步、exec（setns）
src/state.c             容器的狀態紀錄、名稱與 ID 查詢（M6）
src/security.c          exec 之前收緊權限的順序（安全性）
src/caps.c              capabilities：bounding set、capset、名稱解析（安全性）
src/seccomp.c           seccomp 的 BPF 過濾器（安全性）
src/rootfs.c            pivot_root、/proc 與它的保護、/dev（M2）
src/cgroup.c            cgroups v2 資源限制（M3）
src/overlay.c           overlayfs 與分層（M4）
src/network.c           網路模式、IP 分配、NAT、DNS（M5）
src/netlink.c           rtnetlink：bridge、veth、IP、路由（M5）
src/image.c             本機的映像檔倉庫：pull、讀取、rmi 與垃圾回收（OCI）
src/registry.c          registry 協定：映像檔名稱、token、manifest 與 blob（OCI）
src/tar.c               安全的 tar 解壓與 whiteout 轉換（OCI）
src/json.c              JSON 解析器（OCI）
src/sha256.c            SHA-256（OCI）
src/util.c              錯誤訊息、檔案、目錄與行程的小工具函式
scripts/get-rootfs.sh   下載並驗證 Alpine minirootfs
tests/test_m1.sh        M1 整合測試
tests/test_m2.sh        M2 整合測試（需要先 make rootfs）
tests/test_m3.sh        M3 整合測試（rootless 模式會用 systemd-run）
tests/test_m4.sh        M4 整合測試（需要先 make rootfs）
tests/test_m5.sh        M5 整合測試（bridge 部分在 test_m5_bridge.sh）
tests/test_m6.sh        M6 整合測試（需要先 make rootfs）
tests/test_security.sh  capabilities、seccomp、/proc 保護的整合測試
tests/secprobe.c        測試用：直接發出系統呼叫，檢查 seccomp 的規則
tests/test_oci.sh       映像檔的整合測試（下載的部分需要網路）
tests/imgprobe.c        測試用：不經過網路測試 tar、JSON、SHA-256
tests/mktar.py          測試用：產生各種（包括惡意的）tar
```
