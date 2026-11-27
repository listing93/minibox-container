#!/usr/bin/env bash
#
# M2 整合測試：獨立的根檔案系統（--rootfs、pivot_root、/dev、環境變數）。
#
# 用法：tests/test_m2.sh [minibox 執行檔路徑] [rootfs 目錄]
#
# 需要先用 `make rootfs` 下載 Alpine minirootfs。
# root 和一般使用者（rootless 模式）都可以執行。
set -u

BIN=${1:-./build/minibox}
ROOTFS=${2:-rootfs/alpine}
pass=0
fail=0

if [ ! -d "$ROOTFS" ]; then
	echo "略過 M2 測試：找不到 $ROOTFS，請先執行 make rootfs"
	exit 0
fi

if [ "$(id -u)" -eq 0 ]; then mode=root; else mode=rootless; fi
echo "測試 $BIN --rootfs $ROOTFS（$mode 模式）"

check() { # check <描述> <預期值> <實際值>
	if [ "$2" = "$3" ]; then
		printf '  PASS  %s\n' "$1"
		pass=$((pass + 1))
	else
		printf '  FAIL  %s\n        預期：%s\n        實際：%s\n' "$1" "$2" "$3"
		fail=$((fail + 1))
	fi
}

run_in() { "$BIN" run --rootfs "$ROOTFS" "$@"; }

rootfs_abs=$(realpath "$ROOTFS")
rootfs_listing=$(ls "$ROOTFS" | tr '\n' ' ')
host_init=$(cat /proc/1/comm)

echo "根檔案系統"
check "容器裡的系統是 Alpine" "alpine" \
	"$(run_in sh -c '. /etc/os-release; echo $ID')"
check "根目錄的內容就是 rootfs 的內容" "$rootfs_listing" \
	"$(run_in ls / | tr '\n' ' ')"
check "用 /../.. 也逃不出根目錄" "$rootfs_listing" \
	"$(run_in sh -c 'cd /../../.. && ls' | tr '\n' ' ')"

host_marker=$(mktemp /tmp/minibox-host-XXXXXX)
check "看不到 host 上的檔案" "no" \
	"$(run_in sh -c "test -e $host_marker && echo yes || echo no")"
rm -f "$host_marker"

check "host 的 bash 在容器裡不存在（用的是 Alpine 的程式）" "127" \
	"$(run_in bash -c true 2>/dev/null; echo $?)"
# 除了 /、/proc、/dev 之外不該有其他掛載點，代表舊根（host）已經卸載。
# 讀不到 mountinfo 時要算失敗，不能因為「數到 0 個」就誤判成通過。
mounts=$(run_in sh -c "awk '{print \$5}' /proc/self/mountinfo")
if [ -n "$mounts" ]; then
	leaked=$(printf '%s\n' "$mounts" | grep -cvE '^/$|^/(proc|dev)(/|$)')
else
	leaked="（讀不到容器的 mountinfo）"
fi
check "host 的掛載點都已經卸載" "0" "$leaked"

echo "/dev"
check "/dev 只有基本裝置，沒有 host 的磁碟等裝置" \
	"fd full null random stderr stdin stdout tty urandom zero " \
	"$(run_in ls /dev | tr '\n' ' ')"
check "/dev/null 可以寫入" "ok" \
	"$(run_in sh -c 'echo hi > /dev/null && echo ok')"
check "/dev/urandom 可以讀取" "16" \
	"$(run_in sh -c 'head -c 16 /dev/urandom | wc -c' | tr -d ' ')"

echo "環境變數"
check "PATH 是乾淨的預設值" \
	"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin" \
	"$(run_in sh -c 'echo $PATH')"
check "HOME 是 /root" "/root" "$(run_in sh -c 'echo $HOME')"
check "HOSTNAME 和 hostname 一致" "box2 box2" \
	"$("$BIN" run --rootfs "$ROOTFS" --hostname box2 sh -c 'echo $HOSTNAME $(hostname)')"
check "host 的其他環境變數不會帶進容器" "none" \
	"$(MINIBOX_SECRET=leak run_in sh -c 'echo ${MINIBOX_SECRET:-none}')"

echo "錯誤處理"
check "rootfs 不存在時回傳 125" "125" \
	"$("$BIN" run --rootfs /no/such/dir true 2>/dev/null; echo $?)"
check "rootfs 不是目錄時回傳 125" "125" \
	"$("$BIN" run --rootfs /etc/hostname true 2>/dev/null; echo $?)"

echo "寫入行為與 host"
written="written-by-container-$$"
run_in touch "/tmp/$written"
# 目前容器直接寫進 rootfs 目錄；M4 會用 overlayfs 讓 rootfs 保持乾淨
check "容器內的寫入會直接改到 rootfs（M4 會改善）" "yes" \
	"$([ -e "$ROOTFS/tmp/$written" ] && echo yes || echo no)"
rm -f "$ROOTFS/tmp/$written"

check "容器裡的掛載不會出現在 host 上" "0" \
	"$(grep -c "$rootfs_abs" /proc/self/mountinfo)"
check "host 的 /proc 沒有被動到" "$host_init" "$(cat /proc/1/comm)"

echo
echo "$pass 個通過，$fail 個失敗"
[ "$fail" -eq 0 ]
