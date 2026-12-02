#!/usr/bin/env python3
"""mkinitramfs.py — 打包最小 initramfs（cpio newc 格式，不压缩）

内容：
  /init            用户态里程碑程序（tools/init.S → build/init.elf，0755）
  /dev/console     字符设备 5:1（内核为 init 打开控制台 stdio 的前提）

用法: mkinitramfs.py [--init build/init.elf] [-o build/initramfs.cpio]
"""
import argparse
import struct

def newc(name: bytes, mode: int, nlink: int, data: bytes,
         devmajor=0, devminor=0) -> bytes:
    # cpio newc 头 13 个 8 位十六进制字段：magic,ino,mode,uid,gid,nlink,mtime,
    # filesize,devmajor,devminor,rdevmajor,rdevminor,namesize,check（共 110 字符）
    hdr = (
        b"070701"
        + b"00000000"                     # ino
        + ("%08X" % mode).encode()        # mode
        + b"00000000" * 2                 # uid, gid
        + ("%08X" % nlink).encode()       # nlink
        + b"00000000"                     # mtime
        + ("%08X" % len(data)).encode()   # filesize
        + ("%08X" % 0).encode()           # devmajor
        + ("%08X" % 0).encode()           # devminor
        + ("%08X" % devmajor).encode()    # rdevmajor（设备号放 rdev 字段，r26 修正）
        + ("%08X" % devminor).encode()    # rdevminor
        + ("%08X" % (len(name) + 1)).encode()  # namesize（含 NUL）
        + b"00000000"                     # check
    )
    assert len(hdr) == 110, len(hdr)
    out = hdr + name + b"\0"
    out += b"\0" * ((4 - len(out) % 4) % 4)
    out += data
    out += b"\0" * ((4 - len(data) % 4) % 4)
    return out

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--init", default="build/init.elf")
    ap.add_argument("-o", default="build/initramfs.cpio")
    a = ap.parse_args()
    with open(a.init, "rb") as f:
        initbin = f.read()
    out = b""
    ino = 100
    # 目录 /
    out += newc(b".", 0o40755, 2, b"")
    # /dev/console 字符设备 5:1（mode = S_IFCHR | 0600）
    out += newc(b"dev", 0o40755, 3, b"")
    out += newc(b"dev/console", 0o020600, 1, b"", devmajor=5, devminor=1)
    # /init
    out += newc(b"init", 0o100755, 1, initbin)
    # TRAILER!!!（补齐 4 字节块）
    trailer = newc(b"TRAILER!!!", 0, 1, b"")
    out += trailer
    out += b"\0" * ((512 - len(out) % 512) % 512)
    with open(a.o, "wb") as f:
        f.write(out)
    print(f"initramfs {a.o}: {len(out)} bytes (init={len(initbin)}B)")

if __name__ == "__main__":
    main()
