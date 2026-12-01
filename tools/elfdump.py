#!/usr/bin/env python3
"""elfdump.py — 极简 ELF64 解析器：列出段并导出原始字节。

用途：在没有 llvm-objcopy/objdump(aarch64) 的环境里，从 clang 交叉汇编产物中
提取机器码，作为「官方编码器」基准；后续也可用于检查真实 arm64 内核镜像。
仅支持 ELF64 little-endian，足够本项目使用。
"""
import json
import struct
import sys


def parse(data: bytes):
    if data[:4] != b"\x7fELF":
        raise ValueError("not ELF")
    ei_class, ei_data = data[4], data[5]
    if ei_class != 2 or ei_data != 1:
        raise ValueError("only ELF64 LE supported")
    (e_type, e_machine, e_version, e_entry, e_phoff, e_shoff, e_flags,
     e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx) = \
        struct.unpack_from("<HHIQQQIHHHHHH", data, 16)
    sections = []
    # section header string table
    shstr_off = struct.unpack_from("<Q", data, e_shoff + e_shstrndx * e_shentsize + 24)[0]
    shstr_size = struct.unpack_from("<Q", data, e_shoff + e_shstrndx * e_shentsize + 32)[0]
    strtab = data[shstr_off:shstr_off + shstr_size]

    def cstr(tab, off):
        end = tab.find(b"\x00", off)
        return tab[off:end].decode()

    for i in range(e_shnum):
        base = e_shoff + i * e_shentsize
        sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size = \
            struct.unpack_from("<IIQQQQ", data, base)
        name = cstr(strtab, sh_name)
        sections.append({
            "name": name, "type": sh_type, "addr": sh_addr,
            "offset": sh_offset, "size": sh_size,
        })
    segments = []
    for i in range(e_phnum):
        base = e_phoff + i * e_phentsize
        p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = \
            struct.unpack_from("<IIQQQQQQ", data, base)
        if p_type == 1:  # PT_LOAD
            segments.append({"vaddr": p_vaddr, "paddr": p_paddr,
                             "filesz": p_filesz, "memsz": p_memsz,
                             "data": data[p_offset:p_offset + p_filesz]})
    return {"entry": e_entry, "machine": e_machine, "sections": sections,
            "segments": segments}


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("--section", default=".text")
    ap.add_argument("--out", help="导出该段原始字节到文件")
    ap.add_argument("--json", action="store_true", help="输出段信息 JSON")
    args = ap.parse_args()
    info = parse(open(args.elf, "rb").read())
    if args.json:
        print(json.dumps({k: v for k, v in info.items() if k != "segments"}, indent=2))
        return
    for seg in info["segments"]:
        print(f"PT_LOAD vaddr=0x{seg['vaddr']:x} filesz=0x{seg['filesz']:x} memsz=0x{seg['memsz']:x}")
    sec = next((s for s in info["sections"] if s["name"] == args.section), None)
    if sec is None:
        print(f"section {args.section} not found; have: {[s['name'] for s in info['sections']]}",
              file=sys.stderr)
        sys.exit(1)
    blob = open(args.elf, "rb").read()[sec["offset"]:sec["offset"] + sec["size"]]
    if args.out:
        open(args.out, "wb").write(blob)
        print(f"wrote {len(blob)} bytes -> {args.out}")
    else:
        words = [int.from_bytes(blob[i:i + 4], "little") for i in range(0, len(blob), 4)]
        for w in words:
            print(f"{w:08X}")


if __name__ == "__main__":
    main()
