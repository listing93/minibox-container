#!/usr/bin/env bash
#
# M6 整合測試：容器的生命週期（run -d、ps、exec、logs、stop、rm）。
#
# 用法：tests/test_m6.sh [minibox 執行檔路徑] [rootfs 目錄]
#
# root 和一般使用者（rootless 模式）都可以執行。
set -u

BIN=$(realpath "${1:-./build/minibox}")
ROOTFS=$(realpath "${2:-rootfs/alpine}" 2>/dev/null || echo "${2:-rootfs/alpine}")
pass=0
fail=0
skip=0

if [ ! -d "$ROOTFS" ]; then
	echo "略過 M6 測試：找不到 $ROOTFS，請先執行 make rootfs"
	exit 0
fi

if [ "$(id -u)" -eq 0 ]; then mode=root; else mode=rootless; fi
echo "測試 $BIN 的容器生命週期（$mode 模式）"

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

# 用獨立的暫存目錄放容器的紀錄，結束時停掉所有還在跑的容器
tmp=$(mktemp -d)
cleanup() {
	"$BIN" rm -f $("$BIN" ps -aq 2>/dev/null) >/dev/null 2>&1
	chmod -R u+rwx "$tmp" 2>/dev/null
	rm -rf "$tmp"
}
trap cleanup EXIT
export MINIBOX_STATE_DIR="$tmp/state"

mb() { "$BIN" "$@"; }
run_d() { "$BIN" run -d --rootfs "$ROOTFS" "$@"; }
leftovers() { ls -A "$MINIBOX_STATE_DIR/containers" 2>/dev/null | wc -l; }

# ps -a 裡名稱為 $1 的容器的某個欄位（status 會包含結束碼，例如 "exited (0)"）
status_of() {
	mb ps -a | awk -v n="$1" '$2 == n { s = $3; if (s == "exited") s = s " " $4; print s }'
}
pid_of() { mb ps | awk -v n="$1" '$2 == n { print $4 }'; }

# 等到條件成立（最多 5 秒）
wait_until() {
	local i
	for i in $(seq 50); do
		"$@" && return 0
		sleep 0.1
	done
	return 1
}
is_gone() { [ -z "$(status_of "$1")" ]; }
is_running() { [ "$(status_of "$1")" = running ]; }
is_dead() { [ "$(status_of "$1")" = dead ]; }

echo "run -d 與 ps"
id=$(run_d --name web --hostname webhost \
	sh -c 'echo hello from web; touch /tmp/ready; exec sleep 300')
check "run -d 印出 12 碼的容器 ID" "yes" \
	"$(echo "$id" | grep -qE '^[0-9a-f]{12}$' && echo yes || echo no)"
check "ps 顯示容器正在執行" "running" "$(status_of web)"
check "ps -q 只印出 ID" "$id" "$(mb ps -q)"
check "ps 的 PID 是容器在 host 上的行程" "sleep 300" \
	"$(tr '\0' ' ' < "/proc/$(pid_of web)/cmdline" | sed 's/ $//')"

echo "exec"
check "exec 使用容器的 hostname（UTS namespace）" "webhost" \
	"$(mb exec web hostname)"
check "exec 看得到容器裡建立的檔案（mount namespace）" "ok" \
	"$(mb exec web sh -c 'test -e /tmp/ready && echo ok')"
check "exec 看得到容器的 PID 1（PID namespace）" "sleep 300" \
	"$(mb exec web cat /proc/1/cmdline | tr '\0' ' ' | sed 's/ $//')"
p=$(mb exec web sh -c 'echo $$')
check "exec 的行程是容器裡的一般行程，不是 PID 1" "yes" \
	"$([ "$p" -gt 1 ] && [ "$p" -lt 100 ] && echo yes || echo no)"
check "exec 只看得到容器的網路介面（network namespace）" "1" \
	"$(mb exec web ip -o link | wc -l)"
check "exec 的身分是容器裡的 root" "0" "$(mb exec web id -u)"
check "exec 使用容器的 PATH，不是 host 的" "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin" \
	"$(mb exec web sh -c 'echo $PATH')"
check "exec 會傳回指令的結束碼" "7" "$(mb exec web sh -c 'exit 7'; echo $?)"
check "exec 找不到指令時回傳 127" "127" \
	"$(mb exec web /no/such/command 2>/dev/null; echo $?)"
check "exec 不存在的容器回傳 125" "125" \
	"$(mb exec nosuch true 2>/dev/null; echo $?)"
check "可以用 ID 的前幾碼指定容器" "webhost" "$(mb exec "${id:0:4}" hostname)"
check "exec 結束後容器還在執行" "running" "$(status_of web)"

echo "logs"
check "logs 顯示背景容器的輸出" "hello from web" "$(mb logs web)"
run_d --name talker sh -c 'echo one; sleep 1; echo two' >/dev/null
check "logs -f 會持續輸出，直到容器結束" "one two" \
	"$(timeout 10 "$BIN" logs -f talker | tr '\n' ' ' | sed 's/ $//')"
check "結束的背景容器保留結束碼" "exited (0)" "$(status_of talker)"
check "ps 預設不顯示已結束的容器" "0" \
	"$(mb ps | awk '$2 == "talker"' | wc -l)"

echo "stop"
run_d --name trapper sh -c 'trap "exit 3" TERM; while :; do sleep 0.1; done' >/dev/null
sleep 0.3 # 等 sh 設定好 trap
start=$(date +%s)
mb stop trapper >/dev/null
elapsed=$(( $(date +%s) - start ))
check "stop 先送 SIGTERM，容器可以自己收尾" "exited (3)" "$(status_of trapper)"
check "容器自己結束時不用等到逾時" "yes" \
	"$([ "$elapsed" -lt 5 ] && echo yes || echo no)"
check "stop 會印出容器名稱" "web" "$(mb stop -t 1 web)"
check "PID 1 不處理 SIGTERM 時，逾時後改送 SIGKILL" "exited (137)" \
	"$(status_of web)"
check "stop 已經停止的容器也算成功" "0" "$(mb stop web >/dev/null; echo $?)"

echo "rm"
run_d --name busy sleep 300 >/dev/null
check "rm 執行中的容器會失敗（回傳 1）" "1" \
	"$(mb rm busy >/dev/null 2>&1; echo $?)"
check "失敗的 rm 不影響容器" "running" "$(status_of busy)"
mb rm -f busy >/dev/null
check "rm -f 先停掉容器再刪除" "" "$(status_of busy)"
mb rm web talker trapper >/dev/null
check "rm 會刪除容器的所有資料" "0" "$(leftovers)"

echo "名稱"
run_d --name dup sleep 300 >/dev/null
check "名稱重複時回傳 125" "125" \
	"$(run_d --name dup true 2>/dev/null; echo $?)"
mb rm -f dup >/dev/null
check "rm 之後名稱可以再使用" "ok" \
	"$(run_d --name dup true >/dev/null && echo ok)"
mb stop dup >/dev/null; mb rm dup >/dev/null
check "不合法的名稱回傳 2" "2" \
	"$(run_d --name 'bad/name' true 2>/dev/null; echo $?)"

echo "自動清理"
run_d --rm --name temp sleep 0.5 >/dev/null
wait_until is_gone temp
check "run -d --rm 的容器結束後自動刪除" "" "$(status_of temp)"
check "run -d 的指令不存在時回傳 127" "127" \
	"$(run_d /no/such/command 2>/dev/null; echo $?)"
check "指令沒有開始執行就不留紀錄" "0" "$(leftovers)"

echo "前景容器"
"$BIN" run --rootfs "$ROOTFS" --name fg sleep 30 &
fg=$!
wait_until is_running fg
check "前景執行的容器也會出現在 ps" "running" "$(status_of fg)"
mb stop -t 1 fg >/dev/null
wait "$fg"
check "stop 可以停止前景容器（minibox 傳回 137）" "137" "$?"
check "前景容器結束後自動刪除紀錄" "0" "$(leftovers)"

"$BIN" run --rootfs "$ROOTFS" --name fg2 \
	sh -c 'trap "exit 5" TERM; while :; do sleep 0.1; done' &
fg=$!
wait_until is_running fg2
sleep 0.3
kill -TERM "$fg"
wait "$fg"
check "minibox 收到的 SIGTERM 會轉送給容器" "5" "$?"
check "...而且 minibox 照常清理" "0" "$(leftovers)"

echo "minibox 被 kill -9"
run_d --name victim sleep 300 >/dev/null
victim=$(pid_of victim)
monitor=$(ps -o ppid= -p "$victim" | tr -d ' ')
kill -KILL "$monitor"
wait_until is_dead victim
check "ps 顯示 dead" "dead" "$(status_of victim)"
# SIGKILL 送出後，容器還要一點時間才會結束、被回收（kill -0 對 zombie 也會成功）
victim_gone() { ! kill -0 "$victim" 2>/dev/null; }
check "容器也跟著結束（PDEATHSIG）" "yes" \
	"$(wait_until victim_gone && echo yes || echo no)"
mb rm victim >/dev/null
check "rm 可以清理 dead 的容器" "0" "$(leftovers)"

echo "exec 與 cgroup"
# rootless 時，有資源限制的容器和 exec 都要在 systemd 委派的 cgroup 裡執行
has_cgroup=yes
if [ "$mode" = root ]; then
	SYS=()
elif systemd-run --user --scope -p Delegate=yes --quiet true 2>/dev/null; then
	SYS=(systemd-run --user --scope -p Delegate=yes --quiet)
else
	has_cgroup=no
fi
if [ "$has_cgroup" = yes ]; then
	"${SYS[@]}" "$BIN" run -d --rootfs "$ROOTFS" --name limited --pids 50 \
		sleep 300 >/dev/null
	check "exec 的行程和容器在同一個 cgroup" \
		"$("${SYS[@]}" "$BIN" exec limited cat /proc/1/cgroup)" \
		"$("${SYS[@]}" "$BIN" exec limited cat /proc/self/cgroup)"
	mb rm -f limited >/dev/null
else
	skip_test "exec 的行程和容器在同一個 cgroup" "無法用 systemd-run --user 取得委派的 cgroup"
fi

echo "bridge 網路"
if [ "$mode" = root ]; then
	run_d --name netbox --net bridge sleep 300 >/dev/null
	check "ps 顯示 bridge 容器的 IP" \
		"$(mb ps | awk '$2 == "netbox" { print $5 }')" \
		"$(mb exec netbox sh -c 'ip -4 -o addr show eth0 | awk "{print \$4}" | cut -d/ -f1')"
	mb rm -f netbox >/dev/null
else
	skip_test "ps 顯示 bridge 容器的 IP" "bridge 模式需要 root"
fi

echo
echo "$pass 個通過，$fail 個失敗，$skip 個略過"
[ "$fail" -eq 0 ]
