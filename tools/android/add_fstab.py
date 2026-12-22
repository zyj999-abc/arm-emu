#!/usr/bin/env python3
"""add_fstab.py — 向 Android generic ramdisk 追加 first-stage fstab（cpio 拼接）

背景：GSI generic ramdisk 无 fstab，FirstStageMount 因缺少 required partitions
直接 LOG(FATAL)。Android init 会依次查找 `/first_stage_ramdisk/fstab.<suffix>`
等路径（见 init 内字符串），故以**追加 cpio 段**方式注入 fstab（不改系统镜像）。

拼接语义与通用 ramdisk 的「generic||vendor 多段」一致：在最后一段 TRAILER 的
512B 对齐填充后追加一个完整 cpio newc 归档；原文件先备份。

用法:
  add_fstab.py <in.cpio.gz> <out.cpio.gz> [--suffix armemu]
               [--dev /dev/block/vda] [--mnt /system] [--type ext4]
               [--mnt-flags ro] [--fs-mgr-flags first_stage_mount]
"""
from __future__ import annotations

import argparse
import gzip
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ramdisk  # noqa: E402


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("inp")
    ap.add_argument("out")
    ap.add_argument("--suffix", default="armemu")
    ap.add_argument("--dev", default="/dev/block/vda")
    ap.add_argument("--mnt", default="/system")
    ap.add_argument("--type", default="ext4")
    ap.add_argument("--mnt-flags", default="ro")
    ap.add_argument("--fs-mgr-flags", default="first_stage_mount")
    ap.add_argument("--entry", action="append", default=[],
                    metavar="DEV,MNT,TYPE,MNTFLAGS,FSFLAGS",
                    help="追加其它分区行。分隔符可用逗号或竖线；挂载选项内含逗号时"
                         "必须用竖线，如 /dev/block/vdc|/data|ext4|noatime,nosuid,nodev|wait,check")
    ap.add_argument("--busybox", default="",
                    help="可选：静态 busybox 拷入 /bin/busybox，并生成诊断脚本 "
                         "/first_stage.sh（init 会执行，打印 DT fstab/设备节点/手动挂载结果）")
    # 波44：丢弃既有 ramdisk 中的指定条目（如 GSI 自带 first_stage_ramdisk/
    # fstab.ranchu——它含 fileencryption/quota/latemount，会让 /data 挂载依赖
    # vold/metadata；本波用 fstab.armemu 的纯 ext4 行取代）。
    ap.add_argument("--drop", action="append", default=[], metavar="NAME",
                    help="从既有归档中删除指定路径条目（如 first_stage_ramdisk/fstab.ranchu）")
    a = ap.parse_args()

    dec = gzip.decompress(open(a.inp, "rb").read())
    if not ramdisk.is_cpio(dec):
        print("输入不是 cpio newc", file=sys.stderr)
        return 2

    lines = ["%s\t%s\t%s\t%s\t%s" %
             (a.dev, a.mnt, a.type, a.mnt_flags, a.fs_mgr_flags)]
    for ent in a.entry:
        parts = [p.strip() for p in ent.split("|")] if "|" in ent \
            else [p.strip() for p in ent.split(",")]
        if len(parts) != 5:
            print("--entry 需为 DEV,MNT,TYPE,MNTFLAGS,FSFLAGS", file=sys.stderr)
            return 2
        lines.append("\t".join(parts))
    content = ("# <dev>\t<mnt_point>\t<type>\t<mnt_flags>\t<fs_mgr_flags>\n" +
               "\n".join(lines) + "\n").encode()

    entries = []
    seen_dirs = set()
    for d in ("first_stage_ramdisk", "etc", ""):
        if d and d not in seen_dirs:
            entries.append((d + "/", 0o040755, b""))
            seen_dirs.add(d)
    for base in ("first_stage_ramdisk", "", "etc"):
        name = (base + "/" if base else "") + "fstab." + a.suffix
        entries.append((name, 0o100644, content))

    if a.busybox:
        bb = open(a.busybox, "rb").read()
        entries.append(("bin/", 0o040755, b""))
        entries.append(("bin/busybox", 0o100755, bb))
        script = """#!/bin/busybox sh
echo W17-FS-START
ls -l /proc/device-tree/firmware/android/fstab 2>&1
ls -l /proc/device-tree/firmware/android/fstab/system 2>&1
cat /proc/device-tree/firmware/android/fstab/system/dev 2>&1; echo
ls -l /dev/block 2>&1
ls /sys/block 2>&1
ls -l /first_stage_ramdisk 2>&1
cat /first_stage_ramdisk/fstab.armemu 2>&1
echo W17-FS-MOUNT-TRY
/bin/busybox mount -t ext4 -o ro /dev/block/vda /mnt 2>&1
echo W17-FS-MOUNT-RC=$?
/bin/busybox mount 2>&1
echo W17-FS-END
"""
        entries.append(("first_stage.sh", 0o100755, script.encode()))

    # 规范成单一归档：既有段原样保留（含设备节点/顺序），追加新条目
    blob = ramdisk.cpio_flatten(dec, entries, drop=tuple(a.drop))
    open(a.out, "wb").write(gzip.compress(blob, mtime=0))
    print("wrote %s (%d bytes): %s" % (a.out, os.path.getsize(a.out),
                                       ", ".join(n for n, _, _ in entries
                                                 if not n.endswith("/"))))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
