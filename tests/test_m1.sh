#!/usr/bin/env bash
#
# M1 整合測試：UTS、PID、mount namespace。
#
# 用法：tests/test_m1.sh [minibox 執行檔路徑]
#
# root 和一般使用者（rootless 模式）都可以執行。
set -u

BIN=${1:-./build/minibox}
pass=0
fail=0

if [ "$(id -u)" -eq 0 ]; then mode=root; else mode=rootless; fi
echo "測試 $BIN（$mode 模式）"

check() { # check <描述> <預期值> <實際值>
	if [ "$2" = "$3" ]; then
		printf '  PASS  %s\n' "$1"
		pass=$((pass + 1))
	else
		printf '  FAIL  %s\n        預期：%s\n        實際：%s\n' "$1" "$2" "$3"
		fail=$((fail + 1))
	fi
}

# 印出 minibox 行程 $1 所啟動的容器，在 host 上看到的 PID。
container_pid_of() {
	local child="" i
	for i in $(seq 50); do
		child=$(pgrep -P "$1" || true)
		[ -n "$child" ] && break
		sleep 0.1
	done
	echo "$child"
}

# 行程存在、而且不是 zombie，才算還活著。
is_alive() {
	local state
	state=$(ps -o stat= -p "$1" 2>/dev/null || true)
	[ -n "$state" ] && [ "${state#Z}" = "$state" ]
}

# 用獨立的暫存目錄放容器的狀態紀錄：最後一個測試會故意 kill -9 minibox，
# 留下 dead 的紀錄，不要弄髒真正的狀態目錄
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export MINIBOX_STATE_DIR="$tmp/state"

host_hostname=$(hostname)
host_init=$(cat /proc/1/comm)
marker="minibox-test-$$"

echo "UTS namespace"
check "容器內可以設定自訂 hostname" "box1" \
	"$("$BIN" run --hostname box1 hostname)"
check "預設 hostname 是 minibox" "minibox" "$("$BIN" run hostname)"
check "host 的 hostname 沒有被改到" "$host_hostname" "$(hostname)"

echo "PID namespace"
check "指令在容器內是 PID 1" "1" "$("$BIN" run sh -c 'echo $$')"
check "ps 只看得到容器內的行程" "1" \
	"$("$BIN" run ps -e -o pid= | tr -d ' ')"
# PID 1 沒有註冊處理函式的訊號都會被忽略，連從同一個 namespace 裡
# 送來的 SIGKILL 也一樣。這就是容器常常需要一個 init 行程的原因。
check "PID 1 從容器內被 'kill -9' 也不會死" "survived" \
	"$("$BIN" run sh -c 'kill -9 $$; echo survived')"

echo "Mount namespace"
# 容器預設不能 mount（capabilities 和 seccomp 都會擋），這裡要明確允許
check "容器內掛載的 tmpfs，容器內看得到" "$marker" \
	"$("$BIN" run --cap-add SYS_ADMIN sh -c "mount -t tmpfs none /mnt && touch /mnt/$marker && ls /mnt")"
check "容器內掛載的 tmpfs，host 看不到" "no" \
	"$([ -e "/mnt/$marker" ] && echo yes || echo no)"
check "host 的 /proc 沒有被動到" "$host_init" "$(cat /proc/1/comm)"

echo "結束碼與生命週期"
check "指令的結束碼會原樣傳回" "42" \
	"$("$BIN" run sh -c 'exit 42'; echo $?)"
check "找不到指令時回傳 127" "127" \
	"$("$BIN" run /no/such/command 2>/dev/null; echo $?)"
check "沒給指令時回傳用法錯誤 2" "2" \
	"$("$BIN" run 2>/dev/null; echo $?)"

"$BIN" run sleep 30 &
mb=$!
child=$(container_pid_of "$mb")
kill -KILL "$child"
wait "$mb"
check "容器被 SIGKILL 終止時回傳 137" "137" "$?"

"$BIN" run sleep 30 &
mb=$!
child=$(container_pid_of "$mb")
kill -KILL "$mb"
wait "$mb" 2>/dev/null
sleep 0.3
check "minibox 被殺掉時，容器也會跟著結束" "dead" \
	"$(is_alive "$child" && echo alive || echo dead)"

echo
echo "$pass 個通過，$fail 個失敗"
[ "$fail" -eq 0 ]
