#!/usr/bin/env bash
#
# M5 整合測試：網路模式（--net none / host / bridge）。
#
# 用法：tests/test_m5.sh [minibox 執行檔路徑] [rootfs 目錄]
#
# none / host 模式用目前的身分測試。bridge 模式需要 root：
#   - 以 root 執行時，直接在 host 上測（會建立 minibox0 bridge 和 NAT 規則）
#   - 一般使用者會在 `unshare --user --map-root-user --net` 建立的沙盒裡測，
#     沙盒有自己的網路，不會動到 host（但也沒有對外網路）
set -u

BIN=$(realpath "${1:-./build/minibox}")
ROOTFS=$(realpath "${2:-rootfs/alpine}" 2>/dev/null || echo "${2:-rootfs/alpine}")
HERE=$(dirname "$(realpath "$0")")
pass=0
fail=0

if [ ! -d "$ROOTFS" ]; then
	echo "略過 M5 測試：找不到 $ROOTFS，請先執行 make rootfs"
	exit 0
fi

if [ "$(id -u)" -eq 0 ]; then mode=root; else mode=rootless; fi
echo "測試 $BIN 的網路（$mode 模式）"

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

echo "--net none（預設）"
check "只有 lo 一個網路介面" "1" "$(run_in ip -o link | wc -l)"
check "lo 是啟用的" "1" "$(run_in ip -o link show lo | grep -c ',UP')"
check "可以 ping 127.0.0.1" "ok" \
	"$(run_in sh -c 'ping -c1 -W1 127.0.0.1 >/dev/null && echo ok')"
check "沒有任何路由（連不到外面）" "0" "$(run_in ip route | wc -l)"
check "沒有 --rootfs 時也有獨立的網路" "1" \
	"$("$BIN" run cat /proc/net/dev | tail -n +3 | wc -l)"
check "/etc/hosts 有容器的 hostname" "1" \
	"$(run_in --hostname box1 awk '$2 == "box1"' /etc/hosts | wc -l)"

echo "--net host"
check "網路介面和 host 一樣" "$(ip -o link | wc -l)" \
	"$(run_in --net host ip -o link | wc -l)"
check "DNS 設定和 host 一樣" "$(grep '^nameserver' /etc/resolv.conf)" \
	"$(run_in --net host grep '^nameserver' /etc/resolv.conf)"

echo "錯誤處理"
check "--net 不認得的模式回傳 2" "2" \
	"$("$BIN" run --net foo true 2>/dev/null; echo $?)"
if [ "$mode" = rootless ]; then
	check "rootless 模式不能用 --net bridge（回傳 125）" "125" \
		"$("$BIN" run --net bridge true 2>/dev/null; echo $?)"
fi

echo
echo "$pass 個通過，$fail 個失敗"
result=$fail

echo
if [ "$mode" = root ]; then
	bash "$HERE/test_m5_bridge.sh" "$BIN" "$ROOTFS" host
	[ $? -eq 0 ] || result=1
elif unshare --user --map-root-user --net true 2>/dev/null; then
	unshare --user --map-root-user --net \
		bash "$HERE/test_m5_bridge.sh" "$BIN" "$ROOTFS" sandbox
	[ $? -eq 0 ] || result=1
else
	echo "略過 bridge 測試：不是 root，也無法用 unshare 建立沙盒"
fi

[ "$result" -eq 0 ]
