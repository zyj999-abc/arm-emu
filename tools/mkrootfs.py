#!/usr/bin/env python3
"""mkrootfs.py — 打包真实用户态 rootfs（cpio newc，gzip 压缩）

L4.2：真实多进程用户态（Debian arm64 busybox-static）。
  /bin/busybox   真实 arm64 静态 ELF（Debian busybox-static 包）
  /bin/sh        -> /bin/busybox 符号链接
  /init          POSIX shell 脚本（binfmt_script 路径，非裸 ELF）
  /dev/console   字符设备 5:1
  /proc /tmp     目录

用法: mkrootfs.py --busybox build/l4/rootfs/usr/bin/busybox \
                   --init tools/init-l4.sh -o build/rootfs.cpio.gz
"""
import argparse
import gzip
import struct

NEWC_MAGIC = b"070701"


def newc(name: bytes, mode: int, data: bytes, nlink=1,
         devmajor=0, devminor=0) -> bytes:
    hdr = (
        NEWC_MAGIC
        + b"%08X" % 0                       # ino
        + b"%08X" % mode
        + b"00000000" * 2                   # uid, gid
        + b"%08X" % nlink
        + b"00000000"                       # mtime
        + b"%08X" % len(data)               # filesize
        + b"00000000" * 2                   # devmajor, devminor
        + b"%08X" % devmajor                # rdevmajor
        + b"%08X" % devminor                # rdevminor
        + b"%08X" % (len(name) + 1)         # namesize（含 NUL）
        + b"00000000"                       # check
    )
    assert len(hdr) == 110, len(hdr)
    out = hdr + name + b"\0"
    out += b"\0" * ((4 - len(out) % 4) % 4)
    out += data
    out += b"\0" * ((4 - len(data) % 4) % 4)
    return out


def pad512(out: bytes) -> bytes:
    return out + b"\0" * ((512 - len(out) % 512) % 512)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--busybox", required=True)
    ap.add_argument("--init", required=True)
    ap.add_argument("-o", default="build/rootfs.cpio.gz")
    a = ap.parse_args()

    with open(a.busybox, "rb") as f:
        busybox = f.read()
    with open(a.init, "rb") as f:
        initscript = f.read()
    # 防呆：必须是以 \n 结尾的真实 arm64 ELF
    assert busybox[:4] == b"\x7fELF" and busybox[18:20] == b"\xb7\x00", \
        "busybox 不是 arm64 ELF"

    out = b""
    # 目录 nlink ≥2（含 . 与 ..），文件/链接为 1
    out += newc(b".", 0o40755, b"", nlink=2)
    out += newc(b"bin", 0o40755, b"", nlink=2)
    out += newc(b"bin/busybox", 0o100755, busybox)
    # 符号链接：S_IFLNK | 0777，data = 目标路径
    out += newc(b"bin/sh", 0o120777, b"/bin/busybox")
    out += newc(b"dev", 0o40755, b"", nlink=2)
    out += newc(b"dev/console", 0o020600, b"", devmajor=5, devminor=1)
    out += newc(b"proc", 0o40755, b"", nlink=2)
    out += newc(b"tmp", 0o40755, b"", nlink=2)
    out += newc(b"init", 0o100755, initscript)
    out += newc(b"TRAILER!!!", 0, b"")
    out = pad512(out)

    with open(a.o, "wb") as f:
        f.write(gzip.compress(out, mtime=0))
    print(f"mkrootfs: {a.o} cpio={len(out)}B total={len(open(a.o,'rb').read())}B")


if __name__ == "__main__":
    main()
