#!/usr/bin/env bash
#
# 加分項目的整合測試：OCI 映像檔（pull、images、rmi、run --image）。
#
# 用法：tests/test_oci.sh [minibox 執行檔] [rootfs 目錄] [imgprobe 執行檔]
#
# 前半段不需要網路：用 tests/mktar.py 產生各種（包括惡意的）tar，測試解壓。
# 後半段會從 Docker Hub 下載映像檔；沒有 curl 或連不上網路時略過。
# root 和一般使用者（rootless 模式）都可以執行。
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
BIN=$(realpath "${1:-./build/minibox}")
ROOTFS=$(realpath "${2:-rootfs/alpine}" 2>/dev/null || echo "${2:-rootfs/alpine}")
PROBE=$(realpath "${3:-./build/imgprobe}" 2>/dev/null || echo "${3:-./build/imgprobe}")
MKTAR="python3 $HERE/mktar.py"
pass=0
fail=0
skip=0

if [ ! -x "$PROBE" ]; then
	echo "找不到 $PROBE，請先執行 make build/imgprobe"
	exit 1
fi

if [ "$(id -u)" -eq 0 ]; then mode=root; else mode=rootless; fi
echo "測試 $BIN 的 OCI 映像檔（$mode 模式）"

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
yesno() { "$@" && echo yes || echo no; }

# 把 tar 解開到一個新目錄：untar <tar 檔> <目錄>，印出串流的 SHA-256
untar() {
	mkdir -p "$2"
	"$PROBE" untar "$2" "$mode" < "$1"
}

echo "解開 layer（tar）"
for fmt in normal normal-gnu; do
	$MKTAR "$fmt" "$tmp/$fmt.tar"
	out="$tmp/x-$fmt"
	hash=$(untar "$tmp/$fmt.tar" "$out" 2>&1)
	check "[$fmt] 解壓時順便算出整個串流的 SHA-256" \
		"$(sha256sum < "$tmp/$fmt.tar" | cut -c1-64)" "$hash"
	check "[$fmt] 檔案內容正確" "hello" "$(cat "$out/etc/hello" 2>&1)"
	check "[$fmt] symlink" "hello" "$(readlink "$out/etc/link")"
	check "[$fmt] 硬連結指向同一個檔案" \
		"$(stat -c %i "$out/etc/hello")" "$(stat -c %i "$out/etc/hard" 2>&1)"
	check "[$fmt] 超過 100 字元的長檔名" "long" \
		"$(cat "$out/deep/$(printf 'x%.0s' $(seq 120))/$(printf 'y%.0s' $(seq 120))" 2>&1)"
	check "[$fmt] 保留 setuid 等權限" "4755" "$(stat -c %a "$out/bin/tool")"
	check "[$fmt] 唯讀目錄裡的檔案也解得出來" "555 inside" \
		"$(stat -c %a "$out/ro") $(cat "$out/ro/inside" 2>&1)"
	check "[$fmt] 同一個路徑出現兩次時，後面的蓋掉前面的" "second" \
		"$(cat "$out/etc/twice")"
done

mkdir -p "$tmp/outside"
$MKTAR dotdot "$tmp/dotdot.tar"
check "拒絕含有 \"..\" 的路徑" "no" "$(yesno untar "$tmp/dotdot.tar" "$tmp/a/b" 2>/dev/null)"
check "...也沒有寫到外面" "no" "$(yesno test -e "$tmp/a/escape")"
$MKTAR absolute "$tmp/absolute.tar"
untar "$tmp/absolute.tar" "$tmp/abs" >/dev/null
check "絕對路徑當成相對路徑，解在 layer 裡面" "inside" "$(cat "$tmp/abs/abs/file" 2>&1)"
$MKTAR through-symlink "$tmp/sym.tar" "$tmp/outside"
check "拒絕穿過 symlink 寫到外面（symlink 指向絕對路徑）" "no" \
	"$(yesno untar "$tmp/sym.tar" "$tmp/sym" 2>/dev/null)"
check "...外面的目錄沒有被寫入" "0" "$(ls -A "$tmp/outside" | wc -l)"
$MKTAR relative-symlink "$tmp/rel.tar"
check "拒絕穿過 symlink 寫到外面（symlink 指向 ../..）" "no" \
	"$(yesno untar "$tmp/rel.tar" "$tmp/r/s/rel" 2>/dev/null)"
check "...外面沒有多出檔案" "no" "$(yesno test -e "$tmp/r/pwned")"
$MKTAR hardlink-out "$tmp/hl.tar"
check "拒絕指向外面的硬連結" "no" "$(yesno untar "$tmp/hl.tar" "$tmp/hl" 2>/dev/null)"

head -c 700 "$tmp/normal.tar" > "$tmp/short.tar"
check "不完整的 layer 會失敗" "no" "$(yesno untar "$tmp/short.tar" "$tmp/short" 2>/dev/null)"
cp "$tmp/normal.tar" "$tmp/bad.tar"
printf 'X' | dd of="$tmp/bad.tar" bs=1 seek=10 conv=notrunc 2>/dev/null
check "header 的 checksum 不對會失敗" "no" "$(yesno untar "$tmp/bad.tar" "$tmp/bad" 2>/dev/null)"

echo "whiteout"
$MKTAR whiteout-lower "$tmp/lower.tar"
$MKTAR whiteout-upper "$tmp/upper.tar"
untar "$tmp/lower.tar" "$tmp/lower" >/dev/null
untar "$tmp/upper.tar" "$tmp/upper" >/dev/null
check ".wh.<名稱> 轉成 overlayfs 的 whiteout（0/0 字元裝置）" "character special file 0:0" \
	"$(stat -c '%F %t:%T' "$tmp/upper/etc/motd2" 2>&1)"
# 只有最外層 user namespace 的 root 用 trusted.*（unshare 沙盒裡的 root 也用 user.*）
if [ "$mode" = root ] && [ "$(awk '{ print $1, $2, $3 }' /proc/self/uid_map)" = "0 0 4294967295" ]; then
	xattr=trusted.overlay.opaque
else
	xattr=user.overlay.opaque
fi
check ".wh..wh..opq 轉成目錄的 opaque xattr（$xattr）" "y" \
	"$(python3 -c "import os,sys; print(os.getxattr(sys.argv[1], '$xattr').decode())" "$tmp/upper/opt" 2>&1)"
if [ -d "$ROOTFS" ]; then
	layers=(--rootfs "$ROOTFS" --layer "$tmp/lower" --layer "$tmp/upper")
	check "overlay 疊起來後：被 whiteout 的檔案消失" "no" \
		"$(mb run "${layers[@]}" sh -c 'test -e /etc/motd2 && echo yes || echo no')"
	check "...同一個目錄的其他檔案還在" "keep" "$(mb run "${layers[@]}" cat /etc/keep)"
	check "...opaque 的目錄只剩上層的內容" "c" "$(mb run "${layers[@]}" ls /opt)"
else
	skip_test "whiteout 搭配 overlay" "找不到 $ROOTFS"
fi

echo "JSON"
json() { printf '%s' "$1" | "$PROBE" json "${@:2}" 2>/dev/null; }
check "跳脫字元與 Unicode（含 UTF-16 代理對）" 'a"b é 😀' \
	"$(json '{"s":"a\"b é 😀"}' s)"
check "陣列與巢狀物件" "2" "$(json '{"a":[1,{"b":2}]}' a 1 b)"
check "拒絕太深的巢狀結構" "no" \
	"$(yesno json "$(printf '[%.0s' $(seq 100))$(printf ']%.0s' $(seq 100))")"
check "拒絕結尾多餘的內容" "no" "$(yesno json '{"a":1} x')"
check "拒絕字串裡的控制字元" "no" "$(yesno json "$(printf '{"a":"x\001"}')")"

echo "映像檔名稱"
check "不合法的名稱（大寫）回傳 1" "1" "$(mb pull Alpine >/dev/null 2>&1; echo $?)"
check "--image 和 --rootfs 不能一起用" "2" \
	"$(mb run --image alpine --rootfs "$ROOTFS" true >/dev/null 2>&1; echo $?)"

# 以下需要網路
if ! command -v curl >/dev/null; then
	reason="沒有安裝 curl"
elif ! curl -s -o /dev/null --max-time 10 https://registry-1.docker.io/v2/; then
	reason="連不上 Docker Hub"
else
	reason=""
fi

echo "從 Docker Hub 下載"
if [ -n "$reason" ]; then
	skip_test "pull、run --image、rmi" "$reason"
else
	images_dir="$MINIBOX_STATE_DIR/images"
	out=$(mb pull alpine:3.20 2>&1)
	check "pull alpine:3.20" "0" "$?"
	digest=$(echo "$out" | awk '/^Digest:/ { print $2 }')
	check "images 列出下載的映像檔" "alpine 3.20" \
		"$(mb images | awk '$1 == "alpine" { print $1, $2 }')"
	check "run --image 執行映像檔" "3.20" \
		"$(mb run --image alpine:3.20 cat /etc/alpine-release | cut -d. -f1,2)"
	check "沒有給指令時執行映像檔的 CMD（/bin/sh）" "hi" \
		"$(echo 'echo hi' | mb run --image alpine:3.20)"
	check "再 pull 一次：layer 已經有了，不重新下載" "yes" \
		"$(mb pull alpine:3.20 2>&1 | grep -q 'already exists' && echo yes || echo no)"
	check "用 digest 指定版本（docker.io/library/alpine@sha256:...）" "0" \
		"$(mb pull "alpine@$digest" >/dev/null 2>&1; echo $?)"
	check "不存在的 digest 會失敗" "1" \
		"$(mb pull "alpine@sha256:$(printf '0%.0s' $(seq 64))" >/dev/null 2>&1; echo $?)"
	check "不存在的映像檔會失敗" "1" \
		"$(mb pull minibox-test/no-such-image >/dev/null 2>&1; echo $?)"

	out=$(mb run --image busybox:1.36 echo auto 2>"$tmp/auto.err")
	check "run --image 時本機沒有就自動下載" "auto" "$out"
	check "...下載進度印到 stderr（stdout 只有指令的輸出）" "yes" \
		"$(grep -q 'Unable to find image' "$tmp/auto.err" && echo yes || echo no)"

	# redis 有好幾個 layer，還有 ENTRYPOINT、WORKDIR 和環境變數
	R=redis:7-alpine
	mb pull "$R" >/dev/null 2>&1
	check "多個 layer 的映像檔" "yes" \
		"$([ "$(ls "$images_dir/layers" | wc -l)" -ge 4 ] && echo yes || echo no)"
	check "ENTRYPOINT 加上使用者給的參數" "redis-cli 7" \
		"$(mb run --image "$R" redis-cli --version | cut -d. -f1)"
	check "映像檔的 WORKDIR" "/data" "$(mb run --image "$R" pwd)"
	check "映像檔的環境變數" "7" \
		"$(mb run --image "$R" sh -c 'echo $REDIS_VERSION' | cut -d. -f1)"
	check "--entrypoint 換掉 ENTRYPOINT" "hello" \
		"$(mb run --image "$R" --entrypoint /bin/echo hello)"
	mb run -d --name cache --image "$R" sleep 300 >/dev/null
	check "exec 也用映像檔的 WORKDIR" "/data" "$(mb exec cache pwd)"
	check "exec 也用映像檔的環境變數" "7" \
		"$(mb exec cache sh -c 'echo $REDIS_VERSION' | cut -d. -f1)"
	check "有容器在用的映像檔不能刪除" "1" "$(mb rmi "$R" >/dev/null 2>&1; echo $?)"
	mb rm -f cache >/dev/null
	before=$(ls "$images_dir/layers" | wc -l)
	check "容器刪掉之後就可以刪除" "0" "$(mb rmi "$R" >/dev/null 2>&1; echo $?)"
	check "...沒有別的映像檔在用的 layer 也一起刪掉" "yes" \
		"$([ "$(ls "$images_dir/layers" | wc -l)" -lt "$before" ] && echo yes || echo no)"
	mb rmi alpine:3.20 "alpine@$digest" busybox:1.36 >/dev/null 2>&1
	check "全部刪除後不留下任何 layer 和 blob" "0 0" \
		"$(ls -A "$images_dir/layers" | wc -l) $(ls -A "$images_dir/blobs/sha256" | wc -l)"
	check "images 是空的" "0" "$(mb images -q | wc -l)"
fi

echo
echo "$pass 個通過，$fail 個失敗，$skip 個略過"
[ "$fail" -eq 0 ]
