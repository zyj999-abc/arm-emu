#!/usr/bin/env python3
"""scan_text_illegal.py — 扫描 ELF .text 中模拟器会判非法的指令编码。

对 .text 内全部唯一 32bit 词逐条在 MMU-off/EL1 下执行一步，取
ARMEMU_ERR_ILLEGAL_INSN；capstone 反汇编归类后按 mnemonic 计数。
用途：快速盘点某个用户态 ELF（如 /system/bin/init）里尚未实现的 ISA 族。
注意：线性反汇编可能含嵌入数据/冷路径，结果只表示“存在未实现编码”，
不代表引导已执行到。

用法: python3 tools/scan_text_illegal.py [elf 路径] [libarmemu.so 路径]
默认: build/android/init-sys + build/libarmemu.so
"""
import collections
import ctypes
import os
import sys

import capstone

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
MEM = 1 << 20
ENTRY = 0x1000


def main():
    elf = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        ROOT, "build", "android", "init-sys")
    libpath = sys.argv[2] if len(sys.argv) > 2 else os.path.join(
        ROOT, "build", "libarmemu.so")
    d = open(elf, "rb").read()
    # 取第一个 SHF_EXECINSTR 且名为 .text 的节（简化：按常见偏移读取）
    text_off, text_len = None, None
    try:
        from elftools.elf.elffile import ELFFile
        with open(elf, "rb") as f:
            e = ELFFile(f)
            s = e.get_section_by_name(".text")
            text_off, text_len = s["sh_offset"], s["sh_size"]
    except Exception:
        text_off, text_len = 0xE0000, 0x1A5B80
    lib = ctypes.CDLL(libpath)
    lib.emu64_new.restype = ctypes.c_void_p
    lib.emu64_new.argtypes = [ctypes.c_size_t]
    lib.emu64_free.argtypes = [ctypes.c_void_p]
    lib.emu64_load.argtypes = [ctypes.c_void_p, ctypes.c_char_p,
                               ctypes.c_size_t, ctypes.c_uint64]
    lib.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64,
                              ctypes.c_uint64]
    lib.emu64_last_error.argtypes = [ctypes.c_void_p]
    lib.emu64_last_error.restype = ctypes.c_int
    md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_LITTLE_ENDIAN)
    counts = collections.Counter()
    examples = {}
    seen = set()
    devnull = os.open("/dev/null", os.O_WRONLY)
    old = os.dup(2)
    os.dup2(devnull, 2)
    try:
        for off in range(text_off, text_off + text_len, 4):
            w = int.from_bytes(d[off:off + 4], "little")
            if w in seen:
                continue
            seen.add(w)
            ins = list(md.disasm(bytes([w & 0xFF, (w >> 8) & 0xFF,
                                        (w >> 16) & 0xFF, (w >> 24) & 0xFF]), 0))
            if not ins:
                continue
            mn = ins[0].mnemonic
            if not mn or mn.startswith("."):
                continue
            e = lib.emu64_new(MEM)
            code = bytes([w & 0xFF, (w >> 8) & 0xFF,
                          (w >> 16) & 0xFF, (w >> 24) & 0xFF])
            lib.emu64_load(e, code, 4, ENTRY)
            rc = lib.emu64_run(e, ENTRY, 1)
            err = lib.emu64_last_error(e)
            lib.emu64_free(e)
            if rc == -1 and err == 1:   # ARMEMU_ERR_ILLEGAL_INSN
                key = (mn, ins[0].op_str.split(",")[0])
                counts[key] += 1
                examples.setdefault(key, (hex(w), off))
    finally:
        os.dup2(old, 2)
        os.close(devnull)
    print("unique words", len(seen), "illegal mnemonics", sum(counts.values()))
    for k, v in counts.most_common(60):
        print("%6d  %-10s %-8s ex=%s" % (v, k[0], k[1], examples[k]))


if __name__ == "__main__":
    main()
