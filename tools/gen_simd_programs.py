#!/usr/bin/env python3
"""gen_simd_programs.py — TD-03：生成 AdvSIMD 差分语料（tools/programs/simd_*.asm）

编码用本文件的独立公式（与 simd_ref.py 的解码互为对偶），仅使用内核已实现的
编码子集，以便「同编码空间」双向对拍；历史缺陷点（regoff S 位移位、负偏移）
单独构造。生成物是静态 .asm，后续可直接用 make diff 回归。
"""
import os

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "programs")

T = {1: "8b", 2: "4h", 4: "2s"}          # q=0 排列
TQ = {1: "16b", 2: "8h", 4: "4s"}        # q=1 排列


def ld1(L, q, nregs, rn, rt):
    nib = {1: 7, 2: 0xA, 3: 6, 4: 2}[nregs]
    return 0x0C000000 | (q << 30) | (L << 22) | (nib << 12) | (rn << 5) | rt


def ld1_post(L, q, nregs, rn, rt, rm):
    return ld1(L, q, nregs, rn, rt) | 0x00800C00 | ((rm & 31) << 16)


def cmeq0(q, lb, rn, rd):
    return 0x0E209800 | ({1: 0, 2: 1, 4: 2}[lb] << 22) | (q << 30) | (rn << 5) | rd


def cmeqr(q, lb, rn, rm, rd):
    return 0x2E208C00 | ({1: 0, 2: 1, 4: 2}[lb] << 22) | (q << 30) | (rm << 16) | (rn << 5) | rd


def cmhs(q, lb, rn, rm, rd):
    return 0x2E203C00 | ({1: 0, 2: 1, 4: 2}[lb] << 22) | (q << 30) | (rm << 16) | (rn << 5) | rd


def cmzero(kind, q, lb, rn, rd):
    size = {1: 0, 2: 1, 4: 2}[lb]
    op6 = {0: 0x22, 1: 0x22, 2: 0x2A, 3: 0x26}[kind]
    u = 1 if kind in (1, 3) else 0
    return 0x0E208800 | (u << 29) | (op6 << 10) | (size << 22) | (q << 30) | (rn << 5) | rd


def shrn(lb, shift, rn, rd):
    return 0x0F008400 | ((2 * (8 * lb) - shift) << 16) | (rn << 5) | rd


def bit(q, rn, rm, rd):
    return 0x2EA01C00 | (q << 30) | (rm << 16) | (rn << 5) | rd


def ext(q, index, rn, rm, rd):
    return 0x2E000000 | (q << 30) | (index << 11) | (rm << 16) | (rn << 5) | rd


def maxminp(u, q, lb, is_min, rn, rm, rd):
    op10 = 3 if is_min else 1
    return (0x0E20A000 | (u << 29) | (op10 << 10) | ({1: 0, 2: 1, 4: 2}[lb] << 22) |
            (q << 30) | (rm << 16) | (rn << 5) | rd)


def shr(u, q, esz, shift, rn, rd):
    return (0x0F000400 | (u << 29) | ((2 * esz - shift) << 16) |
            (q << 30) | (rn << 5) | rd)


def bic(q, rn, rm, rd):
    return 0x0E601C00 | (q << 30) | (rm << 16) | (rn << 5) | rd


def cnt(q, rn, rd):
    return 0x0E205800 | (q << 30) | (rn << 5) | rd


def addv(lb, q, rn, rd):
    return 0x0E31B800 | ({1: 0, 2: 1, 4: 2}[lb] << 22) | (q << 30) | (rn << 5) | rd


def fmov_dx(rn, rd):
    return 0x9E670000 | (rn << 5) | rd


def fmov_sx(rn, rd):
    return 0x1E270000 | (rn << 5) | rd


def fmov_xd(rn, rd):
    return 0x9E660000 | (rn << 5) | rd


def fmov_ws(rn, rd):
    return 0x1E260000 | (rn << 5) | rd


def ldrstr_imm12(size, opc, imm12, rn, rt):
    return 0x3D000000 | (size << 30) | (opc << 22) | (imm12 << 10) | (rn << 5) | rt


def ldur_stur(size, opc, imm9, rn, rt, mode, regoff=False, opt=3, sh=0, rm=0):
    w = 0x3C000000 | (size << 30) | (opc << 22) | (mode << 10) | (rn << 5) | rt
    if regoff:
        w |= 0x00200000 | (opt << 13) | ((sh & 1) << 12) | (1 << 11) | ((rm & 31) << 16)
    else:
        w |= (imm9 & 0x1FF) << 12
    return w


class Prog:
    def __init__(self, name, outdir=None):
        self.outdir = outdir or OUT
        self.name = name
        self.lines = ["// %s — TD-03 生成语料（编码见 tools/gen_simd_programs.py）" % name,
                      ".org 0x1000",
                      "movz x20, #0x7FF0",
                      "movz x21, #0",
                      "str x21, [x20]"]
        self.k = 0

    def ins(self, text):
        self.lines.append(text)

    def word(self, w, note=""):
        c = f"  // {note}" if note else ""
        self.lines.append(f".word 0x{w:08X}{c}")

    def mark(self):
        self.k += 1
        self.lines.append(f"movz x21, #{self.k}")
        self.lines.append("str x21, [x20]")

    def data(self, addr, words):
        self.lines.append(".org 0x%X" % addr)
        for w in words:
            self.lines.append(".word 0x%08X" % (w & 0xFFFFFFFF))

    def finish(self):
        self.lines += ["movz x0, #0x18", "svc #0"]
        with open(os.path.join(self.outdir, self.name + ".asm"), "w") as f:
            f.write("\n".join(self.lines) + "\n")


def main():
    os.makedirs(OUT, exist_ok=True)

    # ---------- FMOV ----------
    p = Prog("simd_fmov")
    p.ins("movz x1, #0x1234")
    p.ins("movk x1, #0xABCD, lsl #16")     # x1 = 0xABCD1234
    p.word(fmov_dx(1, 0), "fmov d0, x1")
    p.word(fmov_xd(0, 2), "fmov x2, d0")     # 回读应为 0xABCD1234
    p.ins("movz x3, #0x5566")
    p.ins("movk x3, #0x1122, lsl #16")      # w3
    p.word(fmov_sx(3, 1), "fmov s1, w3")
    p.word(fmov_ws(1, 4), "fmov w4, s1")
    p.word(fmov_dx(3, 2), "fmov d2, x3")     # 全 64 位复制
    p.mark(); p.finish()

    # ---------- CNT ----------
    p = Prog("simd_cnt")
    p.ins("movz x10, #0x2000")
    p.ins("movz x1, #0x80")                  # 模式：高低位混合
    p.ins("movk x1, #0x03, lsl #16")
    p.ins("movk x1, #0xF0, lsl #32")
    p.ins("movk x1, #0x11, lsl #48")
    p.ins("str x1, [x10]")
    p.ins("movz x2, #0x80")
    p.ins("str x2, [x10, #8]")
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(cnt(1, 0, 1), "cnt v1.16b, v0.16b")
    p.mark()
    p.finish()

    # ---------- ADDV ----------
    p = Prog("simd_addv")
    p.ins("movz x10, #0x2000")
    for i in range(16):
        p.ins(f"movz x1, #{i + 1}")
        p.ins(f"str x1, [x10, #{i * 4}]")
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(addv(1, 1, 0, 1), "addv b1, v0.16b")     # 120
    p.word(addv(2, 1, 0, 2), "addv h2, v0.8h")      # 8*(1+..+16)? 实际 8 lane
    p.word(addv(4, 1, 0, 3), "addv s3, v0.4s")      # 1+2+..+16=136
    p.mark(); p.finish()

    # ---------- LD1/ST1（无写回） ----------
    p = Prog("simd_ldst_ld1")
    p.ins("movz x10, #0x2000")
    p.ins("movz x11, #0x3000")
    p.ins("movz x1, #0x11")
    p.ins("movk x1, #0x22, lsl #16")
    p.ins("movk x1, #0x33, lsl #32")
    p.ins("movk x1, #0x44, lsl #48")
    p.ins("str x1, [x10]")
    p.ins("movz x2, #0x55")
    p.ins("movk x2, #0x66, lsl #16")
    p.ins("movk x2, #0x77, lsl #32")
    p.ins("movk x2, #0x88, lsl #48")
    p.ins("str x2, [x10, #8]")
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(ld1(1, 1, 2, 10, 1), "ld1 {v1.16b,v2.16b}, [x10]")
    p.word(ld1(0, 1, 2, 10, 3), "st1 {v3.16b,v4.16b}, [x10]")
    p.word(ld1(1, 0, 1, 10, 5), "ld1 {v5.8b}, [x10]（Q=0，首块目的上半初始为 0）")
    p.word(ld1(0, 0, 4, 10, 12), "st1 {v12.8b..v15.8b}, [x10]")
    p.mark(); p.finish()

    # ---------- LD1/ST1 后变址 ----------
    p = Prog("simd_ldst_post")
    p.ins("movz x10, #0x2000")
    p.ins("movz x1, #0xAA")
    p.ins("movk x1, #0xBB, lsl #16")
    p.ins("movk x1, #0xCC, lsl #32")
    p.ins("movk x1, #0xDD, lsl #48")
    p.ins("str x1, [x10]")
    p.ins("movz x2, #0x11")
    p.ins("movk x2, #0x22, lsl #16")
    p.ins("movk x2, #0x33, lsl #32")
    p.ins("movk x2, #0x44, lsl #48")
    p.ins("str x2, [x10, #8]")
    p.ins("movz x5, #0x20")
    p.word(ld1_post(1, 1, 2, 10, 0, 31), "ld1 {v0.2d,v1.2d}, [x10], #32")
    p.word(ld1_post(0, 1, 2, 10, 2, 5), "st1 {v2.2d,v3.2d}, [x10], x5")
    p.word(ld1_post(1, 0, 1, 10, 4, 31), "ld1 {v4.1d}, [x10], #8（Q=0 首块）")
    p.mark(); p.finish()

    # ---------- CMEQ ----------
    p = Prog("simd_cmeq")
    p.ins("movz x10, #0x2000")
    p.ins("movz x1, #0x05")
    p.ins("movk x1, #0x00, lsl #16")
    p.ins("movk x1, #0x05, lsl #32")
    p.ins("movk x1, #0x00, lsl #48")
    p.ins("str x1, [x10]")
    p.ins("movz x2, #0x05")
    p.ins("movk x2, #0x06, lsl #16")
    p.ins("str x2, [x10, #8]")
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(cmeqr(1, 1, 0, 0, 1), "cmeq v1.16b, v0.16b, v0.16b（小寄存器，内核门限内）")
    p.word(cmeqr(0, 1, 0, 0, 2), "cmeq v2.8b, v0.8b, v0.8b（Q=0 目的初始 0）")
    p.word(cmeq0(1, 1, 0, 3), "cmeq v3.16b, v0.16b, #0")
    p.word(cmeq0(1, 2, 0, 4), "cmeq v4.8h, v0.8h, #0（cmeq#0 族支持 size=01）")
    p.mark(); p.finish()

    # ---------- SHRN ----------
    p = Prog("simd_shrn")
    p.ins("movz x10, #0x2000")
    for i in range(8):
        p.ins(f"movz x1, #{0x11 * (i + 1)}")
        p.ins(f"str x1, [x10, #{i * 8}]")
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(shrn(1, 4, 0, 1), "shrn v1.8b, v0.8h, #4")
    p.word(shrn(1, 1, 0, 2), "shrn v2.8b, v0.8h, #1")
    p.word(shrn(1, 8, 0, 0), "shrn v0.8b, v0.8h, #8（rn==rd 就地）")
    p.mark(); p.finish()

    # ---------- BIT ----------
    p = Prog("simd_bit")
    p.ins("movz x10, #0x2000")
    p.ins("movz x1, #0xF0")
    p.ins("movk x1, #0x0F, lsl #16")
    p.ins("movk x1, #0xAA, lsl #32")
    p.ins("movk x1, #0x55, lsl #48")
    p.ins("str x1, [x10]")
    p.ins("movz x2, #0xFF")
    p.ins("movk x2, #0x00, lsl #16")
    p.ins("movk x2, #0xCC, lsl #32")
    p.ins("movk x2, #0x33, lsl #48")
    p.ins("str x2, [x10, #8]")
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(bit(1, 0, 0, 1), "bit v1.16b, v0.16b, v0.16b（v1 初值 0）")
    p.word(bit(1, 0, 0, 2), "bit v2.16b, v0.16b, v0.16b")
    p.mark(); p.finish()

    # ---------- EXT：不进入绿语料；见 tools/programs/gap/simd_ext_gap.asm ----------

    # ---------- CMHS / CMGT 族 ----------
    p = Prog("simd_cmhs")
    p.ins("movz x10, #0x2000")
    p.ins("movz x1, #0x80")                  # 有符号负数 + 正数混合
    p.ins("movk x1, #0x7F, lsl #16")
    p.ins("movk x1, #0xFF, lsl #32")
    p.ins("movk x1, #0x00, lsl #48")
    p.ins("str x1, [x10]")
    p.ins("movz x2, #0x01")
    p.ins("movk x2, #0x80, lsl #16")
    p.ins("str x2, [x10, #8]")
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(cmhs(1, 1, 0, 0, 1), "cmhs v1.16b, v0.16b, v0.16b（小寄存器）")
    p.word(cmhs(0, 1, 0, 0, 2), "cmhs v2.8b, v0.8b, v0.8b（Q=0 目的初始 0）")
    p.word(cmzero(0, 1, 1, 0, 3), "cmgt v3.16b, v0.16b, #0")
    p.word(cmzero(2, 1, 2, 0, 4), "cmlt v4.8h, v0.8h, #0（cmzero 族支持 size=01）")
    p.mark(); p.finish()

    # ---------- MAXP/MINP ----------
    p = Prog("simd_maxp")
    p.ins("movz x10, #0x2000")
    p.ins("movz x1, #0x0001")
    p.ins("movk x1, #0x8000, lsl #16")
    p.ins("movk x1, #0x7FFF, lsl #32")
    p.ins("movk x1, #0xFFFF, lsl #48")
    p.ins("str x1, [x10]")
    p.ins("movz x2, #0xFFFF")
    p.ins("movk x2, #0xFFFF, lsl #16")
    p.ins("movk x2, #0x0002, lsl #32")
    p.ins("movk x2, #0x0000, lsl #48")
    p.ins("str x2, [x10, #8]")
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    # npairs=1：两种布局等价，可用不同源寄存器
    p.word(maxminp(0, 0, 4, False, 0, 0, 1), "smaxp v1.2s, v0.2s, v0.2s")
    p.word(maxminp(0, 0, 4, True, 0, 0, 2), "sminp v2.2s, v0.2s, v0.2s")
    p.word(maxminp(1, 0, 4, False, 0, 0, 3), "umaxp v3.2s, v0.2s, v0.2s")
    # 常量向量：所有成对结果相同，两种目的布局等价（覆盖多对路径）
    p.ins("movz x3, #0x2121")
    p.ins("movk x3, #0x2121, lsl #16")
    p.ins("movk x3, #0x2121, lsl #32")
    p.ins("movk x3, #0x2121, lsl #48")
    p.ins("str x3, [x10, #16]")
    p.ins("str x3, [x10, #24]")
    p.word(ldrstr_imm12(0, 3, 1, 10, 6), "ldr q6, [x10, #16]（常量 0x21 向量）")
    p.word(maxminp(0, 1, 1, False, 6, 6, 4), "smaxp v4.16b, v6.16b, v6.16b（常量）")
    p.word(maxminp(1, 1, 2, True, 6, 6, 5), "uminp v5.8h, v6.8h, v6.8h（常量）")
    p.mark(); p.finish()

    # ---------- USHR/SSHR ----------
    p = Prog("simd_shift")
    p.ins("movz x10, #0x2000")
    p.ins("movz x1, #0x81")
    p.ins("movk x1, #0x7F, lsl #16")
    p.ins("movk x1, #0xFF, lsl #32")
    p.ins("movk x1, #0x08, lsl #48")
    p.ins("str x1, [x10]")
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(shr(1, 1, 8, 3, 0, 1), "ushr v1.16b, v0.16b, #3")
    p.word(shr(0, 1, 8, 3, 0, 2), "sshr v2.16b, v0.16b, #3")
    p.word(shr(1, 0, 8, 1, 0, 3), "ushr v3.8b, v0.8b, #1（Q=0，目的上半为 0）")
    p.mark(); p.finish()

    # ---------- BIC ----------
    p = Prog("simd_bic")
    p.ins("movz x10, #0x2000")
    p.ins("movz x1, #0xFF")
    p.ins("movk x1, #0x0F, lsl #16")
    p.ins("movk x1, #0xAA, lsl #32")
    p.ins("movk x1, #0x55, lsl #48")
    p.ins("str x1, [x10]")
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(bic(1, 0, 0, 1), "bic v1.16b, v0.16b, v0.16b")
    p.word(bic(1, 0, 0, 2), "bic v2.16b, v0.16b, v0.16b")
    p.mark(); p.finish()

    # ---------- SIMD 访存：imm12 / imm9 / regoff ----------
    p = Prog("simd_regoff")
    p.ins("movz x10, #0x2000")
    p.ins("movz x1, #0x7788")
    p.ins("movk x1, #0x5566, lsl #16")
    p.ins("movk x1, #0x3344, lsl #32")
    p.ins("movk x1, #0x1122, lsl #48")
    p.ins("str x1, [x10]")
    # imm12：str q0,[x10] / ldr q1,[x10,#16]
    p.word(ldrstr_imm12(0, 2, 0, 10, 0), "str q0, [x10]（v0 初值 0）")
    p.word(ldrstr_imm12(0, 3, 1, 10, 1), "ldr q1, [x10, #16]")
    # imm9 负偏移：stur q2,[x10,#-16]；地址 0x1FF0 可写
    p.ins("movz x11, #0xDEAD")
    p.ins("movk x11, #0xBEEF, lsl #16")
    p.word(fmov_dx(11, 2), "fmov d2, x11")
    p.word(ldur_stur(0, 2, -16, 10, 2, 0), "stur q2, [x10, #-16]")
    p.word(ldur_stur(0, 3, -16, 10, 3, 0), "ldur q3, [x10, #-16]")
    # regoff S 位：str s4,[x10,x3,lsl #2]，x3=8 → 偏移 32
    p.ins("movz x3, #8")
    p.ins("movz x12, #0xBABE")
    p.ins("movk x12, #0xCAFE, lsl #16")
    p.word(fmov_sx(12, 4), "fmov s4, w12")
    p.word(ldur_stur(2, 0, 0, 10, 4, 0, regoff=True, opt=3, sh=1, rm=3),
           "str s4, [x10, x3, lsl #2]")
    # regoff UXTW（opt=010）：ldr q5,[x10,x3,uxtw]，x3=8
    p.word(ldur_stur(0, 3, 0, 10, 5, 0, regoff=True, opt=2, sh=0, rm=3),
           "ldr q5, [x10, x3, uxtw]")
    # regoff SXTW（opt=110）负偏移：x3=0xFFFFFFF0 → -16
    p.ins("movz x3, #0xFFF0")
    p.ins("movk x3, #0xFFFF, lsl #16")
    p.word(ldur_stur(0, 3, 0, 10, 6, 0, regoff=True, opt=6, sh=0, rm=3),
           "ldr q6, [x10, x3, sxtw]（32 位符号扩展负偏移）")
    p.mark(); p.finish()


    # ---------- 第二步：DUP / TBL / SSHL（内核已实现，进绿语料） ----------
    p = Prog("simd_dup")
    p.ins("movz x10, #0x2000")
    p.ins("movz x1, #0x7788")
    p.ins("movk x1, #0x5566, lsl #16")
    p.word(dup_scalar(0, 1, 0, 1), "dup v0.16b, w1")
    p.word(dup_scalar(0, 1, 1, 1), "dup v1.8b, w1")
    p.ins("movz x2, #0xEF")
    p.ins("movk x2, #0xCD, lsl #16")
    p.ins("str x2, [x10]")
    p.ins("movz x3, #0xAB")
    p.ins("str x3, [x10, #8]")
    p.word(ld1(1, 1, 1, 10, 2), "ld1 {v2.16b}, [x10]")
    p.word(dup_elem(1, 4, 2, 1, 3), "dup v3.4s, v2.s[1]")
    p.word(dup_elem(1, 8, 2, 1, 4), "dup v4.2d, v2.d[1]")
    p.mark(); p.finish()

    p = Prog("simd_tbl")
    p.ins("movz x10, #0x2000")
    p.ins("movz x1, #0x11")
    p.ins("movk x1, #0x11, lsl #16")
    p.ins("str x1, [x10]")
    p.ins("str x1, [x10, #8]")
    p.word(ld1(1, 1, 1, 10, 1), "ld1 {v1.16b}, [x10]（表 0x11）")
    p.ins("movz x2, #0x22")
    p.ins("movk x2, #0x22, lsl #16")
    p.ins("str x2, [x10]")
    p.ins("str x2, [x10, #8]")
    p.word(ld1(1, 1, 1, 10, 2), "ld1 {v2.16b}, [x10]（表 0x22）")
    p.ins("movz x3, #0x03")
    p.ins("movk x3, #0x07, lsl #16")
    p.ins("movk x3, #0x1F, lsl #32")
    p.ins("str x3, [x10]")
    p.ins("movz x4, #0x10")
    p.ins("str x4, [x10, #8]")
    p.word(ld1(1, 1, 1, 10, 4), "ld1 {v4.16b}, [x10]（索引含越界 0x1F）")
    p.word(tbl_op(2, 1, 4, 5), "tbl v5.16b, {v1.16b,v2.16b}, v4.16b")
    p.word(tbx_op(2, 1, 4, 5), "tbx v5.16b, {v1.16b,v2.16b}, v4.16b（v5 保留初值）")
    p.mark(); p.finish()

    p = Prog("simd_sshl")
    p.ins("movz x10, #0x2000")
    p.ins("movz x1, #0x81")
    p.ins("movk x1, #0x02, lsl #16")
    p.ins("movk x1, #0xFF, lsl #32")
    p.ins("str x1, [x10]")
    p.ins("movz x2, #0x02")
    p.ins("movk x2, #0xFF, lsl #16")        # 移位量字节：+2 / -1
    p.ins("str x2, [x10, #8]")
    p.word(ld1(1, 1, 1, 10, 1), "ld1 {v1.16b}, [x10]")
    p.word(sshl_op(0, 1, 1, 1, 2, 3), "sshl v3.16b, v1.16b, v2.16b")
    p.word(sshl_op(1, 1, 1, 1, 2, 4), "ushl v4.16b, v1.16b, v2.16b")
    p.word(sshl_op(0, 0, 1, 1, 2, 5), "sshl v5.8b, v1.8b, v2.8b（Q=0 目的初始 0）")
    p.mark(); p.finish()

    # ---------- 波3b D10/D11：ZIP / REV / ADD-SUB-MUL / SSHL-H / SHRN2 ----------
    P = 0x0807060504030201
    Q = 0xF0F0F0F0F0F0F0F0

    p = Prog("simd_zip")
    p.ins("movz x10, #0x2000")
    p.data_words(0x2000, [P, 0x100F0E0D0C0B0A09])
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(ld1(1, 1, 1, 10, 1), "ld1 {v1.16b}, [x10,#16]")
    p.word(zip_op(1, 1, 1, 0, 2, False), "zip1 v2.16b, v1.16b, v0.16b")
    p.word(zip_op(1, 1, 1, 0, 3, True), "zip2 v3.16b, v1.16b, v0.16b")
    p.word(zip_op(1, 2, 1, 0, 4, False), "zip1 v4.8h, v1.8h, v0.8h")
    p.word(zip_op(0, 2, 1, 0, 5, True), "zip2 v5.4h, v1.4h, v0.4h（Q=0）")
    p.word(zip_op(0, 4, 1, 0, 6, False), "zip1 v6.2s, v1.2s, v0.2s（Q=0）")
    p.word(zip_op(1, 8, 1, 0, 7, True), "zip2 v7.2d, v1.2d, v0.2d（.2d）")
    p.word(zip_op(0, 1, 1, 0, 8, False), "zip1 v8.8b, v1.8b, v0.8b（Q=0）")
    p.mark(); p.finish()

    p = Prog("simd_rev")
    p.ins("movz x10, #0x2000")
    p.data_words(0x2000, [P, 0x100F0E0D0C0B0A09])
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(rev_full("rev16", 1, 0, 0, 1), "rev16 v1.16b, v0.16b")
    p.word(rev_full("rev16", 0, 0, 0, 2), "rev16 v2.8b, v0.8b")
    p.word(rev_full("rev32", 1, 0, 0, 3), "rev32 v3.16b, v0.16b")
    p.word(rev_full("rev32", 1, 1, 0, 4), "rev32 v4.8h, v0.8h")
    p.word(rev_full("rev32", 0, 0, 0, 5), "rev32 v5.8b, v0.8b")
    p.word(rev_full("rev32", 0, 1, 0, 6), "rev32 v6.4h, v0.4h")
    p.word(rev_full("rev64", 1, 0, 0, 7), "rev64 v7.16b, v0.16b")
    p.word(rev_full("rev64", 1, 1, 0, 8), "rev64 v8.8h, v0.8h")
    p.word(rev_full("rev64", 1, 2, 0, 9), "rev64 v9.4s, v0.4s")
    p.word(rev_full("rev64", 0, 0, 0, 10), "rev64 v10.8b, v0.8b")
    p.word(rev_full("rev64", 0, 1, 0, 11), "rev64 v11.4h, v0.4h")
    p.word(rev_full("rev64", 0, 2, 0, 12), "rev64 v12.2s, v0.2s")
    p.mark(); p.finish()

    p = Prog("simd_addsubmul")
    p.ins("movz x10, #0x2000")
    p.data_words(0x2000, [P, 0x100F0E0D0C0B0A09])
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(ld1(1, 1, 1, 10, 1), "ld1 {v1.16b}, [x10,#16]")
    p.word(addsubmul_op("add", 1, 1, 1, 0, 2), "add v2.16b, v1.16b, v0.16b")
    p.word(addsubmul_op("sub", 1, 1, 1, 0, 3), "sub v3.16b, v1.16b, v0.16b")
    p.word(addsubmul_op("mul", 1, 1, 1, 0, 4), "mul v4.16b, v1.16b, v0.16b")
    p.word(addsubmul_op("add", 1, 8, 1, 0, 5), "add v5.2d, v1.2d, v0.2d（.2d）")
    p.word(addsubmul_op("sub", 1, 8, 1, 0, 6), "sub v6.2d, v1.2d, v0.2d（.2d）")
    p.word(addsubmul_op("add", 0, 1, 1, 0, 7), "add v7.8b, v1.8b, v0.8b（Q=0）")
    p.word(addsubmul_op("sub", 1, 2, 1, 0, 8), "sub v8.8h, v1.8h, v0.8h")
    p.word(addsubmul_op("mul", 1, 4, 1, 0, 9), "mul v9.4s, v1.4s, v0.4s")
    p.word(addsubmul_op("add", 0, 2, 1, 0, 10), "add v10.4h, v1.4h, v0.4h（Q=0）")
    p.word(addsubmul_op("mul", 0, 2, 1, 0, 11), "mul v11.4h, v1.4h, v0.4h（Q=0）")
    p.mark(); p.finish()

    # Vm 元素低字节：+2,+1,-1,-2,+127,-128,+3,-3（其余字节 0）
    vm = (0x02 | (0x01 << 16) | (0xFF << 32) | (0xFE << 48) |
          (0x7F << 64) | (0x80 << 80) | (0x03 << 96) | (0xFD << 112))
    p = Prog("simd_sshl_h")
    p.ins("movz x10, #0x2000")
    p.data_words(0x2000, [P, 0x100F0E0D0C0B0A09])
    p.data_words(0x2010, [(vm & 0xFFFFFFFFFFFFFFFF),
                          vm >> 64])
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(ld1(1, 1, 1, 10, 1), "ld1 {v1.16b}, [x10,#16]")
    p.word(sshl_op(0, 1, 2, 0, 1, 2), "sshl v2.8h, v0.8h, v1.8h（元素整体移位）")
    p.word(sshl_op(1, 1, 2, 0, 1, 3), "ushl v3.8h, v0.8h, v1.8h")
    p.word(sshl_op(0, 1, 4, 0, 1, 4), "sshl v4.4s, v0.4s, v1.4s")
    p.word(sshl_op(1, 1, 4, 0, 1, 5), "ushl v5.4s, v0.4s, v1.4s")
    p.word(sshl_op(0, 1, 8, 0, 1, 6), "sshl v6.2d, v0.2d, v1.2d（.2d）")
    p.word(sshl_op(1, 1, 8, 0, 1, 7), "ushl v7.2d, v0.2d, v1.2d（.2d）")
    p.word(sshl_op(0, 0, 1, 0, 1, 8), "sshl v8.8b, v0.8b, v1.8b（Q=0 上半清零）")
    p.mark(); p.finish()

    p = Prog("simd_shrn2")
    p.ins("movz x10, #0x2000")
    p.ins("movz x11, #0x2020")
    p.data_words(0x2000, [P, 0x100F0E0D0C0B0A09])
    p.data_words(0x2020, [Q, Q])               # 目的预置脏值，验证低 64 位保留
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]（源）")
    p.word(ld1(1, 1, 1, 11, 1), "ld1 {v1.16b}, [x11]（目的预置 F0）")
    p.word(ld1(1, 1, 1, 11, 2), "ld1 {v2.16b}, [x11]（目的预置 F0）")
    p.word(ld1(1, 1, 1, 11, 3), "ld1 {v3.16b}, [x11]（目的预置 F0）")
    p.word(shrn2_op(1, 4, 0, 1), "shrn2 v1.8b, v0.8h, #4（低 64 位保持）")
    p.word(shrn2_op(2, 4, 0, 2), "shrn2 v2.4h, v0.4s, #4")
    p.word(shrn2_op(4, 4, 0, 3), "shrn2 v3.2s, v0.2d, #4")
    p.word(shrn2_op(1, 1, 0, 4), "shrn2 v4.8b, v0.8h, #1")
    p.word(shrn2_op(4, 32, 0, 5), "shrn2 v5.2s, v0.2d, #32（最大移位）")
    p.word(shrn(2, 4, 0, 6), "shrn v6.4h, v0.4s, #4（q=0 高 64 清零）")
    p.word(shrn(4, 4, 0, 7), "shrn v7.2s, v0.2d, #4（q=0 高 64 清零）")
    p.word(shrn2_op(1, 4, 0, 0), "shrn2 v0.8b, v0.8h, #4（rn==rd 就地）")
    p.mark(); p.finish()

    # ---------- 波3b 非法边界（core/ref 须同判非法） ----------
    p = Prog("simd_fix_d10_bad")
    p.word(zip_op(0, 8, 1, 0, 2, False), "zip1 v2.1d, v1.1d, v0.1d（.1d Q=0 非法）")
    p.mark(); p.finish()
    p = Prog("simd_fix_d10b_bad")
    p.word(addsubmul_op("mul", 1, 8, 1, 0, 2), "mul v2.2d, v1.2d, v0.2d（MUL .2d 非法）")
    p.mark(); p.finish()
    p = Prog("simd_fix_d10c_bad")
    p.word(addsubmul_op("add", 0, 8, 1, 0, 2), "add v2.1d, v1.1d, v0.1d（.1d Q=0 非法）")
    p.mark(); p.finish()
    p = Prog("simd_fix_d10d_bad")
    p.word(0x2EA00801, "rev32 size=10 非法（0x2EA00801）")
    p.mark(); p.finish()
    p = Prog("simd_fix_d10e_bad")
    p.word(0x0E601801, "rev16 size=01 非法（0x0E601801）")
    p.mark(); p.finish()
    p = Prog("simd_fix_d11_bad")
    p.word(sshl_op(0, 0, 8, 0, 1, 2), "sshl v2.1d, v0.1d, v1.1d（.1d Q=0 非法）")
    p.mark(); p.finish()


def data_words(self, addr, words):
    self.lines.append(".org 0x%X" % addr)
    for w in words:
        self.lines.append(".word 0x%016X" % (w & 0xFFFFFFFFFFFFFFFF))


Prog.data_words = data_words


def rev_full(op, q, size, rn, rd):
    u = 1 if op == "rev32" else 0
    opcode = 0x06 if op == "rev16" else 0x02
    return (0x0E000000 | (1 << 21) | (u << 29) | (opcode << 10) |
            (q << 30) | (size << 22) | (rn << 5) | rd)


def shrn2_op(lb, shift, rn, rd):
    """SHRN2（q=1）：imm = 16*lb - shift，结果写入高 64 位。"""
    return 0x4F008400 | ((16 * lb - shift) << 16) | (rn << 5) | rd


def dup_scalar(q, lb, rn, rd):
    p = {1: 0, 2: 1, 4: 2, 8: 3}[lb]
    imm5 = 1 << p
    return 0x0E000000 | (q << 30) | (imm5 << 16) | (3 << 10) | (rn << 5) | rd


def dup_elem(q, lb, rn, idx, rd):
    p = {1: 0, 2: 1, 4: 2, 8: 3}[lb]
    imm5 = (1 << p) | (idx << (p + 1))
    return 0x0E000000 | (q << 30) | (imm5 << 16) | (1 << 10) | (rn << 5) | rd


def tbl_op(nregs, rn, rm, rd, q=1, tbx=0):
    return (0x0E000000 | (q << 30) | (tbx << 12) | ((nregs - 1) << 13) |
            (rm << 16) | (rn << 5) | rd)


def tbx_op(nregs, rn, rm, rd, q=1):
    return tbl_op(nregs, rn, rm, rd, q, 1)


def sshl_op(u, q, lb, rn, rm, rd):
    return (0x0E204400 | (u << 29) | (q << 30) | ({1: 0, 2: 1, 4: 2, 8: 3}[lb] << 22) |
            (rm << 16) | (rn << 5) | rd)


def zip_op(q, lb, rn, rm, rd, is2=True):
    return (0x0E000000 | (q << 30) | ({1: 0, 2: 1, 4: 2, 8: 3}[lb] << 22) |
            (rm << 16) | (0x7800 if is2 else 0x3800) | (rn << 5) | rd)


def rev_op(op, q, rn, rd):
    base = {"rev16": 0x0E201800, "rev32": 0x2E600800, "rev64": 0x0EA00800}[op]
    size = {"rev16": 0, "rev32": 1, "rev64": 2}[op]
    return base | (q << 30) | (size << 22) | (rn << 5) | rd


def addsubmul_op(op, q, lb, rn, rm, rd):
    base = 0x0E209C00 if op == "mul" else 0x0E208400
    u = 1 if op == "sub" else 0
    return (base | (u << 29) | (q << 30) | ({1: 0, 2: 1, 4: 2, 8: 3}[lb] << 22) |
            (rm << 16) | (rn << 5) | rd)


def gaps():
    """已知内核缺陷探针：每条对应 docs/research/simd-diff.md 的缺陷编号。"""
    gd = os.path.join(OUT, "gap")
    os.makedirs(gd, exist_ok=True)

    def base(name):
        p = Prog(name, outdir=gd)
        p.lines += ["movz x10, #0x2000"]
        return p

    def pat(p, addr_off, w0, w1):
        p.ins(f"movz x1, #{hex(w0 & 0xFFFF)}")
        p.ins(f"movk x1, #{hex((w0 >> 16) & 0xFFFF)}, lsl #16")
        p.ins(f"movk x1, #{hex((w0 >> 32) & 0xFFFF)}, lsl #32")
        p.ins(f"movk x1, #{hex((w0 >> 48) & 0xFFFF)}, lsl #48")
        p.ins(f"str x1, [x10, #{addr_off}]")
        p.ins(f"movz x2, #{hex(w1 & 0xFFFF)}")
        p.ins(f"movk x2, #{hex((w1 >> 16) & 0xFFFF)}, lsl #16")
        p.ins(f"movk x2, #{hex((w1 >> 32) & 0xFFFF)}, lsl #32")
        p.ins(f"movk x2, #{hex((w1 >> 48) & 0xFFFF)}, lsl #48")
        p.ins(f"str x2, [x10, #{addr_off + 8}]")

    P = 0x0807060504030201
    Q = 0xF0F0F0F0F0F0F0F0

    # ---------- 第二步：ZIP/REV/ADD/SUB/MUL 内核缺失探针 ----------
    p = base("gap_zip"); pat(p, 0, P, Q)
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(zip_op(1, 1, 1, 0, 2), "zip1 v2.16b, v1.16b, v0.16b（内核未实现）")
    p.mark(); p.finish()
    p = base("gap_rev"); pat(p, 0, P, Q)
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(rev_op("rev16", 1, 0, 1), "rev16 v1.16b, v0.16b（内核未实现）")
    p.mark(); p.finish()
    p = base("gap_addsubmul"); pat(p, 0, P, Q)
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(addsubmul_op("add", 1, 1, 1, 0, 2), "add v2.16b, v1.16b, v0.16b（内核未实现）")
    p.mark(); p.finish()


    # G0a：SSHL 非字节 lane——内核逐字节移位，架构按元素（移位量取元素低字节）
    p = base("gap_sshl_h"); pat(p, 0, 0x00010002000300040005000600070008,
                             0x0000000200000001FFFFFFFFFFFFFFFE)
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(ld1(1, 1, 1, 10, 1), "ld1 {v1.16b}, [x10]（Vm 半字：2,1,-1,-2）")
    p.word(sshl_op(0, 1, 2, 0, 1, 2), "sshl v2.8h, v0.8h, v1.8h")
    p.mark(); p.finish()

    # G0b：TBL Q=0 目的高 64 位——内核保留，架构清零
    p = base("gap_tbl_q0"); pat(p, 0, P, Q)
    p.word(ld1(1, 1, 1, 10, 2), "ld1 {v2.16b}, [x10]（目的预置脏上半）")
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]（表）")
    p.word(ld1(0, 1, 1, 10, 1), "ld1 {v1.8b}, [x10]（索引）")
    p.word(tbl_op(1, 0, 1, 2, q=0), "tbl v2.8b, {v0.8b}, v1.8b（Q=0）")
    p.mark(); p.finish()

    # G1：CNT Q=0 目的高 64 位——内核保留，架构清零
    p = base("gap_cnt_q0"); pat(p, 0, P, Q)
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(ld1(1, 1, 1, 10, 1), "ld1 {v1.16b}, [x10]（v1 预置脏上半）")
    p.word(cnt(0, 0, 1), "cnt v1.8b, v0.8b（Q=0）"); p.mark(); p.finish()

    # G2：BIT Q=0 同上
    p = base("gap_bit_q0"); pat(p, 0, P, Q)
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(ld1(1, 1, 1, 10, 1), "ld1 {v1.16b}, [x10]（预置脏 v1 上半）")
    p.word(bit(0, 0, 0, 1), "bit v1.8b, v0.8b, v0.8b（Q=0）")
    p.mark(); p.finish()

    # G3：EXT 索引译码错位（内核取 bits15:12，架构 bits14:11）
    p = base("gap_ext_index"); pat(p, 0, P, Q)
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(ext(1, 8, 0, 0, 1), "ext v1.16b, v0.16b, v0.16b, #8"); p.mark(); p.finish()

    # G4：MAXP 多对布局（内核交错，架构前后半）
    p = base("gap_maxp_layout"); pat(p, 0, 0x1111111111111111, 0x2222222222222222)
    pat(p, 16, 0x8000000080000000, 0x7FFFFFFF7FFFFFFF)
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(ld1(1, 1, 1, 10, 1), "ld1 {v1.16b}, [x10,#16]")
    p.word(maxminp(0, 1, 4, False, 0, 1, 2), "smaxp v2.4s, v0.4s, v1.4s"); p.mark(); p.finish()

    # G5：CMEQ/CMHS 寄存器版权掩码过紧（Rm>=8、size!=0 被拒）
    p = base("gap_cmeq_mask"); pat(p, 0, P, Q)
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(cmeqr(1, 1, 0, 8, 2), "cmeq v2.16b, v0.16b, v8.16b（rm=8，内核门拒）")
    p.word(cmhs(1, 2, 0, 1, 3), "cmhs v3.8h, v0.8h, v1.8h（size=01，内核门拒）")
    p.mark(); p.finish()

    # G6：BIT 掩码过紧（Rn>=4 被拒）
    p = base("gap_bit_rn"); pat(p, 0, P, Q)
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(bit(1, 8, 0, 2), "bit v2.16b, v8.16b, v0.16b（rn=8，内核门拒）")
    p.mark(); p.finish()

    # G7：LD1 多寄存器 Q=0 载入（内核只写首寄存器）
    p = base("gap_ld1_q0_multi"); pat(p, 0, P, Q)
    p.word(ld1(1, 1, 1, 10, 2), "ld1 {v2.16b}, [x10]（预置脏 v2）")
    p.word(ld1(1, 1, 1, 10, 3), "ld1 {v3.16b}, [x10]（预置脏 v3）")
    p.word(ld1(1, 0, 2, 10, 2), "ld1 {v2.8b,v3.8b}, [x10]（Q=0 多寄存器）")
    p.mark(); p.finish()

    # G8：LD1/ST1 后变址字节排列（bits11:10=00，内核门要求 11）
    p = base("gap_post_byte"); pat(p, 0, P, Q)
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(ld1(1, 0, 1, 10, 1) | 0x00800000 | (31 << 16),
           "ld1 {v1.8b}, [x10], #8（官方字节后变址：bits11:10=00）")
    p.mark(); p.finish()

    # G9：USHR/SHRN 非字节 size 译码（内核误用 bits23:22）
    p = base("gap_shift_size"); pat(p, 0, P, Q)
    p.word(ld1(1, 1, 1, 10, 0), "ld1 {v0.16b}, [x10]")
    p.word(shr(1, 1, 16, 3, 0, 1), "ushr v1.8h, v0.8h, #3")
    p.word(shrn(2, 4, 0, 2), "shrn v2.4h, v0.4s, #4")
    p.mark(); p.finish()

    # G10：SIMD regoff SXTX(opt=7) 被内核拒
    p = base("gap_regoff_sxtx"); pat(p, 0, P, Q)
    p.ins("movz x3, #8")
    p.word(ldur_stur(0, 3, 0, 10, 0, 0, regoff=True, opt=7, sh=0, rm=3),
           "ldr q0, [x10, x3, sxtx]（opt=7，内核门拒）")
    p.mark(); p.finish()


if __name__ == "__main__":
    main()
    gaps()
