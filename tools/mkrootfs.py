#!/usr/bin/env python3
"""mkrootfs.py — 打包真实用户态 rootfs（cpio newc，gzip 压缩）

L4.2：真实多进程用户态（Debian arm64 busybox-static）。
  /bin/busybox   真实 arm64 静态 ELF（Debian busybox-static 包）
  /bin/sh        -> /bin/busybox 符号链接
  /init          POSIX shell 脚本（binfmt_script 路径，非裸 ELF）
  /dev/console   字符设备 5:1
  /proc /tmp     目录

用法: mkrootfs.py --busybox build/l4/rootfs/usr/bin/busybox \
                   --init tools/init-l4.sh [-o build/rootfs.cpio.gz] \
                   [--extra /path=in/file] ...
  --extra 可重复：向 rootfs 增加文件（如 L4A-02 的 /undef_test）；
  名称须为绝对路径，父目录必须已在包内存在。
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
    ap.add_argument("--extra", action="append", default=[],
                    metavar="/path=in/file",
                    help="向 rootfs 增加文件（可重复）")
    ap.add_argument("--dir", action="append", default=[],
                    metavar="/path",
                    help="向 rootfs 增加目录（可重复；--extra 依赖父目录存在）")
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
    for d in a.dir:
        if not d.startswith("/") or d.endswith("/"):
            ap.error("--dir 名称须为非空绝对路径: %s" % d)
        out += newc(d[1:].encode(), 0o40755, b"", nlink=2)
    for spec in a.extra:
        if "=" not in spec:
            ap.error("--extra 需为 /path=in/file 形式: %s" % spec)
        name, path = spec.split("=", 1)
        if not name.startswith("/") or name.endswith("/"):
            ap.error("--extra 名称须为非空绝对路径: %s" % name)
        with open(path, "rb") as f:
            blob = f.read()
        out += newc(name[1:].encode(), 0o100755, blob)
    out += newc(b"TRAILER!!!", 0, b"")
    out = pad512(out)

    with open(a.o, "wb") as f:
        f.write(gzip.compress(out, mtime=0))
    print(f"mkrootfs: {a.o} cpio={len(out)}B total={len(open(a.o,'rb').read())}B")


if __name__ == "__main__":
    main()
