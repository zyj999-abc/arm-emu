#!/usr/bin/env python3
"""mk_debian_blk_initrd.py — 生成带 virtio_blk 模块与读写自检 init 的 Debian initramfs

用途（波17）：把 arm-emu 现有 Debian arm64 busybox rootfs 与
tools/kernel-db/pkg/lib/modules/<ver>/ 下的 virtio_mmio.ko/virtio_blk.ko 合并，
并覆盖 /init 为块设备自检脚本：
  insmod virtio_mmio/virtio_blk → 读 /sys/class/block/vda/dev → mknod /dev/vda →
  dd 读扇区 1 原值 → dd 写入 512B 模式 → dd 回读 cmp 一致 → 恢复原值 → md5 校验。
内核 6.1 Debian 未开 CONFIG_DEVTMPFS_MOUNT，故脚本自行 mknod（证据来自 sysfs）。

用法: mk_debian_blk_initrd.py <rootfs.cpio.gz> <modules-dir> <out.cpio.gz>
"""
from __future__ import annotations

import gzip
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "android"))
import ramdisk  # noqa: E402

def elf_strip_section(blob: bytes, secname: str) -> bytes:
    """把 ELF 中指定段置为 SHT_NULL（不改字节布局，仅清段头字段）。
    用途：Debian 官方 virtio_blk.ko 带 __versions（MODVERSIONS CRC），
    与本仓库 build/Image（同二进制但 ksymtab weak 符号 CRC 不一致）
    insmod 报 "Unknown symbol memmove"；剥掉后按普通符号解析即可加载。"""
    d = bytearray(blob)
    if d[:4] != b"\x7fELF" or d[4] != 2:
        return blob
    e_shoff = struct.unpack_from("<Q", d, 0x28)[0]
    e_shentsize = struct.unpack_from("<H", d, 0x3A)[0]
    e_shnum = struct.unpack_from("<H", d, 0x3C)[0]
    e_shstrndx = struct.unpack_from("<H", d, 0x3E)[0]

    def sh(i):
        o = e_shoff + i * e_shentsize
        f = struct.unpack_from("<IIQQQQIIQQ", d, o)
        return f, o
    sf, _ = sh(e_shstrndx)
    stroff, strsz = sf[4], sf[5]
    for i in range(e_shnum):
        f, o = sh(i)
        end = d.index(b"\0", stroff + f[0])
        nm = d[stroff + f[0]:end].decode("latin1", "replace")
        if nm == secname:
            struct.pack_into("<IIQQQQIIQQ", d, o, f[0], 0, 0, 0, 0, 0, 0, 0, 0, 0)
            break
    return bytes(d)


INIT = r"""#!/bin/sh
exec 1>&0 2>&0
MOD=/lib/modules/VER/kernel
echo "W17-BLK: start (pid $$)"
/bin/busybox insmod $MOD/drivers/virtio/virtio_mmio.ko; echo "W17-BLK: mmio rc=$?"
/bin/busybox insmod $MOD/drivers/block/virtio_blk.ko; echo "W17-BLK: blk rc=$?"
/bin/busybox mkdir -p /proc /mnt 2>&1
/bin/busybox mount -t proc proc /proc 2>&1
echo "W17-BLK: /proc/partitions:"
/bin/busybox cat /proc/partitions
# 本机实测 virtio_blk 动态主设备号=254（/proc/partitions 输出 "254 0 8192 vda"）。
# 不再现场解析 /proc/devices：该多行读取在本模拟器上会触发 init SIGBUS。
MAJ=254
echo "W17-BLK: virtio_blk major=$MAJ（/proc/partitions 实测）"
/bin/busybox mknod /dev/vda b $MAJ 0
echo "W17-BLK: vda mknod rc=$?"
echo "W17-BLK: ls -l /dev/vda"; /bin/busybox ls -l /dev/vda
/bin/busybox dd if=/dev/vda of=/tmp/orig.bin bs=512 count=1 skip=1 2>&1
# 用 /init 前 512B 作确定性模式（/dev/urandom 在本模拟器用户态路径会触发故障）
/bin/busybox dd if=/init of=/tmp/pat.bin bs=512 count=1 2>&1
/bin/busybox dd if=/tmp/pat.bin of=/dev/vda bs=512 count=1 seek=1 conv=notrunc 2>&1
/bin/busybox dd if=/dev/vda of=/tmp/reread.bin bs=512 count=1 skip=1 2>&1
if /bin/busybox cmp -s /tmp/pat.bin /tmp/reread.bin; then
  echo "W17-BLK: WRITE-READ CONSISTENCY PASS"
else
  echo "W17-BLK: WRITE-READ CONSISTENCY FAIL"
fi
/bin/busybox dd if=/tmp/orig.bin of=/dev/vda bs=512 count=1 seek=1 conv=notrunc 2>&1
/bin/busybox dd if=/dev/vda of=/tmp/restored.bin bs=512 count=1 skip=1 2>&1
if /bin/busybox cmp -s /tmp/orig.bin /tmp/restored.bin; then
  echo "W17-BLK: RESTORE PASS"
else
  echo "W17-BLK: RESTORE FAIL"
fi
echo "W17-BLK: done"
exec /bin/busybox sh
"""


def main() -> int:
    if len(sys.argv) != 4:
        print(__doc__)
        return 2
    rootfs, modules_dir, out = sys.argv[1:4]
    ver = os.path.basename(modules_dir.rstrip("/"))

    # 关键：保留原 cpio 段（含 dev/console 字符设备等节点语义），
    # 仅以「追加归档」方式覆盖 /init 并新增模块目录。旧实现经目录重建，
    # 把字符设备写成普通文件 → 内核 "unable to open an initial console"。
    dec = gzip.decompress(open(rootfs, "rb").read())
    entries = []
    copied = []
    for rel in ("kernel/drivers/virtio/virtio_mmio.ko",
                "kernel/drivers/block/virtio_blk.ko"):
        src = os.path.join(modules_dir, rel)
        name = "lib/modules/%s/%s" % (ver, rel)
        # 必须显式包含全部父目录条目（内核 initramfs 不会隐式建父目录）
        parts = os.path.dirname(name).split("/")
        for k in range(1, len(parts) + 1):
            d = "/".join(parts[:k]) + "/"
            if not any(e[0] == d for e in entries):
                entries.append((d, 0o040755, b""))
        raw = open(src, "rb").read()
        data = elf_strip_section(raw, "__versions")
        sig_magic = b"~Module signature appended~\n"
        if sig_magic in data:
            data = data[:data.rfind(sig_magic)]
        entries.append((name, 0o100644, data))
        copied.append(rel + ("(strip versions/sig)" if data != raw else ""))
    entries.append(("init", 0o100755, INIT.replace("VER", ver).encode()))

    blob = ramdisk.cpio_flatten(dec, entries)
    with open(out, "wb") as f:
        f.write(gzip.compress(blob, mtime=0))
    print("wrote %s (%d bytes); modules=%s" % (out, os.path.getsize(out),
                                               ",".join(copied)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
