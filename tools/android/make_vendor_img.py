#!/usr/bin/env python3
"""make_vendor_img.py — 生成 arm-emu 自建最小 vendor 分区镜像（波22）

背景（docs/android/L4B-STATUS.md §18）：GSI 只含 system.img，Android init 走到
SEPolicy 编译时依次需要：
  /vendor/etc/selinux/plat_sepolicy_vers.txt   （mapping 版本，决定
        /system/etc/selinux/mapping/<ver>.cil 的选择；实测值格式为 "<sdk>.0"，
        与模拟器 vendor.img 的 "34.0\\n" 一致，且 GSI 存在 mapping/34.0.cil）
  /vendor/etc/selinux/vendor_sepolicy.cil      （secilc 编译输入，缺失即
        LOG(ERROR) "Missing ..." 并放弃编译）
  /vendor/etc/selinux/plat_pub_versioned.cil  （同上）
本脚本以 staging 目录 + mke2fs(-d) 生成 raw ext4 镜像，可复现，不改 GSI
system.img。默认策略为**最小空 vendor 域**（不引用任何 plat 符号，避免与 GSI
plat_sepolicy.cil 符号集不匹配），靠 init 自身调 /system/bin/secilc 编译。

用法:
  tools/android/make_vendor_img.py [-o build/android/vendor.img]
      [--stage build/android/vendor-root]
      [--vers 34.0] [--size-mb 16]
      [--system-img tools/assets/gsi-system.img]
      [--check-system-img]   # 校验 vers 在 system 的 mapping/ 中存在
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))

# 最小 vendor 策略：空 block，仅声明块名。不引用 plat 符号，secilc 可独立编译。
# 注意：secilc 的 CIL 词法只认 ';' 行注释；AOSP 源码里的 "(comment ...)" 是
# checkpolicy/CIL 扩展形式，实测本机 GSI 的 secilc 报 "Unknown keyword comment"
# （build/w22-android-full.log），故不使用。
#
# 波23 增补（根因修复，见 docs/android/L4B-STATUS.md §20）：
#   ACK android14-6.1 内核 CONFIG_DEVTMPFS=n（build/android/kconfig.txt），
#   GSI ramdisk 的 /init 只能 fallback：mount("tmpfs","/dev","tmpfs",...) +
#   mknod("/dev/null",S_IFCHR|0666,makedev(1,3))（字符串实测于 ramdisk /init）。
#   plat_sepolicy.cil 用 fsuse trans 把 tmpfs/devtmpfs inode 分别标成
#   tmpfs:s0 / device:s0（L69-70），因此 /dev/null 失去 file_contexts 里
#   null_device 标签；而 plat 对 kernel->tmpfs chr_file 仅有 write/getattr/
#   relabelto（L13127/L23423），无 read/open/ioctl。init(pid=1) 在
#   enforcing 开启后首次读 /dev/null 即被拒 -> panic exitcode=0x100
#   （build/w22-android-full2.log L35.591018）。
#   此处补 kernel 域对 tmpfs 的常规文件权限（仅模拟器环境；等价于真实设备
#   ueventd/restorecon 完成前的早期窗口）。理想根治是启用 devtmpfs + 预置
#   节点 restorecon，但本内核 config 不可改，故以最小 allow 收口。
VENDOR_CIL = b"""; armemu wave23 minimal vendor policy (empty vendor domain)
; kernel-domain early /dev access on tmpfs (no CONFIG_DEVTMPFS -> init mounts tmpfs)
(block vendor)
(allow kernel tmpfs (chr_file (read write open getattr ioctl)))
(allow kernel tmpfs (blk_file (read write open getattr ioctl)))
(allow kernel tmpfs (lnk_file (read getattr)))
(allow kernel tmpfs (file (read write open getattr append)))
(allow kernel tmpfs (dir (read write open getattr search add_name remove_name)))
"""

# plat_pub_versioned：真实设备此文件由构建系统生成（含 versioned roletype/
# typeattribute），本波只需存在且语法合法，故给空 block。
PLAT_PUB_VERSIONED_CIL = b"""; armemu wave22 placeholder plat_pub_versioned (empty block)
(block plat_pub_versioned)
"""


def check_mapping(system_img: str, vers: str) -> bool:
    """用 debugfs 列 /system/etc/selinux/mapping，确认 <vers>.cil 存在。"""
    try:
        out = subprocess.run(
            ["debugfs", "-R", "ls -l /system/etc/selinux/mapping", system_img],
            capture_output=True, text=True, check=False).stdout
    except FileNotFoundError:
        print("debugfs 不可用，跳过 mapping 校验", file=sys.stderr)
        return True
    name = vers + ".cil"
    ok = name in out
    if not ok:
        print("警告：%s 中不存在 mapping/%s（init 将找不到映射文件而 secilc 失败）"
              % (system_img, name), file=sys.stderr)
    else:
        print("mapping 校验通过：mapping/%s 存在" % name)
    return ok


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", default="build/android/vendor.img")
    ap.add_argument("--stage", default="build/android/vendor-root")
    ap.add_argument("--vers", default="34.0",
                    help="plat_sepolicy_vers.txt 内容（默认 34.0，对应 SDK34 mapping/34.0.cil）")
    ap.add_argument("--size-mb", type=int, default=16)
    ap.add_argument("--system-img", default="tools/assets/gsi-system.img")
    ap.add_argument("--check-system-img", action="store_true")
    a = ap.parse_args()

    stage = os.path.join(ROOT, a.stage)
    out = os.path.join(ROOT, a.o)
    if os.path.isdir(stage):
        shutil.rmtree(stage)
    os.makedirs(os.path.join(stage, "etc", "selinux"))

    files = {
        "etc/selinux/plat_sepolicy_vers.txt": (a.vers + "\n").encode(),
        "etc/selinux/vendor_sepolicy.cil": VENDOR_CIL,
        "etc/selinux/plat_pub_versioned.cil": PLAT_PUB_VERSIONED_CIL,
    }
    for rel, data in files.items():
        p = os.path.join(stage, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data)

    if a.check_system_img:
        check_mapping(os.path.join(ROOT, a.system_img), a.vers)

    os.makedirs(os.path.dirname(out), exist_ok=True)
    cmd = ["mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096",
           "-L", "vendor", "-d", stage, out, "%dM" % a.size_mb]
    subprocess.run(cmd, cwd=ROOT, check=True)
    sz = os.path.getsize(out)
    h = hashlib.sha256(open(out, "rb").read()).hexdigest()
    print("vendor 镜像: %s (%d bytes, sha256=%s)" % (a.o, sz, h))
    for rel, data in files.items():
        print("  %-42s %6d B  %r" % (rel, len(data), data.split(b"\n")[0][:52]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
