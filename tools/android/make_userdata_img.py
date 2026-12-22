#!/usr/bin/env python3
"""make_userdata_img.py — 制备 arm-emu Android userdata 分区离线镜像（波44）

背景（docs/L5-PLAN.md 依赖链 #2 / docs/android/L4B-STATUS.md §27.7）：
Android 的 `/data` 一直借道 tmpfs（L5-PLAN 缺口 #2），缺真实 userdata 分区，
阻塞 APK 落盘与 vold/FBE 语义。本脚本产出一个**独立、稀疏、可复现**的 ext4
userdata 镜像，供第三块 virtio-blk（槽4，guest /dev/vdc）离线校验与后续低负载
引导验证使用；本轮不做 Android 全启动长跑。

设计要点：
  * 稀疏文件：先 truncate 到目标容量（默认 3GiB），ext4 元数据用
    lazy_itable_init/lazy_journal_init，实际落盘仅数 MB～数十 MB；
  * 内核 config 核对：build/android/kconfig.txt 同时含 CONFIG_EXT4_FS=y 与
    CONFIG_F2FS_FS=y；GSI ramdisk 自带 fstab.ranchu 的 /data 行即 ext4，故选
    ext4 与既有 GSI 约定一致（f2fs 作为可选 --type）；
  * SELinux：把根 inode 的 security.selinux 直接烧为 system_data_file:s0，
    避免空 userdata 首挂时根目录 unlabeled（与 make_vendor_img.py 同策略）；
    预置 media/0 并标 media_rw_data_file:s0（按需 --seed-dirs）；
  * 可复现：固定 UUID/hash_seed，mkfs 后归零 superblock 时间戳，重复构建
    sha256 一致（由 tools/android/check_userdata_assets.py 实证）。

用法:
  python3 tools/android/make_userdata_img.py \
      [-o build/android/userdata.img] [--size-mb 3072] [--label userdata]
      [--type ext4] [--uuid 00000000-0000-4000-8000-000000000002]
      [--seed-dirs] [--root-context u:object_r:system_data_file:s0]
      [--journal-mb 16] [--mkfs mke2fs] [--debugfs debugfs]
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))

# Android 14 GSI plat_file_contexts：/data 根与 /data/media 的类型
DEFAULT_ROOT_CTX = "u:object_r:system_data_file:s0"
MEDIA_CTX = "u:object_r:media_rw_data_file:s0"
SEED_DIRS = ("media", "media/0")


def run(cmd, **kw):
    print("+ " + " ".join(str(c) for c in cmd))
    return subprocess.run([str(c) for c in cmd], check=True, **kw)


def dbg(img: str, debugfs: str, cmds: list[str]) -> None:
    """以 -w 批处理执行 debugfs 命令（每条一个 -R）。"""
    for c in cmds:
        run([debugfs, "-w", "-R", c, img])


def _used_inodes(path: str) -> list[int]:
    """解析 ext4 inode bitmap，返回全部已分配 inode 号（含 1/7/8 等特殊项）。"""
    import math
    with open(path, "rb") as f:
        head = f.read(8192)
        sb = head[1024:2048]
        blocks_count = struct.unpack_from("<I", sb, 0x04)[0]
        first_data_block = struct.unpack_from("<I", sb, 0x14)[0]
        blocks_per_group = struct.unpack_from("<I", sb, 0x20)[0]
        inodes_per_group = struct.unpack_from("<I", sb, 0x28)[0]
        inode_size = struct.unpack_from("<H", sb, 0x58)[0] or 256
        groups = math.ceil((blocks_count - first_data_block) / blocks_per_group)
        gdt_off = (first_data_block + 1) * 4096
        inos = []
        for g in range(groups):
            f.seek(gdt_off + g * 64)
            desc = f.read(64)
            if len(desc) < 64:
                break
            imap_blk = struct.unpack_from("<I", desc, 0x04)[0]
            f.seek(imap_blk * 4096)
            bits = f.read((inodes_per_group + 7) // 8)
            base = g * inodes_per_group
            for byte_i, byte in enumerate(bits):
                if not byte:
                    continue
                for b in range(8):
                    if byte & (1 << b):
                        inos.append(base + byte_i * 8 + b + 1)
        assert inode_size >= 128
    return sorted(set(inos))


def zero_inode_times(img: str, debugfs: str) -> int:
    """把全部已用 inode 的 atime/ctime/mtime/crtime 归零。

    必要性：mke2fs/debugfs mkdir 会写入当前时间；只靠 set_super_value 无法
    清 inode 时间（且 debugfs 每次 -w 还会刷新超块 wtime）。inode bitmap
    精确枚举避免遗漏 bad(1)/resize(7)/journal(8) 等特殊 inode；debugfs
    set_inode_field 会同步重算 metadata_csum 校验和。"""
    inos = _used_inodes(img)
    for ino in inos:
        for fld in ("atime", "ctime", "mtime", "crtime"):
            subprocess.run([debugfs, "-w", "-R",
                            "set_inode_field <%d> %s 0" % (ino, fld), img],
                           check=False, capture_output=True)
    return len(inos)


def crc32c(data: bytes, crc: int = 0xFFFFFFFF) -> int:
    """Castagnoli crc32c（与 Linux ext4 superblock 校验和一致，无 final xor）。"""
    poly = 0x82F63B78
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ poly if crc & 1 else crc >> 1
    return crc & 0xFFFFFFFF


def _fix_sb_times(sb: bytearray) -> None:
    """清零 s_mtime/s_wtime 并重算 s_checksum（偏移 0x3FC）。"""
    sb[0x2C:0x34] = b"\x00" * 8          # s_mtime @0x2C, s_wtime @0x30
    sb[0x3FC:0x400] = struct.pack("<I", crc32c(bytes(sb[:0x3FC])))


def normalize_superblocks(path: str, size_mb: int) -> int:
    """归一化主/备超级块时间戳，使重复构建字节一致。

    为什么必须直接改字节：debugfs 每次 -w 写都会刷新 s_wtime，无论先
    set_super_value wtime 0 还是后设都无效；备份超级块（组 1/3/5/7/9）
    同样带 mkfs 时刻。这里扫描组边界上的 ext4 magic，逐个零时间戳+重算
    crc32c（算法经实测与内核 ext4_superblock_csum 一致）。"""
    group_blk = 32768                      # 4096B 块、默认 blocks_per_group
    groups = (size_mb * 256 + group_blk - 1) // group_blk
    n = 0
    prim = None
    with open(path, "r+b") as f:
        # 主超级块位于字节 1024
        f.seek(1024)
        sb = bytearray(f.read(1024))
        if len(sb) >= 0x400 and struct.unpack_from("<H", sb, 0x38)[0] == 0xEF53:
            _fix_sb_times(sb)
            f.seek(1024)
            f.write(sb)
            prim = bytes(sb)
            n += 1
        # 备份超级块：mke2fs 会写入随机 s_uuid/lastcheck（与主超块不同），
        # 直接以主超块覆盖，保证跨构建一致且与主超块自洽。
        for g in range(groups):
            off = g * group_blk * 4096
            if prim is None:
                break
            f.seek(off)
            sb = bytearray(f.read(1024))
            if len(sb) >= 0x400 and struct.unpack_from("<H", sb, 0x38)[0] == 0xEF53:
                f.seek(off)
                f.write(prim)
                n += 1
    return n


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", default="build/android/userdata.img")
    ap.add_argument("--size-mb", type=int, default=3072,
                    help="表观容量 MiB（稀疏，默认 3072=3GiB）")
    ap.add_argument("--label", default="userdata")
    ap.add_argument("--type", default="ext4", choices=("ext4", "f2fs"))
    ap.add_argument("--uuid", default="00000000-0000-4000-8000-000000000002")
    ap.add_argument("--journal-mb", type=int, default=16)
    ap.add_argument("--inode-ratio", type=int, default=16384)
    ap.add_argument("--seed-dirs", action="store_true",
                    help="预置 media/0 并打 media_rw_data_file 标签")
    ap.add_argument("--root-context", default=DEFAULT_ROOT_CTX)
    ap.add_argument("--mkfs", default="mke2fs")
    ap.add_argument("--debugfs", default="debugfs")
    a = ap.parse_args()

    out = os.path.join(ROOT, a.o)
    os.makedirs(os.path.dirname(out), exist_ok=True)

    # ---- 1) 稀疏预分配 ----
    if os.path.exists(out):
        os.unlink(out)
    with open(out, "wb") as f:
        f.truncate(a.size_mb << 20)
    apparent = os.path.getsize(out)
    print("稀疏预分配: %s (%d bytes, %.2f GiB)"
          % (a.o, apparent, apparent / (1 << 30)))

    # ---- 2) 格式化 ----
    if a.type == "f2fs":
        if shutil.which("mkfs.f2fs") is None:
            print("mkfs.f2fs 不可用，回退 ext4（内核 CONFIG_F2FS_FS=y 亦支持）",
                  file=sys.stderr)
            a.type = "ext4"
    if a.type == "ext4":
        cmd = [a.mkfs, "-q", "-F", "-t", "ext4", "-b", "4096",
               "-L", a.label, "-U", a.uuid,
               "-i", str(a.inode_ratio),
               "-J", "size=%d" % a.journal_mb,
               "-m", "0",
               "-O", "metadata_csum,64bit",
               "-E", "lazy_itable_init=1,lazy_journal_init=1",
               out, "%dM" % a.size_mb]
        try:
            run(cmd)
        except FileNotFoundError:
            print("mke2fs 不可用：无法在本机生成 ext4。替代方案见 docs/android/"
                  "L4B-STATUS.md §44（复用现有 ext4 镜像重组/ Python 最小 ext4）。",
                  file=sys.stderr)
            return 3
    else:
        run(["mkfs.f2fs", "-q", "-f", "-l", a.label, out, str(a.size_mb)])

    # ---- 3) 确定性：归零 superblock 时间戳 ----
    dbg(out, a.debugfs, [
        "set_super_value mkfs_time 0",
        "set_super_value lastcheck 0",
        "set_super_value mtime 0",
        "set_super_value wtime 0",
        "set_super_value hash_seed %s" % a.uuid,
    ])

    # ---- 4) SELinux xattr（根 inode + 可选种子目录） ----
    xattrs = [("<2>", a.root_context)]
    if a.seed_dirs:
        dcmds = []
        for d in SEED_DIRS:
            dcmds.append("mkdir /%s" % d)
        dbg(out, a.debugfs, dcmds)
        for d in SEED_DIRS:
            xattrs.append(("/" + d, MEDIA_CTX))
    for path, ctx in xattrs:
        dbg(out, a.debugfs,
            ["ea_set %s security.selinux %s" % (path, ctx)])

    # ---- 5) 超块时间戳归一化（可重放的关键） ----
    n_ino = zero_inode_times(out, a.debugfs)
    print("归零 inode 时间戳: %d 个（root/lost+found/media[/0]）" % n_ino)
    n_sb = normalize_superblocks(out, a.size_mb)
    print("归一化超级块: %d 个（主 + 备份）" % n_sb)

    allocated = os.stat(out).st_blocks * 512
    h = hashlib.sha256()
    with open(out, "rb") as f:
        for chunk in iter(lambda: f.read(8 << 20), b""):
            h.update(chunk)
    digest = h.hexdigest()
    print("userdata 镜像: %s" % a.o)
    print("  表观大小: %d bytes (%.2f GiB)" % (apparent, apparent / (1 << 30)))
    print("  实占块数: %d bytes (%.1f MiB, 稀疏率 %.2f%%)"
          % (allocated, allocated / (1 << 20), 100.0 * allocated / apparent))
    print("  sha256: %s" % digest)
    print("  根上下文: %s" % a.root_context)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
