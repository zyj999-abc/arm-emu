#!/usr/bin/env python3
"""enc_conformance.py — 编码器一致性对拍

同一批汇编语句，分别用：
  A) clang --target=aarch64-linux-gnu（官方基准）
  B) 本项目 tools/asm.py（独立实现）
编码逐条比对，任何不一致都会列出并返回非零退出码。
"""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import asm

CORPUS = [
    "movz x0, #0x1234",
    "movz x1, #0xabcd, lsl #16",
    "movk x0, #0xbeef",
    "add x2, x0, x1",
    "adds x3, x0, x1",
    "sub x4, x0, #16",
    "subs x5, x0, x1",
    "cmp x0, x1",
    "cmp x0, #7",
    "mul x5, x0, x1",
    "udiv x6, x0, x1",
    "sdiv x6, x0, x1",
    "and_ x7, x0, x1",
    "orr x8, x0, x1",
    "eor x9, x0, x1",
    "and_ x7, x0, x1, lsl #4",
    "orr x8, x0, x1, lsr #8",
    "br x10",
    "ret",
    "ret x15",
    "cbz x0, lab",
    "cbnz x0, lab",
    "b.eq lab",
    "b.gt lab",
    "ldr x11, [x0]",
    "ldr w12, [x0, #16]",
    "ldr x13, [x0, #8]",
    "str x11, [x0, #8]",
    "str w11, [x0, #12]",
    "ldrb w12, [x0, #4]",
    "strb w12, [x0, #4]",
    "stp x0, x1, [x2]",
    "stp x0, x1, [x2, #8]",
    "ldp x3, x4, [x5, #16]",
    "ldp x3, x4, [x5], #8",
    "stp w6, w7, [x8, #4]",
    "ldp w9, w10, [x11, #4]",
    "svc #0",
    "nop",
    "mrs x13, sctlr_el1",
    "msr sctlr_el1, x13",
    "mrs x14, currentel",
    "mrs x15, cntvct_el0",
    "mrs x0, daif",
    "msr daif, x0",
    "mrs x20, midr_el1",
    "mrs x21, mpidr_el1",
    "mrs x22, id_aa64mmfr0_el1",
    "mrs x23, id_aa64pfr0_el1",
    "mrs x24, id_aa64isar0_el1",
    "mrs x25, ctr_el0",
    "msr daifset, #2",
    "msr daifclr, #2",
    "eret_placeholder_ignored",  # 占位：eret 无标签依赖，直接单测
]


def clang_words(lines):
    src_lines = [l.replace("and_", "and") for l in lines
                 if not l.startswith("eret_placeholder")]
    src = ".text\n.globl _start\n_start:\nlab:\n" + "\n".join(src_lines) + "\n"
    with tempfile.TemporaryDirectory() as d:
        s = os.path.join(d, "c.s")
        o = os.path.join(d, "c.o")
        open(s, "w").write(src + "\n")
        r = subprocess.run(["clang", "--target=aarch64-linux-gnu", "-c", s, "-o", o],
                           capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(r.stderr)
        blob = subprocess.run([sys.executable, os.path.join(HERE, "elfdump.py"), o,
                               "--out", os.path.join(d, "c.bin")],
                              capture_output=True, text=True, check=True)
        data = open(os.path.join(d, "c.bin"), "rb").read()
    return [int.from_bytes(data[i:i + 4], "little") for i in range(0, len(data), 4)]


def main():
    lines = CORPUS
    ref = clang_words(lines)
    mine = []
    idx = 0
    for l in lines:
        if l.startswith("eret_placeholder"):
            continue
        enc = asm.encode(l)
        if isinstance(enc, tuple):     # 标签指令：lab 位于地址 0，当前指令序号 idx
            tag, bits = enc[0], enc[1]
            off = (-idx) & (0x3FFFFFF if tag == "rel26" else 0x7FFFF)
            rt = enc[3] if len(enc) > 3 else 0
            mine.append(bits | (off << 5) | rt)
            idx += 1
            continue
        mine.append(enc)
        idx += 1
    bad = 0
    for l, a, b in zip([x for x in lines if not x.startswith("eret_placeholder")], ref, mine):
        mark = "OK " if a == b else "DIFF"
        if a != b:
            bad += 1
            print(f"{mark} {l:40s} clang={a:08X} asm.py={b:08X}")
        else:
            print(f"{mark} {l:40s} {a:08X}")
    print(f"---- {len(ref) - bad}/{len(ref)} encodings match")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
