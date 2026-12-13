#!/usr/bin/env python3
"""linkbin.py — 极简 arm64 ELF64 -> 裸 Image 链接器（本项目自研工具链）

为什么存在：本机无 aarch64 链接器（无 ld.lld / cross-binutils）。
clang 集成汇编器可产出 ELF64 目标文件，节内分支已被就地解析，
剩余重定位仅 MOVW_UABS_G0_NC / MOVW_UABS_G1_NC（绝对地址分两段 movz/movk）。
本工具完成：节布局 + 重定位 + 输出裸二进制。

链接基址契约：boot.c 把 Image 装载在 ARMEMU_PHYS_BASE + Image 头 text_offset，
因此绝对符号（MOVW_UABS_G*）必须按同一地址链接。默认从 .text.boot 起始的
Image 头读取 text_offset（偏移 0x08），基址 = --phys-base + text_offset；
也可用 --base 显式覆盖。

用法: linkbin.py in.o out.bin [--phys-base 0x40000000] [--base 0x40080000]
"""
import argparse
import struct


def read_elf(data: bytes):
    assert data[:4] == b"\x7fELF" and data[4] == 2, "not ELF64"
    e_shoff, = struct.unpack_from("<Q", data, 0x28)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 0x3A)

    secs = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        name, typ, flags, addr, offset, size, link, info, align, entsz = struct.unpack_from(
            "<IIQQQQIIQQ", data, off)
        secs.append(dict(name_off=name, typ=typ, offset=offset, size=size,
                         link=link, entsz=entsz, idx=i))
    shstr = secs[e_shstrndx]

    def cstr(base: bytes, off: int) -> str:
        end = base.index(b"\0", off)
        return base[off:end].decode()

    for s in secs:
        s["name"] = cstr(data[shstr["offset"]:], s["name_off"])

    by_name = {s["name"]: s for s in secs}
    # 符号表（取第一个 SHT_SYMTAB=2）
    symtab = next(s for s in secs if s["typ"] == 2)
    strtab = secs[symtab["link"]]
    syms = []
    for i in range(symtab["size"] // 24):
        off = symtab["offset"] + i * 24
        st_name, st_info, st_other, st_shndx, st_value, st_size = struct.unpack_from(
            "<IBBHQQ", data, off)
        syms.append(dict(name=cstr(data[strtab["offset"]:], st_name),
                         shndx=st_shndx, value=st_value))
    return secs, by_name, syms, cstr


def apply_reloc(insn: int, rtype: int, val: int) -> int:
    if rtype == 264:                      # R_AARCH64_MOVW_UABS_G0_NC
        return (insn & ~(0xFFFF << 5)) | ((val & 0xFFFF) << 5)
    if rtype == 266:                      # R_AARCH64_MOVW_UABS_G1_NC
        return (insn & ~(0xFFFF << 5)) | (((val >> 16) & 0xFFFF) << 5)
    raise SystemExit(f"unsupported relocation type {rtype}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("obj")
    ap.add_argument("out")
    ap.add_argument("--base", type=lambda x: int(x, 0), default=None,
                    help="显式绝对链接基址；缺省 = --phys-base + Image 头 text_offset")
    ap.add_argument("--phys-base", type=lambda x: int(x, 0), default=0x40000000,
                    help="DRAM 物理基址，须与 core/arm64.h ARMEMU_PHYS_BASE 一致")
    a = ap.parse_args()

    data = open(a.obj, "rb").read()
    secs, by_name, syms, _ = read_elf(data)

    text = by_name.get(".text.boot") or by_name[".text"]
    rodata = by_name.get(".rodata")
    img = bytearray(data[text["offset"]:text["offset"] + text["size"]])

    # 链接基址 = DRAM 物理基址 + Image 头 text_offset（缺省自动推导，
    # 保证与 boot.c 的装载地址一致；曾经固定 0x80000 导致 ERET 落零页）
    if a.base is None:
        if len(img) < 16:
            raise SystemExit("linkbin: image too small for Image header text_offset")
        text_off = int.from_bytes(img[8:16], "little")
        a.base = a.phys_base + text_off

    # .rodata 放在 .text 之后 8 字节对齐处
    ro_off = (len(img) + 7) & ~7
    rod = b""
    if rodata:
        rod = data[rodata["offset"]:rodata["offset"] + rodata["size"]]
        img += b"\0" * (ro_off - len(img)) + rod

    def sym_addr(sym) -> int:
        """符号地址：指向 .text.boot 的用 base+offset，指向 .rodata 的用 base+ro_off+offset"""
        s = syms[sym] if isinstance(sym, int) else syms[sym]
        sec = secs[s["shndx"]]
        if sec["name"] == ".rodata":
            return a.base + ro_off + s["value"]
        return a.base + s["value"]

    # 遍历 .rela.text.boot（REL A.sh_info = 目标节索引；此处只有 MOVW 两类）
    rela = by_name.get(".rela.text.boot")
    if rela:
        n = rela["size"] // 24
        for i in range(n):
            off = rela["offset"] + i * 24
            r_offset, r_info, r_addend = struct.unpack_from("<QQq", data, off)
            rtype = r_info & 0xFFFFFFFF
            sym = r_info >> 32
            val = sym_addr(sym) + r_addend
            pos = r_offset
            insn, = struct.unpack_from("<I", img, pos)
            insn = apply_reloc(insn, rtype, val)
            struct.pack_into("<I", img, pos, insn)

    # image_size 字段（0x10）回填为镜像总长
    struct.pack_into("<Q", img, 0x10, len(img))

    open(a.out, "wb").write(img)
    print(f"linkbin: {a.out} {len(img)} bytes (base=0x{a.base:x})")


if __name__ == "__main__":
    main()
