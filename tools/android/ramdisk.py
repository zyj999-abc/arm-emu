#!/usr/bin/env python3
"""ramdisk.py — Android initramfs（gzip / lz4-legacy / plain cpio）解码与打包

用途（波11 L4b）：把 emulator/GSI 素材里的 Android ramdisk 转成
arm-emu 可直接装载的 initramfs，并保证 vendor||generic 拼接语义。

格式事实：
  - Android ramdisk 常见三种封装：gzip（1f 8b）、LZ4 frame（04 22 4d 18）、
    LZ4 legacy（02 21 4c 18，magic LE 0x184C2102，lz4 -l 产物）。
  - 内核 initramfs 解压由 CONFIG_RD_GZIP/LZ4 决定；GKI 默认含 GZIP+LBZIP2+XZ...
    为稳妥，本模块统一把 ramdisk 规范成 gzip(cpí o newc)，装载前可用
    --raw 输出未压缩 cpio。
  - cpio newc: 110 字节 ASCII 头 + 名字 + pad4 + 数据 + pad4；结尾 TRAILER!!!。
"""
from __future__ import annotations

import argparse
import gzip
import io
import os
import struct
import sys

LZ4_LEGACY_MAGIC = b"\x02\x21\x4c\x18"
LZ4_FRAME_MAGIC = b"\x04\x22\x4d\x18"
GZIP_MAGIC = b"\x1f\x8b"

CPIO_NEWC = b"070701"
CPIO_NEWC_CRC = b"070702"
TRAILER = b"TRAILER!!!"


class RamdiskError(Exception):
    pass


def _hex32(v: int) -> bytes:
    return ("%08x" % (v & 0xFFFFFFFF)).encode()


def _lz4_block_decode(src: bytes, out_hint: int) -> bytes:
    """标准 LZ4 block 解压（不含 frame 头）。"""
    p = 0
    dst = bytearray()
    n = len(src)
    while p < n:
        token = src[p]
        p += 1
        lit = token >> 4
        if lit == 15:
            while True:
                if p >= n:
                    raise RamdiskError("lz4 literal 长度截断")
                b = src[p]
                p += 1
                lit += b
                if b != 255:
                    break
        if p + lit > n:
            raise RamdiskError("lz4 literal 数据截断")
        dst += src[p:p + lit]
        p += lit
        if p >= n:
            break
        if p + 2 > n:
            raise RamdiskError("lz4 offset 截断")
        offset = src[p] | (src[p + 1] << 8)
        p += 2
        if offset == 0 or offset > len(dst):
            raise RamdiskError("lz4 非法 offset=%d (dst=%d)" % (offset, len(dst)))
        ml = token & 0xF
        if ml == 15:
            while True:
                if p >= n:
                    raise RamdiskError("lz4 matchlen 截断")
                b = src[p]
                p += 1
                ml += b
                if b != 255:
                    break
        ml += 4
        start = len(dst) - offset
        for i in range(ml):
            dst.append(dst[start + i])
    return bytes(dst[:out_hint]) if out_hint else bytes(dst)


def lz4_legacy_decompress(data: bytes) -> bytes:
    """LZ4 legacy frame 解码（lz4 -l / Android ramdisk 常用）。

    帧布局（实测 emulator ramdisk.img）：
      magic(4)=0x184C2102 | comp_size(le32) | LZ4 block(comp_size)
    文件可由多个帧顺序拼接（每帧解出一个 cpio）；block 独立、无 uncompressed size。
    """
    if not data.startswith(LZ4_LEGACY_MAGIC):
        raise RamdiskError("非 LZ4 legacy 数据")
    out = bytearray()
    pos = 0
    n = len(data)
    while pos < n:
        if data[pos:pos + 4] == LZ4_LEGACY_MAGIC:
            if pos + 8 > n:
                break
            comp_sz = struct.unpack_from("<I", data, pos + 4)[0]
            pos += 8
            block = data[pos:pos + comp_sz]
            if len(block) != comp_sz:
                raise RamdiskError("LZ4 legacy 帧截断: 期望 %d 实得 %d" % (comp_sz, len(block)))
            out += _lz4_block_decode(block, 0)
            pos += comp_sz
        else:
            # 容错：非 magic 前缀（部分工具直接裸 LZ4 block），尝试按单块解
            block = data[pos:]
            try:
                out += _lz4_block_decode(block, 0)
            except RamdiskError:
                break
            break
    return bytes(out)


def decompress(data: bytes) -> bytes:
    """按 magic 自动解压 ramdisk/initramfs；无法识别时原样返回。"""
    if data.startswith(GZIP_MAGIC):
        return gzip.decompress(data)
    if data.startswith(LZ4_LEGACY_MAGIC):
        return lz4_legacy_decompress(data)
    if data.startswith(LZ4_FRAME_MAGIC):
        raise RamdiskError("LZ4 frame（非 legacy）需要 lz4 库；本机无该二进制")
    return data


def is_cpio(data: bytes) -> bool:
    return data[:6] in (CPIO_NEWC, CPIO_NEWC_CRC)


def cpio_parse(data: bytes):
    """解析 cpio newc，yield (name, mode, data)。"""
    off = 0
    while off + 110 <= len(data):
        hdr = data[off:off + 110]
        if hdr[:6] not in (CPIO_NEWC, CPIO_NEWC_CRC):
            raise RamdiskError("cpio 头 magic 错: %r @%d" % (hdr[:6], off))
        fields = [int(hdr[6 + i * 8:14 + i * 8], 16) for i in range(13)]
        ino, mode, uid, gid, nlink, mtime, filesize = fields[:7]
        namesize = fields[11]
        name = data[off + 110:off + 110 + namesize - 1].decode("latin1")
        off += 110 + namesize
        off = (off + 3) & ~3
        payload = data[off:off + filesize]
        off += filesize
        off = (off + 3) & ~3
        if name == "TRAILER!!!":
            break
        yield name, mode, payload


def _cpio_add(buf: bytearray, name: str, mode: int, payload: bytes) -> None:
    nb = name.encode("latin1") + b"\0"
    hdr = (CPIO_NEWC + b"".join(_hex32(x) for x in (
        0, mode, 0, 0, 1, 0, len(payload), 0, 0, 0, 0, len(nb), 0)))
    buf.extend(hdr)
    buf.extend(nb)
    # newc 对齐基准是「头(110)+名字」的结束位置，必须补到 4B 边界；
    # 旧实现只按 len(nb) 取模（漏掉 110），name 长非 4 倍数时后续头全部错位。
    buf.extend(b"\0" * ((-(110 + len(nb))) % 4))
    buf.extend(payload)
    buf.extend(b"\0" * ((-len(payload)) % 4))


def cpio_pack(entries) -> bytes:
    """把 (name, mode, payload) 列表打成 cpio newc。"""
    buf = bytearray()
    for name, mode, payload in entries:
        _cpio_add(buf, name, mode, payload)
    _cpio_add(buf, "TRAILER!!!", 0, b"")
    buf.extend(b"\0" * ((-len(buf)) % 1024))
    return bytes(buf)


def cpio_flatten(dec: bytes, extra_entries=()) -> bytes:
    """把可能含多段/夹带原始填充的 initramfs 规范化为单一 cpio 归档。

    原样拷贝已解析条目的字节切片（保留设备节点等 rdev 语义与顺序），
    再追加 extra_entries，最后写一个 TRAILER。用于向既有 ramdisk 注入文件
    而不经「解包→目录重建」（后者会把字符设备写成普通文件）。"""
    slices = []
    off = 0
    n = len(dec)
    while off + 110 <= n:
        if dec[off:off + 6] not in (CPIO_NEWC, CPIO_NEWC_CRC):
            nxt = dec.find(CPIO_NEWC, off)
            if nxt < 0:
                break
            off = nxt
            continue
        ns = int(dec[off + 6 + 8 * 11:off + 6 + 8 * 12], 16)
        fs = int(dec[off + 6 + 8 * 6:off + 6 + 8 * 7], 16)
        hdr = (110 + ns + 3) & ~3
        end = off + hdr + ((fs + 3) & ~3)
        name = dec[off + 110:off + 110 + max(ns - 1, 0)].decode("latin1")
        if name != "TRAILER!!!":
            slices.append(dec[off:end])
        off = end
    buf = bytearray(b"".join(slices))
    for ent in extra_entries:
        _cpio_add(buf, ent[0], ent[1], ent[2])
    _cpio_add(buf, "TRAILER!!!", 0, b"")
    buf.extend(b"\0" * ((-len(buf)) % 1024))
    return bytes(buf)


def cpio_to_dir(data: bytes, outdir: str) -> int:
    os.makedirs(outdir, exist_ok=True)
    n = 0
    for name, mode, payload in cpio_parse(data):
        path = os.path.normpath(os.path.join(outdir, name))
        if name.startswith("/"):
            path = os.path.join(outdir, name.lstrip("/"))
        if name.endswith("/") or (mode & 0o170000) == 0o040000:
            os.makedirs(path, exist_ok=True)
            continue
        os.makedirs(os.path.dirname(path) or outdir, exist_ok=True)
        with open(path, "wb") as f:
            f.write(payload)
        os.chmod(path, mode & 0o7777)
        n += 1
    return n


def dir_to_cpio(root: str):
    """递归生成 cpio 条目（保持相对路径，根为 . 前缀）。"""
    entries = []
    for dirpath, dirnames, filenames in os.walk(root):
        rel = os.path.relpath(dirpath, root)
        rel = "" if rel == "." else rel
        for d in sorted(dirnames):
            name = (rel + "/" + d).lstrip("./") + "/"
            entries.append((name, 0o040755, b""))
        for fn in sorted(filenames):
            full = os.path.join(dirpath, fn)
            name = (rel + "/" + fn).lstrip("./")
            try:
                mode = os.stat(full).st_mode & 0o7777
            except OSError:
                mode = 0o100644
            with open(full, "rb") as f:
                entries.append((name, mode, f.read()))
    return entries


def main(argv=None):
    ap = argparse.ArgumentParser(description="Android ramdisk/initramfs 工具")
    sub = ap.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("detect", help="识别封装格式")
    s.add_argument("path")

    s = sub.add_parser("unpack", help="解出 cpio 到目录")
    s.add_argument("path")
    s.add_argument("-o", "--out", default="build/ramdisk-root")

    s = sub.add_parser("pack", help="从目录打 cpio（可 gzip）")
    s.add_argument("root")
    s.add_argument("-o", required=True)
    s.add_argument("--gzip", action="store_true")

    s = sub.add_parser("repack", help="解压→重封（默认 gzip cpio）")
    s.add_argument("path")
    s.add_argument("-o", required=True)
    s.add_argument("--raw", action="store_true", help="不压缩，直接 cpio")

    args = ap.parse_args(argv)
    with open(args.path, "rb") as f:
        data = f.read()

    if args.cmd == "detect":
        dec = decompress(data)
        print("outer:", "gzip" if data.startswith(GZIP_MAGIC) else
              "lz4-legacy" if data.startswith(LZ4_LEGACY_MAGIC) else
              "lz4-frame" if data.startswith(LZ4_FRAME_MAGIC) else "plain")
        print("inner:", "cpio-newc" if is_cpio(dec) else "unknown (%d bytes)" % len(dec))
        return 0
    if args.cmd == "unpack":
        dec = decompress(data)
        if not is_cpio(dec):
            raise SystemExit("内层不是 cpio newc")
        n = cpio_to_dir(dec, args.out)
        print("解出 %d 个文件到 %s" % (n, args.out))
        return 0
    if args.cmd == "pack":
        blob = cpio_pack(dir_to_cpio(args.root))
        if args.gzip:
            blob = gzip.compress(blob, mtime=0)
        open(args.o, "wb").write(blob)
        print("wrote %s (%d bytes)" % (args.o, len(blob)))
        return 0
    if args.cmd == "repack":
        dec = decompress(data)
        blob = dec if args.raw else gzip.compress(dec, mtime=0)
        open(args.o, "wb").write(blob)
        print("wrote %s (%d bytes)" % (args.o, len(blob)))
        return 0
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
