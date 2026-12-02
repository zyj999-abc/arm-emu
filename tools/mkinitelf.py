#!/usr/bin/env python3
"""mkinitelf.py — 把 clang 汇编出的 init.o（.text 单节）手工构造成
最小静态 ELF64 aarch64 可执行（本机无 aarch64 链接器的替代验证）。

用法: mkinitelf.py [in.o] [out.elf]   默认 build/init.o build/init.elf
"""
import struct
import sys

BASE = 0x1000000  # 用户段基址（任意合法用户 VA）

def main():
    inp = sys.argv[1] if len(sys.argv) > 1 else "build/init.o"
    outp = sys.argv[2] if len(sys.argv) > 2 else "build/init.elf"
    obj = open(inp, "rb").read()

    # --- 解析 ELF64 section headers ---
    e_shoff, = struct.unpack_from("<Q", obj, 0x28)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", obj, 0x3A)
    def sh(i):
        o = e_shoff + i * e_shentsize
        return dict(zip(
            ("name", "type", "flags", "addr", "offset", "size", "link",
             "info", "align", "entsize"),
            struct.unpack_from("<IIQQQQIIQQ", obj, o)))
    shstr = sh(e_shstrndx)
    def secname(off):
        end = obj.index(b"\0", shstr["offset"] + off)
        return obj[shstr["offset"] + off:end].decode()
    text = None
    for i in range(e_shnum):
        s = sh(i)
        if secname(s["name"]) == ".text":
            text = s
    assert text, ".text not found"
    code = obj[text["offset"]:text["offset"] + text["size"]]

    # --- _start 符号地址（.symtab）---
    entry = None
    for i in range(e_shnum):
        s = sh(i)
        if s["type"] != 2:  # SHT_SYMTAB
            continue
        n = s["size"] // s["entsize"]
        strtab = sh(s["link"])
        for k in range(n):
            so = s["offset"] + k * s["entsize"]
            st_name, st_info, _, st_shndx, st_value = struct.unpack_from("<IBBHQ", obj, so)
            end = obj.index(b"\0", strtab["offset"] + st_name)
            nm = obj[strtab["offset"] + st_name:end].decode()
            if nm == "_start":
                # .text 装到 p_vaddr=BASE 处：entry = BASE + _start 段内偏移
                # （r26 修正：原误加 p_offset 0x1000，致入口落在未映射页）
                entry = BASE + st_value
    assert entry, "_start not found"

    # --- 构造 ELF64 aarch64 可执行：EHdr(64) + PHdr(56) + pad + code ---
    off_code = 0x1000
    ident = b"\x7fELF" + bytes([2, 1, 1, 0]) + b"\0" * 8  # magic+class+data+ver+pad
    ehdr = struct.pack(
        "<16sHHIQQQIHHHHHH",
        ident,
        2, 183,                        # ET_EXEC, EM_AARCH64
        1,                             # version
        entry,                         # entry
        64, 0,                         # phoff, shoff=0
        0,                             # flags
        64, 56, 1, 0, 0, 0)            # ehsize, phentsize, phnum, sh*
    phdr = struct.pack("<IIQQQQQQ",
                       1,              # PT_LOAD
                       5,              # p_flags: R+X
                       0x1000,         # p_offset（代码在文件内偏移 0x1000）
                       BASE, BASE,     # p_vaddr, p_paddr
                       len(code), len(code),
                       0x1000)         # p_align
    blob = ehdr + phdr
    blob += b"\0" * (off_code - len(blob))
    blob += code
    with open(outp, "wb") as f:
        f.write(blob)
    print(f"{outp}: {len(blob)} bytes entry={entry:#x} text={len(code)}B")

if __name__ == "__main__":
    main()
