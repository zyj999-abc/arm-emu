#!/usr/bin/env python3
"""bootimg.py — Android boot/vendor_boot/init_boot 镜像打包、解包与校验

依据（一手结构定义）：
  - AOSP bootimg.h（v0..v4 / vendor_boot v3,v4 / vendor_ramdisk_table_entry_v4），
    参考副本见 build/assets/mkbootimg.h.ref（来自 osm0sis/mkbootimg，AOSP 同源）。
  - Linux v6.1 include/linux/bootconfig.h：footer = magic"#BOOTCONFIG\n"(12B)
    + size(le32) + checksum(le32)；checksum = bootconfig 文本逐字节求和（u32），
    在 padding 之前计算；size 含 padding。
  - source.android.com boot image header / vendor boot partitions / generic boot。

设计约束（arm-emu 波11）：
  - 纯 Python3 标准库，无外部依赖；
  - pack/unpack/info 幂等可自检（selftest 双向）；
  - 只做结构解析与拼装，不做 AVB 验签（模拟器 bootloader 不验证）。

镜像布局（本模块实现）：
  boot v3/v4:      [header 4096][kernel][ramdisk][signature(v4)]
  init_boot v4:    [header 4096][ramdisk]         （kernel_size=0）
  vendor_boot v3:  [header page][vendor_ramdisk][dtb]
  vendor_boot v4:  [header page][vendor_ramdisk][dtb][vnd ramdisk table][bootconfig]

bootconfig 装载语义（generic boot 文档）：
  initramfs = vendor_ramdisk || generic_ramdisk（直接拼接、不得页对齐留缝）
  然后追加 bootconfig 文本 + footer（padding 到 4 字节）。
"""
from __future__ import annotations

import argparse
import os
import struct
import sys
from dataclasses import dataclass, field
from typing import List, Optional, Tuple

BOOT_MAGIC = b"ANDROID!"
VENDOR_BOOT_MAGIC = b"VNDRBOOT"

BOOT_ARGS_SIZE = 512
BOOT_EXTRA_ARGS_SIZE = 1024
BOOT_NAME_SIZE = 16
VENDOR_BOOT_ARGS_SIZE = 2048
VENDOR_RAMDISK_NAME_SIZE = 32
VENDOR_RAMDISK_TABLE_ENTRY_BOARD_ID_SIZE = 16

VENDOR_RAMDISK_TYPE_NONE = 0
VENDOR_RAMDISK_TYPE_PLATFORM = 1
VENDOR_RAMDISK_TYPE_RECOVERY = 2
VENDOR_RAMDISK_TYPE_DLKM = 3

BOOTCONFIG_MAGIC = b"#BOOTCONFIG\n"
BOOTCONFIG_MAGIC_LEN = 12
BOOTCONFIG_ALIGN = 4
BOOTCONFIG_FOOTER_SIZE = BOOTCONFIG_MAGIC_LEN + 8  # magic + size + checksum

# 结构体大小（packed，与 C sizeof 一致）
BOOT_HDR_V3_SIZE = 1580
BOOT_HDR_V4_SIZE = 1584
INIT_BOOT_HDR_V4_SIZE = 1584
VENDOR_BOOT_HDR_V3_SIZE = 2112
VENDOR_BOOT_HDR_V4_SIZE = 2128
VENDOR_RAMDISK_TABLE_ENTRY_SIZE = 4 + 4 + 4 + VENDOR_RAMDISK_NAME_SIZE + 4 * VENDOR_RAMDISK_TABLE_ENTRY_BOARD_ID_SIZE  # 108


class BootImgError(Exception):
    pass


def _u32(b: bytes, off: int) -> int:
    return struct.unpack_from("<I", b, off)[0]


def _u64(b: bytes, off: int) -> int:
    return struct.unpack_from("<Q", b, off)[0]


def _align(n: int, a: int) -> int:
    return (n + a - 1) // a * a


def _pad(data: bytes, align: int, fill: bytes = b"\0") -> bytes:
    pad = (-len(data)) % align
    return data + fill * pad if pad else data


# ----------------------------------------------------------------------------
# 解析
# ----------------------------------------------------------------------------
@dataclass
class BootImage:
    kind: str                       # "boot" | "vendor_boot" | "init_boot"
    version: int                    # header version
    page_size: int                  # 段对齐粒度
    kernel_off: int = 0
    kernel_size: int = 0
    ramdisk_off: int = 0
    ramdisk_size: int = 0
    dtb_off: int = 0
    dtb_size: int = 0
    dtbo_off: int = 0               # recovery dtbo（仅 v1/v2 boot）
    dtbo_size: int = 0
    second_off: int = 0             # second stage（仅 v0..v2 boot）
    second_size: int = 0
    signature_off: int = 0          # v4 boot signature
    signature_size: int = 0
    bootconfig_off: int = 0         # vendor_boot v4 原始文本
    bootconfig_size: int = 0
    cmdline: str = ""
    name: str = ""
    os_version: int = 0
    header_size: int = 0
    kernel_addr: int = 0
    ramdisk_addr: int = 0
    tags_addr: int = 0
    dtb_addr: int = 0
    raw_header: bytes = b""
    extra: dict = field(default_factory=dict)

    def slices(self) -> dict:
        """返回各段 (off, size) 便于 unpack。"""
        out = {}
        for key in ("kernel", "ramdisk", "dtb", "dtbo", "second",
                    "signature", "bootconfig"):
            sz = getattr(self, key + "_size")
            if sz:
                out[key] = (getattr(self, key + "_off"), sz)
        return out


def parse_boot(data: bytes) -> BootImage:
    """解析 boot.img / init_boot.img（magic ANDROID!）。"""
    if len(data) < 8 or data[:8] != BOOT_MAGIC:
        raise BootImgError("不是 boot 镜像（缺 ANDROID! magic）")

    # v3/v4 与 v0..v2 的判别：两者在 0x28 处都是 header_version 字段。
    # v3/v4 只可能是 3/4；v0..v2 是 0/1/2，且 cmdline 起点不同。
    ver = _u32(data, 0x28)
    if ver in (3, 4) and len(data) >= 0x630:
        return _parse_boot_v3v4(data, ver)

    page_size = _u32(data, 0x24) or 4096
    hdr = BootImage(kind="boot", version=ver, page_size=page_size,
                    header_size=_u32(data, 0x24))
    hdr.kernel_size = _u32(data, 0x08)
    hdr.kernel_addr = _u32(data, 0x0C)
    hdr.ramdisk_size = _u32(data, 0x10)
    hdr.ramdisk_addr = _u32(data, 0x14)
    hdr.second_size = _u32(data, 0x18)
    hdr.tags_addr = _u32(data, 0x20)
    hdr.os_version = _u32(data, 0x28)
    hdr.name = data[0x2C:0x2C + BOOT_NAME_SIZE].split(b"\0")[0].decode("latin1")
    hdr.cmdline = data[0x3C:0x3C + BOOT_ARGS_SIZE].split(b"\0")[0].decode("latin1")
    off = _align(page_size, page_size)  # header 占一整页
    hdr.kernel_off = off
    off = _align(off + hdr.kernel_size, page_size)
    hdr.ramdisk_off = off
    off = _align(off + hdr.ramdisk_size, page_size)
    hdr.second_off = off
    off = _align(off + hdr.second_size, page_size)
    if ver >= 1 and len(data) >= 0x66C:
        hdr.dtbo_size = _u32(data, 0x65C)
        hdr.extra["recovery_dtbo_offset"] = _u64(data, 0x660)
        hdr.header_size = _u32(data, 0x668)
        if hdr.dtbo_size:
            hdr.dtbo_off = off
            off = _align(off + hdr.dtbo_size, page_size)
    if ver >= 2 and len(data) >= 0x678:
        hdr.dtb_size = _u32(data, 0x66C)
        hdr.dtb_addr = _u64(data, 0x670)
        hdr.dtb_off = off
    hdr.raw_header = data[:min(len(data), 4096)]
    return hdr


def _parse_boot_v3v4(data: bytes, ver: int) -> BootImage:
    hdr = BootImage(kind="boot", version=ver, page_size=4096)
    hdr.kernel_size = _u32(data, 0x08)
    hdr.ramdisk_size = _u32(data, 0x0C)
    hdr.os_version = _u32(data, 0x10)
    hdr.header_size = _u32(data, 0x14)
    hdr.cmdline = data[0x2C:0x2C + BOOT_ARGS_SIZE + BOOT_EXTRA_ARGS_SIZE].split(b"\0")[0].decode("latin1")
    if ver == 4:
        hdr.signature_size = _u32(data, 0x62C)
    off = 4096
    hdr.kernel_off = off
    off = _align(off + hdr.kernel_size, 4096)
    hdr.ramdisk_off = off
    off = _align(off + hdr.ramdisk_size, 4096)
    if ver == 4 and hdr.signature_size:
        hdr.signature_off = off
    hdr.raw_header = data[:4096]
    return hdr


def parse_vendor_boot(data: bytes) -> BootImage:
    """解析 vendor_boot.img（magic VNDRBOOT）。"""
    if len(data) < 8 or data[:8] != VENDOR_BOOT_MAGIC:
        raise BootImgError("不是 vendor_boot 镜像（缺 VNDRBOOT magic）")
    ver = _u32(data, 0x08)
    if ver not in (3, 4):
        raise BootImgError("不支持的 vendor_boot header version=%d" % ver)
    page_size = _u32(data, 0x0C) or 4096
    hdr = BootImage(kind="vendor_boot", version=ver, page_size=page_size)
    hdr.kernel_addr = _u32(data, 0x10)
    hdr.ramdisk_addr = _u32(data, 0x14)
    hdr.ramdisk_size = _u32(data, 0x18)          # vendor_ramdisk_size
    hdr.cmdline = data[0x1C:0x1C + VENDOR_BOOT_ARGS_SIZE].split(b"\0")[0].decode("latin1")
    hdr.tags_addr = _u32(data, 0x81C)
    hdr.name = data[0x820:0x820 + BOOT_NAME_SIZE].split(b"\0")[0].decode("latin1")
    hdr.header_size = _u32(data, 0x830)
    hdr.dtb_size = _u32(data, 0x834)
    hdr.dtb_addr = _u64(data, 0x838)

    hdr_space = _align(VENDOR_BOOT_HDR_V3_SIZE if ver == 3 else VENDOR_BOOT_HDR_V4_SIZE, page_size)
    hdr.ramdisk_off = hdr_space
    off = _align(hdr_space + hdr.ramdisk_size, page_size)
    hdr.dtb_off = off
    off = _align(off + hdr.dtb_size, page_size)
    if ver == 4:
        hdr.extra["vendor_ramdisk_table_size"] = _u32(data, 0x840)
        hdr.extra["vendor_ramdisk_table_entry_num"] = _u32(data, 0x844)
        hdr.extra["vendor_ramdisk_table_entry_size"] = _u32(data, 0x848)
        hdr.bootconfig_size = _u32(data, 0x84C)
        tbl_sz = hdr.extra["vendor_ramdisk_table_size"]
        hdr.extra["vendor_ramdisk_table_off"] = off
        off = _align(off + tbl_sz, page_size)
        hdr.bootconfig_off = off
    hdr.raw_header = data[:min(len(data), hdr_space)]
    return hdr


def parse_init_boot(data: bytes) -> BootImage:
    """解析 init_boot.img（Android 13+，header 复用 boot v4 布局）。"""
    img = parse_boot(data)
    if img.version != 4:
        raise BootImgError("init_boot 只支持 header v4（实际 %d）" % img.version)
    img.kind = "init_boot"
    return img


def parse_any(data: bytes) -> BootImage:
    if len(data) >= 8 and data[:8] == VENDOR_BOOT_MAGIC:
        return parse_vendor_boot(data)
    return parse_boot(data)


# ----------------------------------------------------------------------------
# bootconfig
# ----------------------------------------------------------------------------
def bootconfig_checksum(text: bytes) -> int:
    """Linux include/linux/bootconfig.h xbc_calc_checksum：逐字节求和（u32）。"""
    return sum(text) & 0xFFFFFFFF


def make_bootconfig_footer(text: bytes, padded_size: int) -> bytes:
    """构造 footer：size（含 padding）+ checksum（对 text 求和）+ magic。"""
    csum = bootconfig_checksum(text)
    return struct.pack("<II", padded_size & 0xFFFFFFFF, csum) + BOOTCONFIG_MAGIC


def append_bootconfig(initramfs: bytes, bootconfig_text: bytes) -> bytes:
    """把 bootconfig 追加到 initramfs（generic boot 协议）。

    布局: [initramfs][bootconfig text][padding][size le32][checksum le32][magic]
    padding 使总长对齐到 4 字节；checksum 仅对 text（含结尾 NUL）求和。
    """
    if not bootconfig_text.endswith(b"\0"):
        bootconfig_text += b"\0"
    base = len(initramfs) + len(bootconfig_text)
    total = base + BOOTCONFIG_FOOTER_SIZE
    pad = (-total) % BOOTCONFIG_ALIGN
    size = len(bootconfig_text) + pad
    return initramfs + bootconfig_text + b"\0" * pad + make_bootconfig_footer(bootconfig_text, size)


def split_bootconfig(initramfs: bytes) -> Tuple[bytes, bytes]:
    """从末尾解析 bootconfig，返回 (去掉 bootconfig 的 initramfs, bootconfig text)。

    找不到有效 trailer 时返回 (原数据, b"")。
    """
    if len(initramfs) < BOOTCONFIG_FOOTER_SIZE:
        return initramfs, b""
    foot = initramfs[-BOOTCONFIG_FOOTER_SIZE:]
    if foot[BOOTCONFIG_FOOTER_SIZE - BOOTCONFIG_MAGIC_LEN:] != BOOTCONFIG_MAGIC:
        return initramfs, b""
    size, csum = struct.unpack_from("<II", foot, 0)
    start = len(initramfs) - BOOTCONFIG_FOOTER_SIZE - size
    if start < 0:
        return initramfs, b""
    text = initramfs[start:start + size]
    nul = text.find(b"\0")
    if nul >= 0:
        text = text[:nul + 1]
    if bootconfig_checksum(text) != csum:
        return initramfs, b""
    return initramfs[:start], text.rstrip(b"\0")


def parse_bootconfig(text: bytes) -> dict:
    """极简 bootconfig 文本解析（key = value / key { ... }），用于 info/校验。"""
    root: dict = {}
    stack = [root]
    for raw in text.split(b"\n"):
        line = raw.strip()
        if not line:
            continue
        if line == b"}":
            if len(stack) > 1:
                stack.pop()
            continue
        if line.endswith(b"{"):
            key = line[:-1].strip().decode("latin1")
            node: dict = {}
            stack[-1][key] = node
            stack.append(node)
            continue
        if b"=" in line:
            k, v = line.split(b"=", 1)
            stack[-1][k.strip().decode("latin1")] = v.strip().decode("latin1")
    return root


# ----------------------------------------------------------------------------
# 打包
# ----------------------------------------------------------------------------
def _pack_header(magic: bytes, fields: List[Tuple[int, bytes]], total: int) -> bytes:
    buf = bytearray(total)
    buf[:len(magic)] = magic
    for off, val in fields:
        buf[off:off + len(val)] = val
    return bytes(buf)


def pack_boot_v4(kernel: bytes, ramdisk: Optional[bytes], cmdline: str = "",
                 os_version: int = 0, page_size: int = 4096,
                 signature: bytes = b"") -> bytes:
    """打包 boot.img v4。ramdisk=None 表示 GKI boot（内核 only）。"""
    ramdisk = ramdisk or b""
    hdr = _pack_header(
        BOOT_MAGIC,
        [(0x08, struct.pack("<I", len(kernel))),
         (0x0C, struct.pack("<I", len(ramdisk))),
         (0x10, struct.pack("<I", os_version)),
         (0x14, struct.pack("<I", BOOT_HDR_V4_SIZE)),
         (0x28, struct.pack("<I", 4)),
         (0x62C, struct.pack("<I", len(signature)))],
        4096)
    cb = cmdline.encode()[:BOOT_ARGS_SIZE + BOOT_EXTRA_ARGS_SIZE - 1] + b"\0"
    hdr = hdr[:0x2C] + cb + hdr[0x2C + len(cb):]
    out = bytearray(hdr)
    out += kernel
    out = bytearray(_pad(bytes(out), page_size))
    if ramdisk:
        out += ramdisk
        out = bytearray(_pad(bytes(out), page_size))
    if signature:
        out += signature
        out = bytearray(_pad(bytes(out), page_size))
    return bytes(out)


def pack_init_boot_v4(ramdisk: bytes, cmdline: str = "", page_size: int = 4096) -> bytes:
    """打包 init_boot.img v4（generic ramdisk；kernel_size=0）。"""
    hdr = _pack_header(
        BOOT_MAGIC,
        [(0x08, struct.pack("<I", 0)),
         (0x0C, struct.pack("<I", len(ramdisk))),
         (0x10, struct.pack("<I", 0)),
         (0x14, struct.pack("<I", INIT_BOOT_HDR_V4_SIZE)),
         (0x28, struct.pack("<I", 4)),
         (0x62C, struct.pack("<I", 0))],
        4096)
    cb = cmdline.encode()[:BOOT_ARGS_SIZE + BOOT_EXTRA_ARGS_SIZE - 1] + b"\0"
    hdr = hdr[:0x2C] + cb + hdr[0x2C + len(cb):]
    out = bytearray(hdr)
    out += ramdisk
    return bytes(_pad(bytes(out), page_size))


@dataclass
class VendorRamdisk:
    rtype: int
    name: str
    data: bytes
    board_id: bytes = b""       # 16 × u32 LE


def pack_vendor_boot_v4(ramdisks: List[VendorRamdisk], dtb: bytes,
                        bootconfig: bytes = b"", page_size: int = 4096,
                        kernel_addr: int = 0, ramdisk_addr: int = 0,
                        dtb_addr: int = 0, tags_addr: int = 0,
                        cmdline: str = "", name: str = "") -> bytes:
    """打包 vendor_boot.img v4（多 vendor ramdisk + dtb + table + bootconfig）。"""
    hdr_space = _align(VENDOR_BOOT_HDR_V4_SIZE, page_size)
    entries = b""
    section = bytearray()
    for rd in ramdisks:
        off = len(section)
        section += rd.data
        # 多 vendor ramdisk 直接顺序拼接（表内自带偏移，不插页对齐空隙；
        # 与 Magisk/AOSP 打包器一致，避免内核 cpio 解包遇到 padding 垃圾）
        bid = rd.board_id[:4 * VENDOR_RAMDISK_TABLE_ENTRY_BOARD_ID_SIZE]
        bid = bid + b"\0" * (4 * VENDOR_RAMDISK_TABLE_ENTRY_BOARD_ID_SIZE - len(bid))
        nm = rd.name.encode()[:VENDOR_RAMDISK_NAME_SIZE - 1] + b"\0"
        nm = nm + b"\0" * (VENDOR_RAMDISK_NAME_SIZE - len(nm))
        entries += struct.pack("<III", len(rd.data), off, rd.rtype) + nm + bid
    section = bytes(section)
    table = entries
    hdr = _pack_header(
        VENDOR_BOOT_MAGIC,
        [(0x08, struct.pack("<I", 4)),
         (0x0C, struct.pack("<I", page_size)),
         (0x10, struct.pack("<I", kernel_addr)),
         (0x14, struct.pack("<I", ramdisk_addr)),
         (0x18, struct.pack("<I", len(section))),
         (0x81C, struct.pack("<I", tags_addr)),
         (0x830, struct.pack("<I", VENDOR_BOOT_HDR_V4_SIZE)),
         (0x834, struct.pack("<I", len(dtb))),
         (0x838, struct.pack("<Q", dtb_addr)),
         (0x840, struct.pack("<I", len(table))),
         (0x844, struct.pack("<I", len(ramdisks))),
         (0x848, struct.pack("<I", VENDOR_RAMDISK_TABLE_ENTRY_SIZE)),
         (0x84C, struct.pack("<I", len(bootconfig)))],
        hdr_space)
    vc = cmdline.encode()[:VENDOR_BOOT_ARGS_SIZE - 1] + b"\0"
    hdr = hdr[:0x1C] + vc + hdr[0x1C + len(vc):]
    nm = name.encode()[:BOOT_NAME_SIZE - 1] + b"\0"
    hdr = hdr[:0x820] + nm + hdr[0x820 + len(nm):]

    out = bytearray(hdr)
    out += section
    out = bytearray(_pad(bytes(out), page_size))
    out += dtb
    out = bytearray(_pad(bytes(out), page_size))
    out += table
    out = bytearray(_pad(bytes(out), page_size))
    out += bootconfig
    out = bytearray(_pad(bytes(out), page_size))
    return bytes(out)


# ----------------------------------------------------------------------------
# 组装/装载辅助
# ----------------------------------------------------------------------------
def compose_android_ramdisk(vendor_data: bytes, vendor_img: Optional[BootImage],
                            generic_data: bytes, generic_img: Optional[BootImage],
                            with_bootconfig: bool = True) -> bytes:
    """按 generic boot 协议合并 vendor ramdisk + generic ramdisk + bootconfig。

    vendor ramdisk 段整体拼接（多 ramdisk 顺序保留），generic ramdisk 紧随其后
    （不得页对齐插入空隙）；bootconfig 取自 vendor_boot v4 的原始文本段，
    追加时补 padding + footer。
    """
    out = bytearray()
    if vendor_img is not None and vendor_img.ramdisk_size:
        out += vendor_data[vendor_img.ramdisk_off:vendor_img.ramdisk_off + vendor_img.ramdisk_size]
    if generic_img is not None and generic_img.ramdisk_size:
        out += generic_data[generic_img.ramdisk_off:generic_img.ramdisk_off + generic_img.ramdisk_size]
    bc = b""
    if vendor_img is not None and vendor_img.bootconfig_size:
        bc = vendor_data[vendor_img.bootconfig_off:vendor_img.bootconfig_off + vendor_img.bootconfig_size]
    if with_bootconfig and bc:
        return append_bootconfig(bytes(out), bc)
    return bytes(out)


# ----------------------------------------------------------------------------
# CLI
# ----------------------------------------------------------------------------
def _read(path: str) -> bytes:
    with open(path, "rb") as f:
        return f.read()


def cmd_info(args):
    for path in args.images:
        data = _read(path)
        try:
            img = parse_any(data)
        except BootImgError as e:
            print("%s: ERROR %s" % (path, e))
            continue
        print("== %s ==" % path)
        for k in ("kind", "version", "page_size", "header_size", "os_version",
                  "kernel_size", "ramdisk_size", "dtb_size", "dtbo_size",
                  "second_size", "signature_size", "bootconfig_size",
                  "kernel_addr", "ramdisk_addr", "tags_addr", "dtb_addr"):
            v = getattr(img, k, None)
            if v not in (None, 0):
                print("  %-16s %s" % (k, hex(v) if isinstance(v, int) else v))
        if img.name:
            print("  name            %s" % img.name)
        if img.cmdline:
            print("  cmdline         %s" % img.cmdline)
        for k, v in img.extra.items():
            print("  %-16s %s" % (k, v))
        for seg, (off, sz) in img.slices().items():
            print("  seg %-11s off=0x%x size=%d" % (seg, off, sz))
    return 0


def cmd_unpack(args):
    data = _read(args.image)
    img = parse_any(data)
    os.makedirs(args.out, exist_ok=True)
    base = os.path.splitext(os.path.basename(args.image))[0]
    for seg, (off, sz) in img.slices().items():
        with open(os.path.join(args.out, "%s.%s" % (base, seg)), "wb") as f:
            f.write(data[off:off + sz])
        print("wrote %s.%s (%d bytes)" % (base, seg, sz))
    meta = ["kind=%s" % img.kind, "version=%d" % img.version,
            "page_size=%d" % img.page_size, "cmdline=%s" % img.cmdline]
    with open(os.path.join(args.out, "%s.info.txt" % base), "w") as f:
        f.write("\n".join(meta) + "\n")
    return 0


def cmd_selftest(_args):
    # 1) boot v4 往返
    k = bytes(range(256)) * 4
    r = b"RAMDISK" * 100
    img = pack_boot_v4(k, r, cmdline="console=ttyAMA0", os_version=0x1D0C0000)
    p = parse_boot(img)
    assert p.version == 4 and p.kernel_size == len(k) and p.ramdisk_size == len(r), p
    assert img[p.kernel_off:p.kernel_off + len(k)] == k
    assert img[p.ramdisk_off:p.ramdisk_off + len(r)] == r
    assert p.cmdline.startswith("console=ttyAMA0")
    print("boot v4 roundtrip OK (%d bytes)" % len(img))

    # 2) init_boot v4
    ib = pack_init_boot_v4(r)
    pi = parse_init_boot(ib)
    assert pi.version == 4 and pi.kernel_size == 0 and pi.ramdisk_size == len(r)
    print("init_boot v4 roundtrip OK")

    # 3) vendor_boot v4 多 ramdisk + dtb + table + bootconfig
    rds = [VendorRamdisk(VENDOR_RAMDISK_TYPE_PLATFORM, "platform", b"A" * 1000),
           VendorRamdisk(VENDOR_RAMDISK_TYPE_DLKM, "dlkm", b"B" * 2000)]
    vb = pack_vendor_boot_v4(rds, b"D" * 500, bootconfig=b"androidboot.x = 1\n", page_size=4096)
    pv = parse_vendor_boot(vb)
    assert pv.ramdisk_size == 3000, pv.ramdisk_size       # 段顺序拼接，不插页对齐空隙
    assert pv.dtb_size == 500
    assert pv.bootconfig_size == len(b"androidboot.x = 1\n")
    assert pv.extra["vendor_ramdisk_table_entry_num"] == 2
    assert vb[pv.ramdisk_off:pv.ramdisk_off + 1000] == b"A" * 1000
    assert vb[pv.ramdisk_off + 1000:pv.ramdisk_off + 1000 + 2000] == b"B" * 2000
    assert vb[pv.bootconfig_off:pv.bootconfig_off + pv.bootconfig_size] == b"androidboot.x = 1\n"
    print("vendor_boot v4 roundtrip OK (%d bytes)" % len(vb))

    # 4) bootconfig 追加/剥离
    initrd = b"0123474351043103"  # 任意 initramfs 字节
    bc = b"androidboot.hardware = armemu\nkernel.x = y\n"
    combined = append_bootconfig(initrd, bc)
    stripped, text = split_bootconfig(combined)
    assert stripped == initrd, (len(stripped), len(initrd))
    assert text == bc, text
    tree = parse_bootconfig(text)
    assert tree.get("androidboot.hardware") == "armemu", tree
    print("bootconfig append/split OK (combined %d bytes, checksum verified)" % len(combined))

    # 5) 组合 ramdisk 语义：vendor||generic，中间不得插页对齐空隙
    vdata = pack_vendor_boot_v4([VendorRamdisk(1, "p", b"V" * 100)], b"D" * 10)
    vi = parse_vendor_boot(vdata)
    gdata = pack_boot_v4(b"K" * 10, b"G" * 100)
    gi = parse_boot(gdata)
    composed = compose_android_ramdisk(vdata, vi, gdata, gi, with_bootconfig=False)
    assert composed == b"V" * 100 + b"G" * 100, len(composed)
    print("ramdisk concat semantics OK")

    print("SELFTEST PASS")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description="Android boot/vendor_boot/init_boot 工具链")
    sub = ap.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("info", help="解析并打印镜像头/段信息")
    s.add_argument("images", nargs="+")

    s = sub.add_parser("unpack", help="解出 kernel/ramdisk/dtb/bootconfig 等段")
    s.add_argument("image")
    s.add_argument("-o", "--out", default="build/bootimg-unpack")

    s = sub.add_parser("pack-boot", help="打包 boot.img v4")
    s.add_argument("--kernel", required=True)
    s.add_argument("--ramdisk", default=None)
    s.add_argument("--cmdline", default="")
    s.add_argument("-o", required=True)

    s = sub.add_parser("pack-init-boot", help="打包 init_boot.img v4")
    s.add_argument("--ramdisk", required=True)
    s.add_argument("--cmdline", default="")
    s.add_argument("-o", required=True)

    s = sub.add_parser("pack-vendor-boot", help="打包 vendor_boot.img v4")
    s.add_argument("--ramdisk", action="append", default=[], metavar="TYPE:NAME:FILE")
    s.add_argument("--dtb", default=None)
    s.add_argument("--bootconfig", default=None)
    s.add_argument("--page-size", type=int, default=4096)
    s.add_argument("--kernel-addr", type=lambda x: int(x, 0), default=0)
    s.add_argument("--ramdisk-addr", type=lambda x: int(x, 0), default=0)
    s.add_argument("--dtb-addr", type=lambda x: int(x, 0), default=0)
    s.add_argument("-o", required=True)

    s = sub.add_parser("bootconfig", help="向 initramfs 追加 bootconfig")
    s.add_argument("--text", "-t", help="bootconfig 文本文件")
    s.add_argument("initramfs")
    s.add_argument("-o", required=True)

    s = sub.add_parser("selftest", help="打包/解包/bootconfig 双向自检")

    args = ap.parse_args(argv)

    if args.cmd == "info":
        return cmd_info(args)
    if args.cmd == "unpack":
        return cmd_unpack(args)
    if args.cmd == "selftest":
        return cmd_selftest(args)
    if args.cmd == "pack-boot":
        blob = pack_boot_v4(_read(args.kernel),
                            _read(args.ramdisk) if args.ramdisk else None,
                            args.cmdline)
        open(args.o, "wb").write(blob)
        print("wrote %s (%d bytes)" % (args.o, len(blob)))
        return 0
    if args.cmd == "pack-init-boot":
        blob = pack_init_boot_v4(_read(args.ramdisk), args.cmdline)
        open(args.o, "wb").write(blob)
        print("wrote %s (%d bytes)" % (args.o, len(blob)))
        return 0
    if args.cmd == "pack-vendor-boot":
        rds = []
        for spec in args.ramdisk:
            t, n, f = spec.split(":", 2)
            rds.append(VendorRamdisk(int(t), n, _read(f)))
        blob = pack_vendor_boot_v4(rds, _read(args.dtb) if args.dtb else b"",
                                   _read(args.bootconfig) if args.bootconfig else b"",
                                   page_size=args.page_size, kernel_addr=args.kernel_addr,
                                   ramdisk_addr=args.ramdisk_addr, dtb_addr=args.dtb_addr)
        open(args.o, "wb").write(blob)
        print("wrote %s (%d bytes)" % (args.o, len(blob)))
        return 0
    if args.cmd == "bootconfig":
        text = _read(args.text) if args.text else sys.stdin.buffer.read()
        open(args.o, "wb").write(append_bootconfig(_read(args.initramfs), text))
        print("wrote %s" % args.o)
        return 0
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
