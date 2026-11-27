#!/usr/bin/env bash
#
# M4 整合測試：用 overlayfs 做 copy-on-write 的根目錄和分層（--layer）。
#
# 用法：tests/test_m4.sh [minibox 執行檔路徑] [rootfs 目錄]
#
# 需要先用 `make rootfs` 下載 Alpine minirootfs。
# root 和一般使用者（rootless 模式）都可以執行。
set -u

BIN=${1:-./build/minibox}
ROOTFS=${2:-rootfs/alpine}
pass=0
fail=0

if [ ! -d "$ROOTFS" ]; then
	echo "略過 M4 測試：找不到 $ROOTFS，請先執行 make rootfs"
	exit 0
fi

if [ "$(id -u)" -eq 0 ]; then mode=root; else mode=rootless; fi
echo "測試 $BIN 的 overlayfs（$mode 模式）"

check() { # check <描述> <預期值> <實際值>
	if [ "$2" = "$3" ]; then
		printf '  PASS  %s\n' "$1"
		pass=$((pass + 1))
	else
		printf '  FAIL  %s\n        預期：%s\n        實際：%s\n' "$1" "$2" "$3"
		fail=$((fail + 1))
	fi
}

# 用獨立的暫存目錄放容器的 upper/work，方便檢查清理結果
tmp=$(mktemp -d)
cleanup() {
	chmod -R u+rwx "$tmp" 2>/dev/null
	rm -rf "$tmp"
}
trap cleanup EXIT
export MINIBOX_STATE_DIR="$tmp/state"

run_in() { "$BIN" run --rootfs "$ROOTFS" "$@"; }
leftovers() { ls -A "$MINIBOX_STATE_DIR/containers" 2>/dev/null | wc -l; }

release_before=$(cat "$ROOTFS/etc/alpine-release")

echo "Copy-on-write"
check "容器內看得到自己的修改" "9.9.9" \
	"$(run_in sh -c 'echo 9.9.9 > /etc/alpine-release; cat /etc/alpine-release')"
check "修改既有檔案不會改到 rootfs" "$release_before" \
	"$(cat "$ROOTFS/etc/alpine-release")"

marker="written-by-container-$$"
run_in touch "/root/$marker"
check "新增的檔案不會寫進 rootfs" "no" \
	"$([ -e "$ROOTFS/root/$marker" ] && echo yes || echo no)"

check "容器內刪除檔案後就看不到了（whiteout）" "no" \
	"$(run_in sh -c 'rm /etc/alpine-release; test -e /etc/alpine-release && echo yes || echo no')"
check "刪除檔案不會刪到 rootfs 裡的檔案" "yes" \
	"$([ -e "$ROOTFS/etc/alpine-release" ] && echo yes || echo no)"
check "刪掉整個目錄也不影響 rootfs" "yes" \
	"$(run_in rm -rf /usr/share/apk; [ -d "$ROOTFS/usr/share/apk" ] && echo yes || echo no)"

check "每次執行都從乾淨的 rootfs 開始" "no" \
	"$(run_in touch /root/flag; run_in sh -c 'test -e /root/flag && echo yes || echo no')"

# 兩個容器同時寫同一個路徑，各自只看得到自己寫的內容
run_in sh -c 'echo A > /tmp/who; sleep 1; cat /tmp/who' > "$tmp/a" &
run_in sh -c 'echo B > /tmp/who; sleep 1; cat /tmp/who' > "$tmp/b" &
wait
check "兩個容器同時執行時互不影響" "A B" "$(cat "$tmp/a") $(cat "$tmp/b")"

echo "分層（--layer）"
layer1="$tmp/layer1"
layer2="$tmp/layer2"
mkdir -p "$layer1/etc" "$layer2"
echo "from layer1" > "$layer1/hello"
echo "layer-release" > "$layer1/etc/alpine-release"
echo "from layer2" > "$layer2/hello"

check "看得到 layer 裡新增的檔案" "from layer1" \
	"$(run_in --layer "$layer1" cat /hello)"
check "layer 的檔案會蓋過 rootfs 的同名檔案" "layer-release" \
	"$(run_in --layer "$layer1" cat /etc/alpine-release)"
check "後面的 --layer 疊在比較上面" "from layer2" \
	"$(run_in --layer "$layer1" --layer "$layer2" cat /hello)"
check "沒被蓋過的檔案仍然來自下層" "layer-release" \
	"$(run_in --layer "$layer1" --layer "$layer2" cat /etc/alpine-release)"
run_in --layer "$layer1" sh -c 'echo changed > /hello'
check "容器寫入不會改到 layer" "from layer1" "$(cat "$layer1/hello")"

echo "清理"
check "正常結束後不會留下暫存目錄" "0" "$(leftovers)"
run_in sh -c 'touch /x; exit 3'
check "指令失敗結束後也會清理" "0" "$(leftovers)"
run_in /no/such/command 2>/dev/null
check "指令無法執行時也會清理" "0" "$(leftovers)"

echo "錯誤處理"
check "--layer 沒有搭配 --rootfs 時回傳 2" "2" \
	"$("$BIN" run --layer "$layer1" true 2>/dev/null; echo $?)"
check "--layer 不存在時回傳 125" "125" \
	"$(run_in --layer /no/such/layer true 2>/dev/null; echo $?)"
check "暫存目錄無法建立時回傳 125" "125" \
	"$(MINIBOX_STATE_DIR=/proc/minibox run_in true 2>/dev/null; echo $?)"

echo
echo "$pass 個通過，$fail 個失敗"
[ "$fail" -eq 0 ]
