#!/usr/bin/env bash
#
# M3 整合測試：用 cgroups v2 限制記憶體、CPU 和行程數。
#
# 用法：tests/test_m3.sh [minibox 執行檔路徑] [rootfs 目錄]
#
# root 模式直接執行；rootless 模式會透過
#   systemd-run --user --scope -p Delegate=yes
# 取得 systemd 委派的 cgroup。環境不支援的項目會顯示「略過」。
set -u

BIN=${1:-./build/minibox}
ROOTFS=${2:-rootfs/alpine}
pass=0
fail=0
skip=0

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

# 容器裡（沿用 host 檔案系統時）讀自己 cgroup 裡某個檔案的指令
cg_cat() { echo 'cat /sys/fs/cgroup$(sed "s/^0:://" /proc/self/cgroup)/'"$1"; }

if [ "$(id -u)" -eq 0 ]; then
	mode=root
	RUN=("$BIN" run)
	if grep -qw cpu /sys/fs/cgroup/cgroup.controllers; then
		has_cpu=yes
	else
		has_cpu=no
	fi
else
	mode=rootless
	SYSRUN=(systemd-run --user --scope -p Delegate=yes --quiet)
	if ! "${SYSRUN[@]}" true 2>/dev/null; then
		echo "略過 M3 測試：無法用 systemd-run --user 取得委派的 cgroup"
		exit 0
	fi
	RUN=("${SYSRUN[@]}" "$BIN" run)
	has_cpu=$("${SYSRUN[@]}" sh -c 'grep -qw cpu /sys/fs/cgroup$(sed "s/^0:://" /proc/self/cgroup)/cgroup.controllers && echo yes || echo no')
fi
echo "測試 $BIN 的資源限制（$mode 模式，cpu controller：$has_cpu）"

echo "限制的設定值"
check "--memory 64m 寫入 memory.max" "67108864" \
	"$("${RUN[@]}" --memory 64m sh -c "$(cg_cat memory.max)")"
check "限制記憶體時不允許使用 swap" "0" \
	"$("${RUN[@]}" --memory 64m sh -c "$(cg_cat memory.swap.max)")"
check "--pids 20 寫入 pids.max" "20" \
	"$("${RUN[@]}" --pids 20 sh -c "$(cg_cat pids.max)")"
if [ "$has_cpu" = yes ]; then
	check "--cpus 0.5 寫入 cpu.max" "50000 100000" \
		"$("${RUN[@]}" --cpus 0.5 sh -c "$(cg_cat cpu.max)")"
else
	skip_test "--cpus 0.5 寫入 cpu.max" "cpu controller 不可用"
fi
check "沒有指定限制時不會建立 cgroup" "$(cat /proc/self/cgroup)" \
	"$("$BIN" run cat /proc/self/cgroup)"

echo "記憶體限制"
check "上限內的程式可以正常執行" "10485760" \
	"$("${RUN[@]}" --memory 64m sh -c 'head -c 10485760 /dev/zero | tail | wc -c')"
# tail 讀 /dev/zero 會等不到換行，把資料一直存在記憶體裡
check "超過上限會被 OOM killer 終止（結束碼 137）" "137" \
	"$("${RUN[@]}" --memory 32m tail /dev/zero >/dev/null 2>&1; echo $?)"
check "被 OOM 終止時 minibox 會提示原因" "1" \
	"$("${RUN[@]}" --memory 32m tail /dev/zero 2>&1 >/dev/null | grep -c 'OOM killer')"

echo "行程數限制"
check "上限內可以正常建立行程" "ok" \
	"$("${RUN[@]}" --pids 10 sh -c 'sleep 0.1 & sleep 0.1 & wait; echo ok')"
# PID 1 的 sh 加上兩個 sleep 剛好 3 個，第三個 sleep 就 fork 不出來
check "超過上限時 fork 會失敗" "yes" \
	"$("${RUN[@]}" --pids 3 sh -c 'sleep 1 & sleep 1 & sleep 1 & wait' 2>&1 |
		grep -qi fork && echo yes || echo no)"
if [ -d "$ROOTFS" ]; then
	check "在 Alpine rootfs 裡限制一樣有效" "yes" \
		"$("${RUN[@]}" --rootfs "$ROOTFS" --pids 3 sh -c 'sleep 1 & sleep 1 & sleep 1 & wait' 2>&1 |
			grep -qi fork && echo yes || echo no)"
else
	skip_test "在 Alpine rootfs 裡限制一樣有效" "沒有 $ROOTFS，請先 make rootfs"
fi

echo "CPU 限制"
if [ "$has_cpu" = yes ]; then
	# 用 0.2 顆 CPU 跑 1 秒的無窮迴圈，cpu.stat 應該記錄到被節流（throttled）
	throttled=$("${RUN[@]}" --cpus 0.2 sh -c \
		'timeout 1 sh -c "while :; do :; done"; '"$(cg_cat cpu.stat)" |
		awk '$1 == "nr_throttled" { print ($2 > 0) ? "yes" : "no" }')
	check "超過 CPU 配額時會被節流" "yes" "$throttled"
else
	skip_test "超過 CPU 配額時會被節流" "cpu controller 不可用"
fi

echo "清理"
cg=$("${RUN[@]}" --pids 20 sed 's/^0:://' /proc/self/cgroup)
check "容器結束後不會留下 cgroup 目錄" "no" \
	"$([ -n "$cg" ] && [ -d "/sys/fs/cgroup$cg" ] && echo yes || echo no)"

echo "錯誤處理"
check "--memory 格式錯誤時回傳 2" "2" \
	"$("$BIN" run --memory abc true 2>/dev/null; echo $?)"
check "--cpus 0 回傳 2" "2" "$("$BIN" run --cpus 0 true 2>/dev/null; echo $?)"
check "--pids -1 回傳 2" "2" "$("$BIN" run --pids -1 true 2>/dev/null; echo $?)"
if [ "$mode" = rootless ]; then
	check "rootless 沒有委派的 cgroup 時回傳 125" "125" \
		"$("$BIN" run --pids 10 true 2>/dev/null; echo $?)"
	if [ "$has_cpu" = no ]; then
		check "cpu controller 沒有委派時，--cpus 回傳 125" "125" \
			"$("${RUN[@]}" --cpus 0.5 true 2>/dev/null; echo $?)"
	fi
fi

echo
echo "$pass 個通過，$fail 個失敗，$skip 個略過"
[ "$fail" -eq 0 ]
