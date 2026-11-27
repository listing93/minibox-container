#!/usr/bin/env python3
"""
測試用：產生各種 tar 檔（包括惡意的），給 tests/test_oci.sh 用。

用法：mktar.py <種類> <輸出檔> [參數]
"""
import io
import sys
import tarfile


def add_file(tar, name, data=b"", mode=0o644):
    info = tarfile.TarInfo(name)
    info.size = len(data)
    info.mode = mode
    tar.addfile(info, io.BytesIO(data))


def add_dir(tar, name, mode=0o755):
    info = tarfile.TarInfo(name)
    info.type = tarfile.DIRTYPE
    info.mode = mode
    tar.addfile(info)


def add_link(tar, name, target, kind=tarfile.SYMTYPE):
    info = tarfile.TarInfo(name)
    info.type = kind
    info.linkname = target
    tar.addfile(info)


def normal(tar, _arg):
    """各種正常的 entry：目錄、檔案、symlink、硬連結、長檔名、特殊權限"""
    add_dir(tar, "./")
    add_dir(tar, "./etc")
    add_file(tar, "./etc/hello", b"hello\n")
    add_file(tar, "bin/tool", b"#!/bin/sh\necho tool\n", 0o4755)
    add_link(tar, "etc/link", "hello")
    add_link(tar, "etc/hard", "etc/hello", tarfile.LNKTYPE)
    add_file(tar, "deep/" + "x" * 120 + "/" + "y" * 120, b"long\n")
    # 唯讀的目錄裡面還有檔案：目錄的權限要最後才設定
    add_dir(tar, "ro", 0o555)
    add_file(tar, "ro/inside", b"inside\n")
    # 同一個檔案出現兩次，後面的蓋掉前面的
    add_file(tar, "etc/twice", b"first\n")
    add_file(tar, "etc/twice", b"second\n")


def dotdot(tar, _arg):
    add_file(tar, "../escape", b"pwned\n")


def absolute(tar, _arg):
    add_file(tar, "/abs/file", b"inside\n")


def through_symlink(tar, outside):
    """先放一個指向外面的 symlink，再「穿過」它寫檔案"""
    add_link(tar, "link", outside)
    add_file(tar, "link/pwned", b"pwned\n")


def relative_symlink(tar, _arg):
    add_link(tar, "up", "../..")
    add_file(tar, "up/pwned", b"pwned\n")


def hardlink_out(tar, _arg):
    add_link(tar, "hl", "../../etc/passwd", tarfile.LNKTYPE)


def whiteout_lower(tar, _arg):
    """下層：/opt 裡有 a、b，還有一個 /etc/motd2"""
    add_dir(tar, "opt")
    add_file(tar, "opt/a", b"a\n")
    add_file(tar, "opt/b", b"b\n")
    add_dir(tar, "etc")
    add_file(tar, "etc/motd2", b"motd\n")
    add_file(tar, "etc/keep", b"keep\n")


def whiteout_upper(tar, _arg):
    """上層：/opt 整個換掉（opaque），只剩 c；刪掉 /etc/motd2"""
    add_dir(tar, "opt")
    add_file(tar, "opt/.wh..wh..opq")
    add_file(tar, "opt/c", b"c\n")
    add_file(tar, "etc/.wh.motd2")


KINDS = {
    "normal": normal,
    "dotdot": dotdot,
    "absolute": absolute,
    "through-symlink": through_symlink,
    "relative-symlink": relative_symlink,
    "hardlink-out": hardlink_out,
    "whiteout-lower": whiteout_lower,
    "whiteout-upper": whiteout_upper,
}


def main():
    kind, out = sys.argv[1], sys.argv[2]
    arg = sys.argv[3] if len(sys.argv) > 3 else None
    fmt = tarfile.GNU_FORMAT if kind == "normal-gnu" else tarfile.PAX_FORMAT
    if kind == "normal-gnu":
        kind = "normal"
    with tarfile.open(out, "w", format=fmt) as tar:
        KINDS[kind](tar, arg)


if __name__ == "__main__":
    main()
