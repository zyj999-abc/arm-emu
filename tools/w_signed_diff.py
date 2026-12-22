#!/usr/bin/env python3
"""w_signed_diff.py — 波40：W 形有符号/移位/标志指令的 Unicorn 金标准全量差分审计

背景：波39 修复 `SDIV W` 缺符号扩展后，仅审了 SDIV 一条。本工具以独立第三方
Unicorn 2.x 为金标，对 32 位（W）有符号相关指令做随机差分扫描，覆盖：
  SDIV/UDIV、ADD/SUB（寄存器移位/立即数/扩展寄存器三式，含 ADDS/SUBS）、
  ADC/SBC/ADCS/SBCS、MUL/MNEG、可变移位 LSLV/LSRV/ASRV/RORV、
  SBFM/UBFM/BFM（含 ASR/LSR/LSL 别名）、EXTR、SMULL/UMULL/SMADDL/UMADDL/
  SMSUBL/UMSUBL、CMP/CMN/TST、MOVZ/MOVK/MOVN。
每族同时跑 X 形作对照。NZCV 通过架构级 `MSR NZCV`/`MRS NZCV` 注入与读回，
避免两侧标志寄存器表示差异。

编码保真度：所有编码器在 --enc-selftest 下与 clang --target=aarch64 汇编
产物逐字对拍（build/w40_enc.S/o 由该汇编生成）。

用法：python3 tools/w_signed_diff.py [--lib build/libarmemu.so] [--rounds N]
      [--seed S] [--filter substr] [--show K]
返回 0 全一致；发现分歧打印前 K 条并返回 1。
"""
import argparse
import ctypes
import os
import random
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))

BASE = 0x1000
MEMSZ = 1 << 16
RD = 20          # 目标目的寄存器（避开操作数 x1..x6 与标志通道 x0/x30）
FLAG_IN = 0      # MSR NZCV 的源
FLAG_OUT = 30    # MRS NZCV 的目的

# ---------------------------------------------------------------- 编码器
# 固定操作数基准字（clang --target=aarch64-linux-gnu 汇编，见 build/w40_enc.o）：
#   指令统一为 op w/x20, w/x1, w/x2[, w/x3] 形式。
REF_ENC = {
    "add_w": 0x0B020034, "add_x": 0x8B020034,
    "sub_w": 0x4B020034, "adds_w": 0x2B020034, "subs_w": 0x6B020034,
    "orr_w_ror": 0x2AC21434,
    "sdiv_w": 0x1AC20C34, "sdiv_x": 0x9AC20C34,
    "udiv_w": 0x1AC20834, "udiv_x": 0x9AC20834,
    "add_w_lsl3": 0x0B020C34, "add_w_asr4": 0x0B821034, "add_w_lsr7": 0x0B421C34,
    "add_w_sxth2": 0x0B22A834, "add_w_sxtw3": 0x0B22CC34, "add_w_uxtb1": 0x0B220434,
    "add_w_imm": 0x11048C34, "add_w_imm_lsl12": 0x11448C34, "adds_w_imm": 0x312AF034,
    "movz_w": 0x52824694, "movz_x": 0xD2824694,
    "movk_w": 0x72AACF14, "movk_x": 0xF2D579B4,
    "movn_w": 0x12822234, "movn_x": 0x92844454,
    "adc_w": 0x1A020034, "adcs_w": 0x3A020034, "sbc_w": 0x5A020034,
    "sbcs_w": 0x7A020034, "adc_x": 0x9A020034, "adcs_x": 0xBA020034,
    "mul_w": 0x1B027C34, "mul_x": 0x9B027C34,
    "mneg_w": 0x1B02FC34, "mneg_x": 0x9B02FC34,
    "smull": 0x9B227C34, "umull": 0x9BA27C34,
    "smaddl": 0x9B220C34, "umaddl": 0x9BA20C34,
    "smsubl": 0x9B228C34, "umsubl": 0x9BA28C34,
    "cmp_w": 0x6B02003F, "cmn_w": 0x2B02003F, "cmp_x": 0xEB02003F, "cmn_x": 0xAB02003F,
    "cmp_w_imm": 0x7100143F, "cmn_w_imm": 0x3100143F,
    "cmp_x_imm": 0xF100143F, "cmn_x_imm": 0xB100143F,
    "tst_w": 0x6A02003F, "tst_x_imm": 0xF240083F,
    "lslv_w": 0x1AC22034, "lsrv_w": 0x1AC22434, "asrv_w": 0x1AC22834,
    "rorv_w": 0x1AC22C34, "lslv_x": 0x9AC22034, "asrv_x": 0x9AC22834,
    "ubfx_w": 0x53032434, "sbfx_w": 0x13032434, "bfxil_w": 0x33032434,
    "lsr_w": 0x53007C34, "asr_w": 0x13007C34,
    "extr_w": 0x13821434, "extr_x": 0x93C21434,
}


def addsub_reg(sf, op, s, shift, rm, imm6, rn, rd):
    return (sf << 31) | (op << 30) | (s << 29) | 0x0B000000 | (shift << 22) | \
           (rm << 16) | (imm6 << 10) | (rn << 5) | rd


def addsub_ext(sf, op, s, opt, rm, imm3, rn, rd):
    return (sf << 31) | (op << 30) | (s << 29) | 0x0B200000 | (opt << 13) | \
           (rm << 16) | (imm3 << 10) | (rn << 5) | rd


def addsub_imm(sf, op, s, sh, imm12, rn, rd):
    return (sf << 31) | (op << 30) | (s << 29) | 0x11000000 | (sh << 22) | \
           (imm12 << 10) | (rn << 5) | rd


def movz(sf, rd, imm, hw):
    return (0xD2800000 if sf else 0x52800000) | (hw << 21) | (imm << 5) | rd


def movk(sf, rd, imm, hw):
    return (0xF2800000 if sf else 0x72800000) | (hw << 21) | (imm << 5) | rd


def movn(sf, rd, imm, hw):
    return (0x92800000 if sf else 0x12800000) | (hw << 21) | (imm << 5) | rd


def adc_sbc(sf, opc, rm, rn, rd):
    return (sf << 31) | (opc << 29) | 0x1A000000 | (rm << 16) | (rn << 5) | rd


def mul_mneg(sf, rm, rn, rd, neg):
    return (sf << 31) | (0x1B00FC00 if neg else 0x1B007C00) | (rm << 16) | \
           (rn << 5) | rd


def mul_addl(kind, rm, rn, ra, rd):
    base = {"smull": 0x9B200000, "umull": 0x9BA00000, "smaddl": 0x9B200000,
            "umaddl": 0x9BA00000, "smsubl": 0x9B208000, "umsubl": 0x9BA08000}[kind]
    return base | ((ra & 31) << 10) | (rm << 16) | (rn << 5) | rd


def var_shift(sf, op, rm, rn, rd):
    return (sf << 31) | 0x1AC22000 | (op << 10) | (rm << 16) | (rn << 5) | rd


def bitfield(opc, sf, imr, ims, rn, rd):
    return (sf << 31) | (opc << 29) | 0x13000000 | (sf << 22) | (imr << 16) | \
           (ims << 10) | (rn << 5) | rd


def extr(sf, rm, imr, rn, rd):
    return (sf << 31) | 0x13800000 | (sf << 22) | (rm << 16) | (imr << 10) | \
           (rn << 5) | rd


def logical_reg(sf, opc, shift, rm, imm6, rn, rd):
    return (sf << 31) | (opc << 29) | 0x0A000000 | (shift << 22) | (rm << 16) | \
           (imm6 << 10) | (rn << 5) | rd


ENC_FN = {
    "add_w": lambda: addsub_reg(0, 0, 0, 0, 2, 0, 1, RD),
    "add_x": lambda: addsub_reg(1, 0, 0, 0, 2, 0, 1, RD),
    "sub_w": lambda: addsub_reg(0, 1, 0, 0, 2, 0, 1, RD),
    "adds_w": lambda: addsub_reg(0, 0, 1, 0, 2, 0, 1, RD),
    "subs_w": lambda: addsub_reg(0, 1, 1, 0, 2, 0, 1, RD),
    "orr_w_ror": lambda: logical_reg(0, 1, 3, 2, 5, 1, RD),
    "sdiv_w": lambda: 0x1AC00C00 | (2 << 16) | (1 << 5) | RD,
    "sdiv_x": lambda: 0x9AC00C00 | (2 << 16) | (1 << 5) | RD,
    "udiv_w": lambda: 0x1AC00800 | (2 << 16) | (1 << 5) | RD,
    "udiv_x": lambda: 0x9AC00800 | (2 << 16) | (1 << 5) | RD,
    "add_w_lsl3": lambda: addsub_reg(0, 0, 0, 0, 2, 3, 1, RD),
    "add_w_asr4": lambda: addsub_reg(0, 0, 0, 2, 2, 4, 1, RD),
    "add_w_lsr7": lambda: addsub_reg(0, 0, 0, 1, 2, 7, 1, RD),
    "add_w_sxth2": lambda: addsub_ext(0, 0, 0, 5, 2, 2, 1, RD),
    "add_w_sxtw3": lambda: addsub_ext(0, 0, 0, 6, 2, 3, 1, RD),
    "add_w_uxtb1": lambda: addsub_ext(0, 0, 0, 0, 2, 1, 1, RD),
    "add_w_imm": lambda: addsub_imm(0, 0, 0, 0, 0x123, 1, RD),
    "add_w_imm_lsl12": lambda: addsub_imm(0, 0, 0, 1, 0x123, 1, RD),
    "adds_w_imm": lambda: addsub_imm(0, 0, 1, 0, 0xABC, 1, RD),
    "movz_w": lambda: movz(0, RD, 0x1234, 0), "movz_x": lambda: movz(1, RD, 0x1234, 0),
    "movk_w": lambda: movk(0, RD, 0x5678, 1), "movk_x": lambda: movk(1, RD, 0xABCD, 2),
    "movn_w": lambda: movn(0, RD, 0x1111, 0), "movn_x": lambda: movn(1, RD, 0x2222, 0),
    "adc_w": lambda: adc_sbc(0, 0, 2, 1, RD), "adcs_w": lambda: adc_sbc(0, 1, 2, 1, RD),
    "sbc_w": lambda: adc_sbc(0, 2, 2, 1, RD), "sbcs_w": lambda: adc_sbc(0, 3, 2, 1, RD),
    "adc_x": lambda: adc_sbc(1, 0, 2, 1, RD), "adcs_x": lambda: adc_sbc(1, 1, 2, 1, RD),
    "mul_w": lambda: mul_mneg(0, 2, 1, RD, 0), "mul_x": lambda: mul_mneg(1, 2, 1, RD, 0),
    "mneg_w": lambda: mul_mneg(0, 2, 1, RD, 1), "mneg_x": lambda: mul_mneg(1, 2, 1, RD, 1),
    "smull": lambda: mul_addl("smull", 2, 1, 31, RD),
    "umull": lambda: mul_addl("umull", 2, 1, 31, RD),
    "smaddl": lambda: mul_addl("smaddl", 2, 1, 3, RD),
    "umaddl": lambda: mul_addl("umaddl", 2, 1, 3, RD),
    "smsubl": lambda: mul_addl("smsubl", 2, 1, 3, RD),
    "umsubl": lambda: mul_addl("umsubl", 2, 1, 3, RD),
    "cmp_w": lambda: addsub_reg(0, 1, 1, 0, 2, 0, 1, 31),
    "cmn_w": lambda: addsub_reg(0, 0, 1, 0, 2, 0, 1, 31),
    "cmp_x": lambda: addsub_reg(1, 1, 1, 0, 2, 0, 1, 31),
    "cmn_x": lambda: addsub_reg(1, 0, 1, 0, 2, 0, 1, 31),
    "cmp_w_imm": lambda: addsub_imm(0, 1, 1, 0, 5, 1, 31),
    "cmn_w_imm": lambda: addsub_imm(0, 0, 1, 0, 5, 1, 31),
    "cmp_x_imm": lambda: addsub_imm(1, 1, 1, 0, 5, 1, 31),
    "cmn_x_imm": lambda: addsub_imm(1, 0, 1, 0, 5, 1, 31),
    "tst_w": lambda: logical_reg(0, 3, 0, 2, 0, 1, 31),
    "tst_x_imm": lambda: 0xF240083F,
    "lslv_w": lambda: var_shift(0, 0, 2, 1, RD), "lsrv_w": lambda: var_shift(0, 1, 2, 1, RD),
    "asrv_w": lambda: var_shift(0, 2, 2, 1, RD), "rorv_w": lambda: var_shift(0, 3, 2, 1, RD),
    "lslv_x": lambda: var_shift(1, 0, 2, 1, RD), "asrv_x": lambda: var_shift(1, 2, 2, 1, RD),
    "ubfx_w": lambda: bitfield(2, 0, 3, 9, 1, RD),
    "sbfx_w": lambda: bitfield(0, 0, 3, 9, 1, RD),
    "bfxil_w": lambda: bitfield(1, 0, 3, 9, 1, RD),
    "lsr_w": lambda: bitfield(2, 0, 0, 31, 1, RD),
    "asr_w": lambda: bitfield(0, 0, 0, 31, 1, RD),
    "extr_w": lambda: extr(0, 2, 5, 1, RD), "extr_x": lambda: extr(1, 2, 5, 1, RD),
}


def enc_selftest():
    bad = []
    for name, want in REF_ENC.items():
        got = ENC_FN[name]()
        if got != want:
            bad.append((name, hex(want), hex(got)))
    return bad


# ---------------------------------------------------------------- 运行器
class Emu:
    def __init__(self, path):
        self.lib = ctypes.CDLL(path)
        L = self.lib
        L.emu64_new.restype = ctypes.c_void_p
        L.emu64_new.argtypes = [ctypes.c_size_t]
        L.emu64_free.argtypes = [ctypes.c_void_p]
        L.emu64_load.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t,
                                 ctypes.c_uint64]
        L.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64]
        L.emu64_reg.restype = ctypes.c_uint64
        L.emu64_reg.argtypes = [ctypes.c_void_p, ctypes.c_int]
        L.emu64_set_reg.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_uint64]
        L.emu64_nzcv.restype = ctypes.c_uint32
        L.emu64_nzcv.argtypes = [ctypes.c_void_p]
        L.emu64_pc.restype = ctypes.c_uint64
        L.emu64_pc.argtypes = [ctypes.c_void_p]
        L.emu64_last_error.restype = ctypes.c_int
        L.emu64_last_error.argtypes = [ctypes.c_void_p]

    def run(self, prog, regs, flags):
        blob = b"".join(w.to_bytes(4, "little") for w in prog)
        e = self.lib.emu64_new(MEMSZ)
        if self.lib.emu64_load(e, blob, len(blob), BASE) != 0:
            raise RuntimeError("load failed")
        for i, v in regs.items():
            self.lib.emu64_set_reg(e, i, v)
        self.lib.emu64_set_reg(e, FLAG_IN, (flags & 0xF) << 28)
        rc = self.lib.emu64_run(e, BASE, len(prog))
        out = [self.lib.emu64_reg(e, i) for i in range(31)]
        nzcv = self.lib.emu64_nzcv(e)
        pc = self.lib.emu64_pc(e)
        err = self.lib.emu64_last_error(e)
        self.lib.emu64_free(e)
        return {"rc": rc, "regs": out, "nzcv": nzcv, "pc": pc, "err": err}


def uc_run(prog, regs, flags):
    from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
    from unicorn.arm64_const import UC_ARM64_REG_NZCV, UC_ARM64_REG_PC, \
        UC_ARM64_REG_X0
    blob = b"".join(w.to_bytes(4, "little") for w in prog)
    mu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    mu.mem_map(0, MEMSZ)
    mu.mem_write(BASE, blob)
    mu.reg_write(UC_ARM64_REG_PC, BASE)
    mu.reg_write(UC_ARM64_REG_NZCV, (flags & 0xF) << 28)
    for i, v in regs.items():
        mu.reg_write(UC_ARM64_REG_X0 + i, v)
    try:
        mu.emu_start(BASE, BASE + len(blob), count=len(prog))
        err = 0
    except Exception as ex:  # noqa: BLE001
        err = str(ex)
    out = [mu.reg_read(_XREGS[i]) for i in range(31)]
    nzcv = mu.reg_read(UC_ARM64_REG_NZCV) >> 28
    pc = mu.reg_read(UC_ARM64_REG_PC)
    return {"rc": 0 if err == 0 else -1, "regs": out, "nzcv": nzcv & 0xF,
            "pc": pc, "err": err}


MSR_NZCV = 0xD51B4200 | FLAG_IN     # msr nzcv, x0
MRS_NZCV = 0xD53B4200 | FLAG_OUT    # mrs x30, nzcv


def _mk_xregs():
    from unicorn.arm64_const import UC_ARM64_REG_X0
    import unicorn.arm64_const as A
    regs = [UC_ARM64_REG_X0 + i for i in range(29)]
    regs.append(A.UC_ARM64_REG_X29)
    regs.append(A.UC_ARM64_REG_X30)
    return regs


_XREGS = None

# ---------------------------------------------------------------- 用例生成
EDGE32 = [0, 1, 2, 3, 0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFFFF,
          0xFFFFFFFE, 0x12345678, 0xDEADBEEF, 0x40000000, 0xC0000000]
EDGE64 = EDGE32 + [0x100000000, 0x7FFFFFFFFFFFFFFF, 0x8000000000000000,
                   0xFFFFFFFFFFFFFFFF, 0x123456789ABCDEF0]


def _bitmask_len(imms, sf):
    """复刻 core/arm64.c 的 len 推导（N=sf）。"""
    inv = (~imms) & 0x3F
    for i in range(6 if sf else 5, -1, -1):
        bit = sf if i == 6 else (inv >> i) & 1
        if bit:
            return i
    return -1


def _valid_imms(sf):
    out = []
    for imms in range(64):
        ln = _bitmask_len(imms, sf)
        if ln < 1:
            continue
        levels = (1 << ln) - 1
        if (imms & levels) == levels:
            continue
        out.append(imms)
    return out


def val(rng, sf):
    pool = EDGE64 if sf else EDGE32
    r = rng.random()
    if r < 0.4:
        return rng.choice(pool) & 0xFFFFFFFFFFFFFFFF
    if r < 0.75:
        return rng.getrandbits(32) & 0xFFFFFFFFFFFFFFFF
    return rng.getrandbits(64) & 0xFFFFFFFFFFFFFFFF


def make_case(family, rng):
    """返回 (prog_words, regs_init, flags_init)；prog 末尾为 mrs x30,nzcv。"""
    sf = family["sf"]
    rn, rm = rng.randint(1, 6), rng.randint(1, 6)
    while rm == rn:
        rm = rng.randint(1, 6)
    a, b = val(rng, sf), val(rng, sf)
    regs = {rn: a, rm: b}
    fl = rng.randint(0, 15)
    kind = family["kind"]
    if kind == "sdiv":
        w = (sf << 31) | 0x1AC00C00 | (rm << 16) | (rn << 5) | RD
    elif kind == "udiv":
        w = (sf << 31) | 0x1AC00800 | (rm << 16) | (rn << 5) | RD
    elif kind == "addsub_reg":
        # W 形 LSL/LSR/ASR 的 imm6 >= 宽度为 UNDEFINED（Unicorn 直接异常），只取合法域
        w = addsub_reg(sf, family["op"], family["s"], rng.randint(0, 2),
                       rm, rng.randrange(64 if sf else 32), rn, RD)
    elif kind == "addsub_ext":
        # 扩展寄存器移位量合法域 0..4（imm3>4 为 UNDEFINED）
        w = addsub_ext(sf, family["op"], family["s"], rng.randint(0, 7),
                       rm, rng.randrange(5), rn, RD)
    elif kind == "addsub_imm":
        w = addsub_imm(sf, family["op"], family["s"], rng.randint(0, 1),
                       rng.randint(0, 4095), rn, RD)
    elif kind == "adc_sbc":
        w = adc_sbc(sf, family["opc"], rm, rn, RD)
    elif kind == "mul":
        w = mul_mneg(sf, rm, rn, RD, 0)
    elif kind == "mneg":
        w = mul_mneg(sf, rm, rn, RD, 1)
    elif kind == "mul_addl":
        ra = rng.randint(1, 6)
        while ra in (rn, rm):
            ra = rng.randint(1, 6)
        regs[ra] = val(rng, sf)
        w = mul_addl(family["ma"], rm, rn, ra, RD)
    elif kind == "var_shift":
        w = var_shift(sf, family["vop"], rm, rn, RD)
    elif kind == "bitfield":
        wd = 64 if sf else 32
        w = bitfield(family["bopc"], sf, rng.randrange(wd), rng.randrange(wd),
                     rn, RD)
    elif kind == "extr":
        w = extr(sf, rm, rng.randint(0, 63), rn, RD)
        wd = 64 if sf else 32
        w = (w & ~(0x3F << 10)) | (rng.randrange(wd) << 10)
    elif kind == "cmp_reg":
        w = addsub_reg(sf, family["op"], 1, rng.randint(0, 2), rm,
                       rng.randrange(64 if sf else 32), rn, 31)
    elif kind == "cmp_imm":
        w = addsub_imm(sf, family["op"], 1, rng.randint(0, 1),
                       rng.randint(0, 4095), rn, 31)
    elif kind == "tst_reg":
        w = logical_reg(sf, 3, rng.randint(0, 3), rm,
                        rng.randrange(64 if sf else 32), rn, 31)
    elif kind == "tst_imm":
        # TST 立即数（ANDS Rd=31）：仅生成 DecodeBitMasks 合法域，避免 UNDEFINED
        wd = 64 if sf else 32
        imms = rng.choice(_valid_imms(sf))
        immr = rng.randrange(64)
        w = (sf << 31) | (3 << 29) | 0x12000000 | (sf << 22) | \
            (immr << 16) | (imms << 10) | (rn << 5) | 31
    elif kind == "movz":
        w = movz(sf, RD, rng.randrange(65536), rng.randrange(4 if sf else 2))
    elif kind == "movk":
        regs[RD] = val(rng, sf)
        w = movk(sf, RD, rng.randrange(65536), rng.randrange(4 if sf else 2))
    elif kind == "movn":
        w = movn(sf, RD, rng.randrange(65536), rng.randrange(4 if sf else 2))
    else:
        raise ValueError(kind)
    return [MSR_NZCV, w, MRS_NZCV], regs, fl


def directed_cases():
    """确定性边界用例：(family_name, word, regs, flags)"""
    C = []

    def add(fam, w, regs, fl=0):
        C.append((fam, w, regs, fl))

    # SDIV W：INT_MIN/-1、负/正、除零
    add("sdiv_w", 0x1AC00C00 | (4 << 16) | (1 << 5) | RD,
        {1: 0x80000000, 4: 0xFFFFFFFF})
    add("sdiv_w", 0x1AC00C00 | (2 << 16) | (1 << 5) | RD, {1: 0x80000001, 2: 10})
    add("sdiv_w", 0x1AC00C00 | (2 << 16) | (1 << 5) | RD, {1: 123, 2: 0})
    add("sdiv_w", 0x1AC00C00 | (2 << 16) | (1 << 5) | RD, {1: 0xFFFFFFF9, 2: 0xFFFFFFFE})
    # UDIV W：0xFFFFFFFF/2、除零
    add("udiv_w", 0x1AC00800 | (2 << 16) | (1 << 5) | RD, {1: 0xFFFFFFFF, 2: 2})
    add("udiv_w", 0x1AC00800 | (2 << 16) | (1 << 5) | RD, {1: 5, 2: 0})
    # ADD/SUB W 进位/借位/溢出边界
    add("adds_reg_w", addsub_reg(0, 0, 1, 0, 2, 0, 1, RD), {1: 0xFFFFFFFF, 2: 1})
    add("subs_reg_w", addsub_reg(0, 1, 1, 0, 2, 0, 1, RD), {1: 0, 2: 1})
    add("add_reg_w", addsub_reg(0, 0, 0, 2, 2, 31, 1, RD),
        {1: 0x80000001, 2: 0x80000000})
    add("adds_reg_w", addsub_reg(0, 0, 1, 0, 2, 0, 1, RD), {1: 0x7FFFFFFF, 2: 1})
    add("subs_ext_w", addsub_ext(0, 1, 1, 6, 2, 3, 1, RD), {1: 0x80000000, 2: 1})
    # ADC/SBC W：cin=0/1、回绕
    add("adcs_w", adc_sbc(0, 1, 2, 1, RD), {1: 0xFFFFFFFF, 2: 1}, 2)
    add("adcs_w", adc_sbc(0, 1, 2, 1, RD), {1: 0xFFFFFFFE, 2: 1}, 2)
    add("sbcs_w", adc_sbc(0, 3, 2, 1, RD), {1: 0, 2: 1}, 2)
    add("sbcs_w", adc_sbc(0, 3, 2, 1, RD), {1: 0, 2: 0xFFFFFFFF}, 2)
    add("adc_w", adc_sbc(0, 0, 2, 1, RD), {1: 0xFFFFFFFF, 2: 0}, 2)
    add("sbc_w", adc_sbc(0, 2, 2, 1, RD), {1: 0xFFFFFFFF, 2: 0}, 2)
    # MUL/MNEG W 截断
    add("mul_w", mul_mneg(0, 2, 1, RD, 0), {1: 0x10001, 2: 0x10001})
    add("mneg_w", mul_mneg(0, 2, 1, RD, 1), {1: 0x80000000, 2: 1})
    # 可变移位 W：amt>=32 / 63
    for op, nm in [(0, "lslv_w"), (1, "lsrv_w"), (2, "asrv_w"), (3, "rorv_w")]:
        for amt in (32, 63):
            add(nm, var_shift(0, op, 2, 1, RD), {1: 0x80000001, 2: amt})
    # 位域 W：LSR/ASR 别名、顶格符号扩展、插入别名
    add("ubfm_w", bitfield(2, 0, 0, 31, 1, RD), {1: 0x80000001})
    add("sbfm_w", bitfield(0, 0, 0, 31, 1, RD), {1: 0x80000001})
    add("sbfm_w", bitfield(0, 0, 25, 24, 1, RD), {1: 0x80000001})
    add("ubfm_w", bitfield(2, 0, 29, 6, 1, RD), {1: 0xFF})
    add("sbfm_w", bitfield(0, 0, 29, 6, 1, RD), {1: 0xFF})
    add("bfm_w", bitfield(1, 0, 29, 6, 1, RD), {1: 0xFF, RD: 0xFFFFFFFF})
    add("extr_w", extr(0, 2, 31, 1, RD), {1: 0x11111111, 2: 0x22222222})
    add("extr_w", extr(0, 2, 0, 1, RD), {1: 0x11111111, 2: 0x22222222})
    # SMULL/SMADDL：符号扩展 32→64
    add("smull_w", mul_addl("smull", 2, 1, 31, RD), {1: 0xFFFFFFFF, 2: 2})
    add("umull_w", mul_addl("umull", 2, 1, 31, RD), {1: 0xFFFFFFFF, 2: 0xFFFFFFFF})
    add("smaddl_w", mul_addl("smaddl", 2, 1, 3, RD), {1: 0xFFFFFFFF, 2: 2, 3: 1})
    # CMP/CMN/TST W 符号边界
    add("cmp_reg_w", addsub_reg(0, 1, 1, 0, 2, 0, 1, 31), {1: 5, 2: 5})
    add("cmp_reg_w", addsub_reg(0, 1, 1, 0, 2, 0, 1, 31), {1: 0x80000000, 2: 1})
    add("cmn_reg_w", addsub_reg(0, 0, 1, 0, 2, 0, 1, 31), {1: 0x7FFFFFFF, 2: 1})
    add("cmp_imm_w", addsub_imm(0, 1, 1, 0, 5, 1, 31), {1: 5})
    add("tst_reg_w", logical_reg(0, 3, 0, 2, 0, 1, 31), {1: 0xF0F0, 2: 0x0F0F})
    # MOVZ/MOVN/MOVK W 清零语义
    add("movz_w", movz(0, RD, 0x1234, 1), {})
    add("movn_w", movn(0, RD, 0, 0), {})
    add("movk_w", movk(0, RD, 0xABCD, 1), {RD: 0x12340000})
    return C


FAMILIES = []


def _reg(name, sf, kind, **kw):
    FAMILIES.append(dict(name=name, sf=sf, kind=kind, **kw))


for _sf, _s in [(0, "w"), (1, "x")]:
    _reg(f"sdiv_{_s}", _sf, "sdiv")
    _reg(f"udiv_{_s}", _sf, "udiv")
    for _op, _opn in [(0, "add"), (1, "sub")]:
        for _sflag, _sfn in [(0, ""), (1, "s")]:
            _reg(f"{_opn}{_sfn}_reg_{_s}", _sf, "addsub_reg", op=_op, s=_sflag)
            _reg(f"{_opn}{_sfn}_ext_{_s}", _sf, "addsub_ext", op=_op, s=_sflag)
            _reg(f"{_opn}{_sfn}_imm_{_s}", _sf, "addsub_imm", op=_op, s=_sflag)
    for _opc, _opcn in [(0, "adc"), (1, "adcs"), (2, "sbc"), (3, "sbcs")]:
        _reg(f"{_opcn}_{_s}", _sf, "adc_sbc", opc=_opc)
    _reg(f"mul_{_s}", _sf, "mul")
    _reg(f"mneg_{_s}", _sf, "mneg")
    for _ma in ["smull", "umull", "smaddl", "umaddl", "smsubl", "umsubl"]:
        _reg(f"{_ma}_{_s}", _sf, "mul_addl", ma=_ma)
    for _vop, _vopn in [(0, "lslv"), (1, "lsrv"), (2, "asrv"), (3, "rorv")]:
        _reg(f"{_vopn}_{_s}", _sf, "var_shift", vop=_vop)
    for _bopc, _bopcn in [(0, "sbfm"), (1, "bfm"), (2, "ubfm")]:
        _reg(f"{_bopcn}_{_s}", _sf, "bitfield", bopc=_bopc)
    _reg(f"extr_{_s}", _sf, "extr")
    _reg(f"cmp_reg_{_s}", _sf, "cmp_reg", op=1)
    _reg(f"cmn_reg_{_s}", _sf, "cmp_reg", op=0)
    _reg(f"cmp_imm_{_s}", _sf, "cmp_imm", op=1)
    _reg(f"cmn_imm_{_s}", _sf, "cmp_imm", op=0)
    _reg(f"tst_reg_{_s}", _sf, "tst_reg")
    _reg(f"tst_imm_{_s}", _sf, "tst_imm")
    _reg(f"movz_{_s}", _sf, "movz")
    _reg(f"movk_{_s}", _sf, "movk")
    _reg(f"movn_{_s}", _sf, "movn")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lib", default=os.path.join(ROOT, "build", "libarmemu.so"))
    ap.add_argument("--rounds", type=int, default=200)
    ap.add_argument("--seed", type=int, default=4040)
    ap.add_argument("--filter", default="")
    ap.add_argument("--show", type=int, default=12)
    ap.add_argument("--no-directed", action="store_true")
    args = ap.parse_args()

    global _XREGS
    _XREGS = _mk_xregs()

    bad_enc = enc_selftest()
    if bad_enc:
        print("编码器自检失败（与 clang 汇编基准不符）：")
        for n, w, g in bad_enc:
            print(f"  {n}: want {w} got {g}")
        return 2
    print(f"[enc-selftest] {len(REF_ENC)}/{len(REF_ENC)} 编码与 clang 基准一致")

    emu = Emu(args.lib)
    rng = random.Random(args.seed)
    fams = [f for f in FAMILIES if args.filter in f["name"]]
    total = mism = 0
    shown = 0
    per_fam = {}
    for fam in fams:
        fbad = 0
        cases = []
        if not args.no_directed:
            for fam_name, w, regs, fl in directed_cases():
                if fam_name == fam["name"]:
                    cases.append(("dir", w, regs, fl))
        for _ in range(args.rounds):
            prog, regs, fl = make_case(fam, rng)
            cases.append(("rnd", prog[1], regs, fl))
        for nm, w, regs, fl in cases:
            prog = [MSR_NZCV, w, MRS_NZCV]
            r = emu.run(prog, regs, fl)
            u = uc_run(prog, regs, fl)
            total += 1
            diff = None
            if isinstance(u["err"], str):
                diff = f"unicorn_err={u['err']}"
            elif r["err"] != 0:
                diff = f"emu_err={r['err']:#x} emu_rc={r['rc']} unicorn_ok"
            else:
                for i in range(31):
                    if r["regs"][i] != u["regs"][i]:
                        diff = f"x{i}: emu={r['regs'][i]:#018x} uc={u['regs'][i]:#018x}"
                        break
                if diff is None and r["nzcv"] != u["nzcv"]:
                    diff = f"nzcv: emu={r['nzcv']:#x} uc={u['nzcv']:#x}"
                if diff is None and r["pc"] != u["pc"]:
                    diff = f"pc: emu={r['pc']:#x} uc={u['pc']:#x}"
            if diff:
                mism += 1
                fbad += 1
                if shown < args.show:
                    shown += 1
                    print(f"[FAIL] {fam['name']} {nm} word={w:#010x} "
                          f"regs={ {k: hex(v) for k, v in regs.items()} } fl={fl:x} -> {diff}")
        per_fam[fam["name"]] = (len(cases), fbad)
        if fbad:
            print(f"  {fam['name']}: {fbad}/{len(cases)} 分歧")
    print(f"---- {total - mism}/{total} 用例与 Unicorn 一致；{len(fams)} 族")
    worst = sorted(per_fam.items(), key=lambda kv: -kv[1][1])[:8]
    print("分歧最多族：", ", ".join(f"{k}={v[1]}/{v[0]}" for k, v in worst if v[1]) or "无")
    return 1 if mism else 0


if __name__ == "__main__":
    sys.exit(main())
