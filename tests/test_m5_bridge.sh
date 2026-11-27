#!/usr/bin/env bash
#
# M5 的 bridge 模式測試，由 tests/test_m5.sh 呼叫，必須以 root 身分執行。
#
# 用法：tests/test_m5_bridge.sh <minibox 執行檔> <rootfs 目錄> <host|sandbox>
#
#   host     在真正的 host 上測試，包含連到外部網路
#   sandbox  在 unshare 建立的沙盒裡測試（沒有對外網路，略過連外測試）
set -u

BIN=$1
ROOTFS=$2
WHERE=$3
pass=0
fail=0
skip=0

echo "測試 --net bridge（$([ "$WHERE" = host ] && echo "直接在 host 上" || echo "在 unshare 沙盒裡")）"

check() { # check <描述> <預期值> <實際值>
	if [ "$2" = "$3" ]; then
		printf '  PASS  %s\n' "$1"
		pass=$((pass + 1))
	else
		printf '  FAIL  %s\n        預期：%s\n        實際：%s\n' "$1" "$2" "$3"
		fail=$((fail + 1))
	fi
}

tmp=$(mktemp -d)
cleanup() {
	chmod -R u+rwx "$tmp" 2>/dev/null
	rm -rf "$tmp"
}
trap cleanup EXIT
export MINIBOX_STATE_DIR="$tmp/state"
leases="$MINIBOX_STATE_DIR/network/leases"

run_in() { "$BIN" run --rootfs "$ROOTFS" --net bridge "$@"; }
# 容器內：印出 eth0 的 IP
SHOW_IP='ip -4 -o addr show eth0 | awk "{print \$4}" | cut -d/ -f1'

# host 上接在 minibox0 的 veth 數量。容器結束後 kernel 是在背景（workqueue）
# 回收它的 network namespace，veth 會晚一點才消失，所以要數之前先等一下。
veth_count() { ip -o link show master minibox0 | wc -l; }
wait_no_veth() {
	for _ in $(seq 50); do
		[ "$(veth_count)" -eq 0 ] && return 0
		sleep 0.1
	done
}

# 在背景啟動一個容器，印出 IP 後再活 $2 秒。IP 寫到檔案 $1。
start_container() {
	run_in sh -c "$SHOW_IP; sleep $2" > "$1" &
	for _ in $(seq 50); do
		[ -s "$1" ] && return 0
		sleep 0.1
	done
}

echo "容器的網路設定"
ip=$(run_in sh -c "$SHOW_IP")
check "容器有 eth0，IP 在 10.200.0.0/24 網段" "yes" \
	"$(echo "$ip" | grep -qE '^10\.200\.0\.[0-9]+$' && echo yes || echo no)"
check "預設路由經過閘道 10.200.0.1" "1" \
	"$(run_in ip route | grep -c '^default via 10.200.0.1')"
check "可以 ping 到閘道" "ok" \
	"$(run_in sh -c 'ping -c1 -W2 10.200.0.1 >/dev/null && echo ok')"
check "DNS 使用外部伺服器，不是 127.x" "yes" \
	"$(run_in sh -c 'grep -q "^nameserver" /etc/resolv.conf && ! grep -q "^nameserver 127\." /etc/resolv.conf && echo yes || echo no')"
check "/etc/hosts 把 hostname 對應到容器的 IP" "1" \
	"$(run_in --hostname web sh -c 'ip=$('"$SHOW_IP"'); awk -v ip="$ip" "\$1 == ip && \$2 == \"web\"" /etc/hosts' | wc -l)"

echo "容器之間與 host"
wait_no_veth # 先等前面結束的容器的 veth 消失，下面才數得準
start_container "$tmp/a" 3
start_container "$tmp/b" 3
ip_a=$(cat "$tmp/a")
ip_b=$(cat "$tmp/b")
# 要在下面再啟動第三個容器之前數：它結束後 veth 也會晚一點才消失
check "執行中的容器在 host 上各有一個 veth 接在 minibox0" "2" \
	"$(veth_count)"
check "同時執行的兩個容器拿到不同的 IP" "yes" \
	"$([ -n "$ip_a" ] && [ -n "$ip_b" ] && [ "$ip_a" != "$ip_b" ] && echo yes || echo no)"
check "容器之間可以互相 ping" "ok" \
	"$(run_in sh -c "ping -c1 -W2 $ip_a >/dev/null && echo ok")"
check "host 可以 ping 到容器" "ok" \
	"$(ping -c1 -W2 "$ip_b" >/dev/null 2>&1 && echo ok)"
wait

echo "清理"
wait_no_veth
check "容器結束後 host 端的 veth 會消失" "0" "$(veth_count)"
check "容器結束後 IP 會被釋放" "0" "$(ls -A "$leases" | wc -l)"

# 模擬 minibox 被 kill -9、來不及釋放 IP：持有者的 PID 已經不存在
echo "999999 deadbeef0000" > "$leases/10.200.0.2"
check "持有者已經不在的 IP 會被收回再分配" "10.200.0.2" \
	"$(run_in sh -c "$SHOW_IP")"

echo "host 端的設定"
check "NAT 規則只有一條（重複執行不會重複加）" "1" \
	"$(iptables -w -t nat -S POSTROUTING | grep -c -- '-s 10.200.0.0/24 ! -o minibox0 -j MASQUERADE')"
check "IP 轉送已開啟" "1" "$(cat /proc/sys/net/ipv4/ip_forward)"

echo "對外網路"
if [ "$WHERE" = host ]; then
	check "容器可以透過 NAT 和 DNS 連到外部網站" "ok" \
		"$(run_in sh -c 'wget -q -T 10 -O /dev/null http://dl-cdn.alpinelinux.org/alpine/ && echo ok')"
else
	printf '  略過  容器可以透過 NAT 和 DNS 連到外部網站（沙盒沒有對外網路）\n'
	skip=$((skip + 1))
fi

echo
echo "$pass 個通過，$fail 個失敗，$skip 個略過"
[ "$fail" -eq 0 ]
