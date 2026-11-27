#!/usr/bin/env bash
#
# 下載 Alpine Linux 官方的 minirootfs，驗證 SHA-256 之後解壓到目標目錄。
#
# 用法：scripts/get-rootfs.sh [目標目錄]      （預設 rootfs/alpine）
#
# 可用環境變數調整：
#   ALPINE_BRANCH   版本分支，例如 v3.20（預設 latest-stable）
#   ALPINE_ARCH     CPU 架構（預設為 uname -m）
#   ALPINE_MIRROR   下載站（預設 https://dl-cdn.alpinelinux.org/alpine）
set -euo pipefail

DEST=${1:-rootfs/alpine}
BRANCH=${ALPINE_BRANCH:-latest-stable}
ARCH=${ALPINE_ARCH:-$(uname -m)}
MIRROR=${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine}
BASE="$MIRROR/$BRANCH/releases/$ARCH"

if [ -e "$DEST" ]; then
	echo "$DEST 已經存在，略過下載（要重新下載請先刪除這個目錄）"
	exit 0
fi

fetch() { # fetch <網址> <輸出檔>
	if command -v curl >/dev/null 2>&1; then
		curl -fsSL -o "$2" "$1"
	elif command -v wget >/dev/null 2>&1; then
		wget -q -O "$2" "$1"
	else
		echo "錯誤：需要 curl 或 wget" >&2
		exit 1
	fi
}

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# latest-releases.yaml 列出這個版本的所有映像檔，從中找出 minirootfs
# 的檔名和 SHA-256。每個項目以 "-" 開頭，欄位順序不固定。
fetch "$BASE/latest-releases.yaml" "$tmp/releases.yaml"
read -r file sha256 < <(awk '
	/^-/                { flavor = ""; file = ""; sha = "" }
	$1 == "flavor:"     { flavor = $2 }
	$1 == "file:"       { file = $2 }
	$1 == "sha256:"     { sha = $2 }
	flavor == "alpine-minirootfs" && file != "" && sha != "" {
		print file, sha
		exit
	}
' "$tmp/releases.yaml") || true

if [ -z "${file:-}" ] || [ -z "${sha256:-}" ]; then
	echo "錯誤：在 $BASE/latest-releases.yaml 裡找不到 minirootfs" >&2
	exit 1
fi

echo "下載 $file ..."
fetch "$BASE/$file" "$tmp/$file"

echo "驗證 SHA-256 ..."
echo "$sha256  $tmp/$file" | sha256sum -c --quiet -

mkdir -p "$DEST"
tar -xzf "$tmp/$file" -C "$DEST"
echo "完成：$file 已解壓到 $DEST"
