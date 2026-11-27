#!/usr/bin/env bash
#
# 加分項目的整合測試：capabilities、seccomp、/proc 的保護。
#
# 用法：tests/test_security.sh [minibox 執行檔] [rootfs 目錄] [secprobe 執行檔]
#
# root 和一般使用者（rootless 模式）都可以執行。
set -u

BIN=$(realpath "${1:-./build/minibox}")
ROOTFS=$(realpath "${2:-rootfs/alpine}" 2>/dev/null || echo "${2:-rootfs/alpine}")
PROBE=$(realpath "${3:-./build/secprobe}" 2>/dev/null || echo "${3:-./build/secprobe}")
pass=0
fail=0
skip=0

if [ ! -d "$ROOTFS" ]; then
	echo "略過安全性測試：找不到 $ROOTFS，請先執行 make rootfs"
	exit 0
fi
if [ ! -x "$PROBE" ]; then
	echo "找不到 $PROBE，請先執行 make build/secprobe"
	exit 1
fi

if [ "$(id -u)" -eq 0 ]; then mode=root; else mode=rootless; fi
echo "測試 $BIN 的 capabilities 與 seccomp（$mode 模式）"

check() { # check <描述> <預期值> <實際值>
	if [ "$2" = "$3" ]; then
		printf '  PASS  %s\n' "$1"
		pass=$((pass + 1))
	else
		printf '  FAIL  %s\n        預期：%s\n        實際：%s\n' "$1" "$2" "$3"
		fail=$((fail + 1))
	fi
}

skip_test() { # skip_test <描述> <原因>
	printf '  略過  %s（%s）\n' "$1" "$2"
	skip=$((skip + 1))
}

tmp=$(mktemp -d)
cleanup() {
	"$BIN" rm -f $("$BIN" ps -aq 2>/dev/null) >/dev/null 2>&1
	chmod -R u+rwx "$tmp" 2>/dev/null
	rm -rf "$tmp"
}
trap cleanup EXIT
export MINIBOX_STATE_DIR="$tmp/state"

mb() { "$BIN" "$@"; }
# 在 Alpine 容器裡執行：mbr [run 的選項...] <指令...>
mbr() { "$BIN" run --rootfs "$ROOTFS" "$@"; }
# /proc/self/status 的某個欄位：field <欄位> [run 的選項...]
field() {
	local name=$1
	shift
	mbr "$@" grep "^$name:" /proc/self/status | awk '{ print $2 }'
}
# 不用 rootfs 執行 secprobe（它是 host 上編譯的程式）：probe [run 的選項...] -- <測試...>
probe() {
	local opts=()
	while [ "$1" != "--" ]; do opts+=("$1"); shift; done
	shift
	"$BIN" run "${opts[@]}" "$PROBE" "$@"
}
# 成功印 ok，失敗印 fail
try() { "$@" >/dev/null 2>&1 && echo ok || echo fail; }

DEFAULT_CAPS=00000000a80425fb
READ_000='echo secret > /tmp/f; chmod 000 /tmp/f; cat /tmp/f'

echo "capabilities"
check "預設只保留 docker 的 14 個 capability" "$DEFAULT_CAPS" "$(field CapEff)"
check "bounding set 也一起縮小（exec 別的程式也拿不回來）" "$DEFAULT_CAPS" \
	"$(field CapBnd)"
check "inheritable set 是空的（CVE-2022-24769）" "0000000000000000" \
	"$(field CapInh)"
check "沒有 CAP_SYS_ADMIN 不能改 hostname（關掉 seccomp 也一樣）" "fail" \
	"$(try mbr --security-opt seccomp=unconfined hostname foo)"
check "預設有 CAP_DAC_OVERRIDE：root 讀得到權限 000 的檔案" "secret" \
	"$(mbr sh -c "$READ_000" 2>/dev/null)"
check "--cap-drop DAC_OVERRIDE 之後就讀不到" "fail" \
	"$(try mbr --cap-drop DAC_OVERRIDE sh -c "$READ_000")"
check "--cap-add SYS_ADMIN 之後可以改 hostname" "foo" \
	"$(mbr --cap-add SYS_ADMIN sh -c 'hostname foo && hostname')"
check "--cap-drop ALL 拿掉全部" "0000000000000000" \
	"$(field CapEff --cap-drop ALL)"
check "--cap-drop ALL --cap-add NET_BIND_SERVICE 只留一個" "0000000000000400" \
	"$(field CapEff --cap-drop ALL --cap-add NET_BIND_SERVICE)"
check "--cap-add ALL 拿到 kernel 支援的全部" \
	"$(awk '/^CapBnd:/ { print $2 }' /proc/self/status)" \
	"$(field CapEff --cap-add ALL)"
check "名稱不分大小寫、可省略 CAP_、可用逗號分隔" "0000000000003000" \
	"$(field CapEff --cap-drop all --cap-add cap_net_admin,Net_Raw)"
check "不認得的 capability 回傳 2" "2" \
	"$(mbr --cap-add FOO true 2>/dev/null; echo $?)"

echo "seccomp"
check "容器的行程有 seccomp 過濾器" "2" "$(field Seccomp)"
check "不能建立 user namespace（unshare -U）" "fail" "$(try mbr unshare -U true)"
check "...擋下它的是 seccomp：關掉之後就可以" "ok" \
	"$(try mbr --security-opt seccomp=unconfined unshare -U true)"
check "...有 CAP_SYS_ADMIN 時放行（和 docker 一樣）" "ok" \
	"$(try mbr --cap-add SYS_ADMIN unshare -U true)"
check "不能 mount" "fail" "$(try mbr mount -t tmpfs none /mnt)"
check "keyctl 被擋下（keyring 沒有 namespace 隔離）" "keyctl EPERM" \
	"$(probe -- keyctl)"
check "clone() 帶 CLONE_NEWUSER 被擋下" "clone-user EPERM" \
	"$(probe -- clone-user)"
check "一般的 fork 不受影響" "fork OK" "$(probe -- fork)"
check "clone3() 回傳 ENOSYS，讓 libc 改用看得到參數的 clone()" \
	"clone3 ENOSYS" "$(probe -- clone3)"
check "io_uring 被擋下" "io_uring EPERM" "$(probe -- io_uring)"
check "關掉 seccomp 時 clone(CLONE_NEWUSER) 可以執行" "clone-user OK" \
	"$(probe --security-opt seccomp=unconfined -- clone-user)"
if [ "$(uname -m)" = x86_64 ]; then
	check "用 int \$0x80 走 i386 的入口會被殺掉（SIGSYS，128+31）" "159" \
		"$(probe -- i386 >/dev/null 2>&1; echo $?)"
	check "...關掉 seccomp 時 i386 的入口可以用" "i386 OK" \
		"$(probe --security-opt seccomp=unconfined -- i386)"
	check "x32 ABI 的系統呼叫會被殺掉" "159" \
		"$(probe -- x32 >/dev/null 2>&1; echo $?)"
else
	skip_test "i386 / x32 的系統呼叫入口會被殺掉" "只有 x86_64 有"
fi
check "預設沒有 no_new_privs" "0" "$(field NoNewPrivs)"
check "--security-opt no-new-privileges" "1" \
	"$(field NoNewPrivs --security-opt no-new-privileges)"
check "不認得的 --security-opt 回傳 2" "2" \
	"$(mbr --security-opt foo true 2>/dev/null; echo $?)"

echo "/proc 與裝置檔的保護"
# 容器裡掛載點 $1 的掛載選項有沒有 $2（印出 yes / no）
has_opt() {
	mbr awk -v p="$1" -v o="$2" '$2 == p {
		n = split($4, opts, ",")
		for (i = 1; i <= n; i++) if (opts[i] == o) found = 1
	} END { print found ? "yes" : "no" }' /proc/mounts
}
check "/proc/sys 是唯讀的（kernel 參數）" "yes" "$(has_opt /proc/sys ro)"
check "/proc/sysrq-trigger 是唯讀的（不能讓 host 重開機）" "yes" \
	"$(has_opt /proc/sysrq-trigger ro)"
check "/proc/kcore 被 /dev/null 蓋掉（看不到 host 的記憶體）" "1:3" \
	"$(mbr stat -c %t:%T /proc/kcore)"
check "/proc/timer_list 被蓋掉" "0" "$(mbr cat /proc/timer_list | wc -c)"
check "根目錄（overlay）掛載成 nodev" "yes" "$(has_opt / nodev)"
check "/dev（tmpfs）掛載成 nodev" "yes" "$(has_opt /dev nodev)"
check "bind 進來的 /dev/zero 照常可以用" "1" \
	"$(mbr sh -c 'head -c1 /dev/zero | wc -c')"
# 只有真的 root 能建裝置檔（unshare 沙盒裡的假 root 不行），先在 host 上試試看
if [ "$mode" = root ] && mknod "$tmp/probe-dev" c 1 5 2>/dev/null; then
	# 容器有 CAP_MKNOD，可以建裝置檔，但打不開
	rm -f "$tmp/probe-dev"
	check "容器自己建的裝置檔打不開" "fail" \
		"$(try mbr sh -c 'mknod /tmp/zero c 1 5 && head -c1 /tmp/zero')"
	check "/dev 底下自己建的也打不開" "fail" \
		"$(try mbr sh -c 'mknod /dev/zero2 c 1 5 && head -c1 /dev/zero2')"
else
	skip_test "容器自己建的裝置檔打不開" "要在 host 上以 root 執行才能建裝置檔"
fi

echo "exec"
mbr -d --name sec sleep 300 >/dev/null
check "exec 的行程也只有 14 個 capability" "$DEFAULT_CAPS" \
	"$(mb exec sec grep ^CapEff: /proc/self/status | awk '{ print $2 }')"
check "exec 的行程也有 seccomp 過濾器" "2" \
	"$(mb exec sec grep ^Seccomp: /proc/self/status | awk '{ print $2 }')"
check "exec 也不能建立 user namespace" "fail" "$(try mb exec sec unshare -U true)"
mb rm -f sec >/dev/null
mbr -d --name bare --cap-drop ALL --security-opt seccomp=unconfined \
	sleep 300 >/dev/null
check "exec 套用容器自己的設定（--cap-drop ALL）" "0000000000000000" \
	"$(mb exec bare grep ^CapEff: /proc/self/status | awk '{ print $2 }')"
check "exec 套用容器自己的設定（seccomp=unconfined）" "0" \
	"$(mb exec bare grep ^Seccomp: /proc/self/status | awk '{ print $2 }')"
mb rm -f bare >/dev/null

echo
echo "$pass 個通過，$fail 個失敗，$skip 個略過"
[ "$fail" -eq 0 ]
