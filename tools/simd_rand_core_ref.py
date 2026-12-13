#!/usr/bin/env python3
"""simd_rand_core_ref.py — 波3b：随机寄存器/数据下 core vs refmodel 差分

对 ZIP1/ZIP2、REV16/32/64、ADD/SUB/MUL、SSHL/USHL、SHRN/SHRN2 随机生成合法
编码与非法边界（含 rn==rm/rd 就地），每条构造成「内存装载两个源向量 + 单条
指令」的小程序，分别交 libsimdshim.so 与 refmodel+simd_ref 执行并逐状态
比较。用于补强绿语料的固定数据覆盖。日志：build/simd_rand_core_ref.log。
退出码 0 = 全部一致。
"""
import os
import random
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import asm
import difftest
import gen_simd_programs as g


def prog_text(word, rn, rm, data):
    lines = [".org 0x1000",
             "movz x10, #0x2000",
             ".word 0x%08X" % g.ld1(1, 1, 1, 10, rn),
             ".word 0x%08X" % g.ld1(1, 1, 1, 10, rm),
             ".word 0x%08X" % word,
             "movz x0, #0x18", "svc #0",
             ".org 0x2000"]
    for w in data:
        lines.append(".word 0x%016X" % (w & 0xFFFFFFFFFFFFFFFF))
    return "\n".join(lines)


def one(rng, word, rn, rm):
    data = [rng.getrandbits(64) for _ in range(4)]
    blob, _ = asm.assemble(prog_text(word, rn, rm, data), base=0x1000)
    a = difftest.run_c(blob)
    b = difftest.run_py(blob)
    return difftest.compare(a, b)


def cases(rng):
    out = []
    for _ in range(120):                       # ZIP
        lb = rng.choice([1, 2, 4, 8])
        q = 1 if lb == 8 else rng.randint(0, 1)
        rn, rm, rd = (rng.randrange(32) for _ in range(3))
        out.append(("zip1", g.zip_op(q, lb, rn, rm, rd, False)))
        out.append(("zip2", g.zip_op(q, lb, rn, rm, rd, True)))
    for _ in range(80):                        # REV
        op = rng.choice(["rev16", "rev32", "rev64"])
        sizes = {"rev16": [0], "rev32": [0, 1], "rev64": [0, 1, 2]}[op]
        rn, rd = rng.randrange(32), rng.randrange(32)
        out.append((op, g.rev_full(op, rng.randint(0, 1), rng.choice(sizes), rn, rd)))
    for _ in range(120):                       # ADD/SUB/MUL
        op = rng.choice(["add", "sub", "mul"])
        lbs = [1, 2, 4] if op == "mul" else [1, 2, 4, 8]
        lb = rng.choice(lbs)
        q = 1 if lb == 8 else rng.randint(0, 1)
        rn, rm, rd = (rng.randrange(32) for _ in range(3))
        out.append((op, g.addsubmul_op(op, q, lb, rn, rm, rd)))
    for _ in range(120):                       # SSHL/USHL
        lb = rng.choice([1, 2, 4, 8])
        q = 1 if lb == 8 else rng.randint(0, 1)
        rn, rm, rd = (rng.randrange(32) for _ in range(3))
        out.append(("sshl", g.sshl_op(rng.randint(0, 1), q, lb, rn, rm, rd)))
    for _ in range(120):                       # SHRN / SHRN2
        lb = rng.choice([1, 2, 4])
        q = rng.randint(0, 1)
        shift = rng.randint(1, 8 * lb)
        rn, rd = rng.randrange(32), rng.randrange(32)
        w = g.shrn2_op(lb, shift, rn, rd) if q else g.shrn(lb, shift, rn, rd)
        out.append(("shrn2" if q else "shrn", w))
    for _ in range(40):                        # 非法边界：两侧须同判非法
        out.append(("zip_1d", g.zip_op(0, 8, rng.randrange(32),
                                       rng.randrange(32), rng.randrange(32))))
        out.append(("mul_2d", g.addsubmul_op("mul", 1, 8, rng.randrange(32),
                                              rng.randrange(32), rng.randrange(32))))
        out.append(("sshl_1d", g.sshl_op(rng.randint(0, 1), 0, 8,
                                         rng.randrange(32), rng.randrange(32),
                                         rng.randrange(32))))
        out.append(("add_1d", g.addsubmul_op("add", 0, 8, rng.randrange(32),
                                              rng.randrange(32), rng.randrange(32))))
        out.append(("rev_bad", g.rev_full("rev32", rng.randint(0, 1),
                                          rng.choice([2, 3]),
                                          rng.randrange(32), rng.randrange(32))))
    return out


def main():
    seed = int(os.environ.get("SEED", "31337"))
    rng = random.Random(seed)
    cs = cases(rng)
    bad = 0
    log = []
    for name, w in cs:
        rn, rm = (w >> 5) & 31, (w >> 16) & 31
        d = one(rng, w, rn, rm)
        if d:
            bad += 1
            if len(log) < 20:
                log.append("[DIFF] %s %08X rn=%d rm=%d %s"
                           % (name, w, rn, rm, ",".join(d[:8])))
    log.append("---- %d/%d core==ref（随机寄存器/数据，含非法边界；SEED=%d）"
               % (len(cs) - bad, len(cs), seed))
    out = os.path.join(ROOT, "build", "simd_rand_core_ref.log")
    with open(out, "w") as f:
        f.write("\n".join(log) + "\n")
    print("\n".join(log))
    print("log: build/simd_rand_core_ref.log")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
