#!/usr/bin/env python3
"""fpvec_diff.py — 波7a 标量 FP / 关键 NEON 的 Unicorn 金标准差分

对 core/arm64.c（解释器与 JIT 两种模式）逐条指令与 Unicorn 2.x 对拍：
同一份自包含程序（原始 .word 编码，无标签解析），比较 X0-X30、V0-V31、
NZCV、FPSR 与结果内存窗口。用于在接入 difftest/refmodel oracle 之前先验证
共享语义层（fenv/NaN/FPSR）的正确性。

用法：python3 tools/fpvec_diff.py [-v] [--filter substr]
日志：build/fpvec_diff.log（脚本自身打印摘要，重定向即可）。
"""
import ctypes
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)

import difftest  # noqa: E402  （触发 shim 构建；只读复用 run_c）

try:
    from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
    from unicorn.arm64_const import *
except ImportError as e:  # pragma: no cover
    raise SystemExit(f"需要 unicorn 2.x: {e}")

BASE = 0x1000
DATA = BASE + 0x800       # 常量池
RES = BASE + 0xC00        # 结果窗口（0x400）
MEMSZ = 1 << 20
XREGS = list(range(0, 31))          # x0..x30
SCR_X = 28                          # 通用临时 GPR


# ---------------------------------------------------------------- 迷你编码器
def _movz(rd, v):
    v &= (1 << 64) - 1
    out = []
    first = True
    for k in range(0, 64, 16):
        chunk = (v >> k) & 0xFFFF
        if first or chunk:
            out.append((0xD2800000 if first else 0xF2800000) |
                       ((k // 16) << 21) | (chunk << 5) | rd)
            first = False
    if not out:
        out.append(0xD2800000 | rd)     # movz x, #0
    return out


def ldr_x(rt, rn, off):
    assert off % 8 == 0 and 0 <= off < (1 << 21)
    return 0xF9400000 | ((off // 8) << 10) | (rn << 5) | rt


def str_x(rt, rn, off):
    assert off % 8 == 0 and 0 <= off < (1 << 21)
    return 0xF9000000 | ((off // 8) << 10) | (rn << 5) | rt


def ldr_w(rt, rn, off):
    assert off % 4 == 0 and 0 <= off < (1 << 19)
    return 0xB9400000 | ((off // 4) << 10) | (rn << 5) | rt


def str_w(rt, rn, off):
    assert off % 4 == 0 and 0 <= off < (1 << 19)
    return 0xB9000000 | ((off // 4) << 10) | (rn << 5) | rt


def ldr_b(rt, rn, off):
    return 0x39400000 | (off << 10) | (rn << 5) | rt


def str_b(rt, rn, off):
    return 0x39000000 | (off << 10) | (rn << 5) | rt


def ldr_d(rt, rn, off):
    assert off % 8 == 0 and 0 <= off < (1 << 21)
    return 0xFD400000 | ((off // 8) << 10) | (rn << 5) | rt


def str_d(rt, rn, off):
    assert off % 8 == 0 and 0 <= off < (1 << 21)
    return 0xFD000000 | ((off // 8) << 10) | (rn << 5) | rt


def ldr_s(rt, rn, off):
    assert off % 4 == 0 and 0 <= off < (1 << 19)
    return 0xBD400000 | ((off // 4) << 10) | (rn << 5) | rt


def str_s(rt, rn, off):
    assert off % 4 == 0 and 0 <= off < (1 << 19)
    return 0xBD000000 | ((off // 4) << 10) | (rn << 5) | rt


def ldr_q(rt, rn, off=0):
    assert off % 16 == 0 and 0 <= off < (1 << 22)
    return 0x3DC00000 | ((off // 16) << 10) | (rn << 5) | rt


def str_q(rt, rn, off=0):
    assert off % 16 == 0 and 0 <= off < (1 << 22)
    return 0x3D800000 | ((off // 16) << 10) | (rn << 5) | rt


def subs_w(rn, rm):
    return 0x6B000000 | (rm << 16) | (rn << 5) | 31


def subs_x(rn, rm):
    return 0xEB000000 | (1 << 31) | (rm << 16) | (rn << 5) | 31


# ---------------------------------------------------------------- 程序构造器
class P:
    """生成单程序字节块：代码在 BASE，常量池在 DATA，结果窗口在 RES。"""

    def __init__(self):
        self.code = []
        self.pool = bytearray()

    def w(self, word):
        self.code.append(word & 0xFFFFFFFF)

    def ws(self, words):
        for x in words:
            self.w(x)

    def const(self, raw):
        while len(self.pool) % 16:
            self.pool.append(0)
        addr = DATA + len(self.pool)
        self.pool += raw
        if len(self.pool) > 0x380:
            raise RuntimeError("常量池溢出")
        return addr

    def set_x(self, r, val):
        self.ws(_movz(r, val))

    def set_d(self, d, u64):
        self.set_x(SCR_X, u64)
        self.w(0x9E670000 | (SCR_X << 5) | d)          # fmov d, x

    def set_s(self, s, u32):
        self.set_x(SCR_X, u32)
        self.w(0x1E270000 | (SCR_X << 5) | s)          # fmov s, w

    def set_q(self, q, raw16):
        a = self.const(raw16)
        self.set_x(SCR_X, a)
        self.w(ldr_q(q, SCR_X))

    def _begin_res(self):
        if not getattr(self, "_res_ready", False):
            self.set_x(SCR_X, RES)
            self._res_ready = True

    def res_x(self, slot, r):
        self._begin_res()
        self.w(str_x(r, SCR_X, slot * 8))

    def res_w(self, slot, r):
        self._begin_res()
        self.w(str_w(r, SCR_X, slot * 4))

    def res_q(self, slot, q):
        self._begin_res()
        self.w(str_q(q, SCR_X, slot * 16))

    def res_d(self, d, slot=0):
        self._begin_res()
        self.w(0x9E660000 | (d << 5) | 29)              # fmov x29, d
        self.w(str_x(29, SCR_X, slot * 8))

    def res_s(self, s, slot=0):
        self._begin_res()
        self.w(0x1E260000 | (s << 5) | 29)              # fmov w29, s
        self.w(str_w(29, SCR_X, slot * 4))

    def finish(self):
        self.set_x(0, 0x18)                            # SYS_EXIT
        self.w(0xD4000001)                             # svc #0
        code_bytes = b"".join(struct.pack("<I", w) for w in self.code)
        pad = DATA - BASE - len(code_bytes)
        assert pad >= 0, f"代码超长 {len(code_bytes)}"
        blob = code_bytes + b"\x00" * pad + bytes(self.pool)
        return blob


# ---------------------------------------------------------------- 指令编码公式
def fp_bin(op, sd, sn, sm, wide):
    base = {"add": 0x1E202800, "sub": 0x1E203800,
            "mul": 0x1E200800, "div": 0x1E201800}[op]
    return base | (wide << 22) | (sm << 16) | (sn << 5) | sd


def fp_un(op, sd, sn, wide):
    base = {"abs": 0x1E20C000, "neg": 0x1E214000,
            "sqrt": 0x1E21C000, "mov": 0x1E204000}[op]
    return base | (wide << 22) | (sn << 5) | sd


def fp_fcmp(wide, rn, rm, is_e=False, zero=False, nzcv_imm=None):
    rd = (0x10 if is_e else 0) | (0x8 if zero else 0)
    return 0x1E202000 | (wide << 22) | (rm << 16) | (rn << 5) | rd


def fp_fccmp(wide, rn, rm, cond, nzcv_imm, is_e=False):
    return (0x1E200400 | (wide << 22) | (rm << 16) | (cond << 12) |
            (rn << 5) | nzcv_imm | (0x10 if is_e else 0))


def fp_scvtf(dest_d, src_x, unsign):
    # dest_d=目的 S/D；src_x=True 表示 X 源
    base = 0x1E220000 | (1 << 22 if dest_d else 0) | (1 << 31 if src_x else 0)
    return base | (unsign << 16)


def fp_fcvtz(int_wide, fp_wide, unsign):
    # bit31=整数目的宽（W/X），bits23:22=FP 源宽（S/D）
    return (0x1E380000 | (1 << 22 if fp_wide else 0) |
            (1 << 31 if int_wide else 0) | (unsign << 16))


def fp_frint(mode, sd, sn, wide):
    rc = [0x1E244000, 0x1E24C000, 0x1E254000, 0x1E25C000,
          0x1E264000, 0x1E274000, 0x1E27C000][mode]
    return rc | (wide << 22) | (sn << 5) | sd


def n_add(sz, q, rd, rn, rm):
    return 0x0E208400 | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd


def n_sub(sz, q, rd, rn, rm):
    return n_add(sz, q, rd, rn, rm) | (1 << 29)


def n_mul(sz, q, rd, rn, rm):
    return 0x0E209C00 | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd


def n_longshl(esz, shift, u, q, rd, rn):
    """SSHLL/USHLL（波19）：imm7 = esz + shift，编码 0 Q U 01111 00 immh:immb
    010001 Rn Rd。esz∈{8,16,32}，shift∈[0,esz-1]。"""
    assert 0 <= shift < esz
    return 0x0F00A400 | (u << 29) | (q << 30) | ((esz + shift) << 16) | (rn << 5) | rd


def n_fadd(sz, q, rd, rn, rm):
    return 0x0E20D400 | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd


def n_fsub(sz, q, rd, rn, rm):
    return 0x0EA0D400 | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd


def n_fmul(sz, q, rd, rn, rm):
    return (0x0E20DC00 | (q << 30) | (sz << 22) | (rm << 16) |
            (rn << 5) | rd | (1 << 29))


def n_fabs(sz, q, rd, rn):
    return 0x0EA0F800 | (q << 30) | (sz << 22) | (rn << 5) | rd


def n_fneg(sz, q, rd, rn):
    return 0x2EA0F800 | (q << 30) | (sz << 22) | (rn << 5) | rd


def n_fcmeq(sz, q, rd, rn, rm):
    return 0x0E20E400 | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd


def n_fcmgt(sz, q, rd, rn, rm):
    return 0x2EA0E400 | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd


def n_fcmge(sz, q, rd, rn, rm):
    return 0x2E20E400 | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd


def n_fcm_eq_z(sz, q, rd, rn):
    return 0x0EA0D800 | (q << 30) | (sz << 22) | (rn << 5) | rd


def n_fcm_gt_z(sz, q, rd, rn):
    return 0x0EA0C800 | (q << 30) | (sz << 22) | (rn << 5) | rd


def n_fcm_ge_z(sz, q, rd, rn):
    return 0x2EA0C800 | (q << 30) | (sz << 22) | (rn << 5) | rd


def dup_gen(k, q, rd, rn):
    return 0x0E000C00 | (q << 30) | ((1 << k) << 16) | (rn << 5) | rd


def dup_elem(k, q, rd, rn, idx):
    imm5 = (idx << (k + 1)) | (1 << k)
    return 0x0E000400 | (q << 30) | (imm5 << 16) | (rn << 5) | rd


def ldst1(q, load, nregs, post, rm, rn, rt):
    nib = {1: 7, 2: 0xA, 3: 6, 4: 2}[nregs]
    if not post:
        rm = 0                               # 无写回形式 Rm 域必须为 0
    return (0x0C000000 | (q << 30) | (load << 22) | ((1 if post else 0) << 23) |
            (rm << 16) | (nib << 12) | (rn << 5) | rt)


def csel(wide, rd, rn, rm, cond):
    return (0x1A800000 | (wide << 31) | (rm << 16) | (cond << 12) |
            (rn << 5) | rd)


# ---- 波26：FCSEL / FMAX / FMIN / UCVTF(FP-lane) / AdvSIMD 加宽比较族 ----
def fp_fcsel(wide, rd, rn, rm, cond):
    return (0x1E200C00 | (wide << 22) | (rm << 16) | (cond << 12) |
            (rn << 5) | rd)


def fp_fmaxmin(mx, wide, rd, rn, rm):
    return ((0x1E204800 if mx else 0x1E205800) | (wide << 22) |
            (rm << 16) | (rn << 5) | rd)


def fp_ucvtf_r(wide, rd, rn):
    return 0x7E21D800 | (wide << 22) | (rn << 5) | rd


def fp_scvtf_r(wide, rd, rn):
    return 0x5E21D800 | (wide << 22) | (rn << 5) | rd


def n_uaddw(sz, q, rd, rn, rm):
    return 0x2E201000 | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd


def n_cmhi(sz, q, rd, rn, rm):
    return 0x2E203400 | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd


def n_uqsub(sz, q, rd, rn, rm):
    return 0x2E202C00 | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd


def n_cmtst(sz, q, rd, rn, rm):
    return 0x0E208C00 | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd


def n_vneg(sz, q, rd, rn):
    return 0x2E20B800 | (q << 30) | (sz << 22) | (rn << 5) | rd


def ld234(nib, sz, q, load, post, rm, rn, rt):
    return (0x0C000000 | (q << 30) | (load << 22) | (post << 23) |
            (rm << 16) | (nib << 12) | (sz << 10) | (rn << 5) | rt)


def ldadd(sz, a, l, rs, rt, rn):
    # size 111000 A L 1 opc(6)=0 Rn Rt；bit21=1 为族内固定位（clang 基准）
    return (((sz & 3) << 30) | (0x38 << 24) | (1 << 21) | (a << 23) |
            (l << 22) | (rs << 16) | (rn << 5) | rt)


MOVI_WORDS = [
    0x4F00E420, 0x4F00E667, 0x0F00E4A0, 0x4F008441, 0x4F000462,
    0x0F0226A4, 0x4F00C625, 0x0F01A446, 0x6F00E420,
]


# ---------------------------------------------------------------- 执行器
UC_REGS = [globals()[f"UC_ARM64_REG_X{i}"] for i in range(31)]
UC_QREGS = [globals()[f"UC_ARM64_REG_Q{i}"] for i in range(32)]


def uc_run(blob, svc_off):
    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    uc.mem_map(0, MEMSZ)
    uc.mem_write(BASE, blob)
    uc.reg_write(UC_ARM64_REG_SP, 0x1F000)
    # Unicorn 复位后 PSTATE.Z=1，而 C 模型 nzcv 初值 0；对齐初态再比。
    uc.reg_write(UC_ARM64_REG_NZCV, 0)

    difftest.LIB.emu64_fpsr_get.restype = ctypes.c_uint64
    difftest.LIB.emu64_fpsr_get.argtypes = [ctypes.c_void_p]

    def stop_on_svc(u, addr, size, ud):
        if addr == BASE + svc_off:
            u.emu_stop()

    uc.hook_add(UC_HOOK_CODE, stop_on_svc)
    try:
        uc.emu_start(BASE, BASE + svc_off, count=2000)
        err = None
    except Exception as ex:  # noqa: BLE001
        err = str(ex)
    return {
        "err": err,
        "regs": [uc.reg_read(r) for r in UC_REGS],
        "fregs": [uc.reg_read(r).to_bytes(16, "little") for r in UC_QREGS],
        # Unicorn 的 NZCV 寄存器是 CPSR 布局（N/Z/C/V 在 bit31..28）
        "nzcv": (uc.reg_read(UC_ARM64_REG_NZCV) >> 28) & 0xF,
        "fpsr": uc.reg_read(UC_ARM64_REG_FPSR),
        "mem": bytes(uc.mem_read(0, RES + 0x400)),
        "pc": uc.reg_read(UC_ARM64_REG_PC),
    }


# run_c 不返回内存窗口/FPSR，这里独立跑一次并抓取所需字段
def c_run_full(blob, jit):
    # 用 emu64_set_jit 显式切换：armemu_jit_env_enabled() 的静态缓存会
    # 让同一进程内先跑的 jit=False 把 env 永久钉死，导致 jit=True 实际仍走解释器。
    LIB = difftest.LIB
    LIB.emu64_set_jit.argtypes = [ctypes.c_void_p, ctypes.c_int]
    e = None
    try:
        e = LIB.emu64_new(MEMSZ)
        LIB.armemu_machine_default(e)
        LIB.emu64_set_jit(e, 1 if jit else 0)
        if LIB.emu64_load(e, blob, len(blob), BASE) != 0:
            raise RuntimeError("load failed")
        outs = []
        cb = difftest.OUT_FN(lambda s, u: outs.append(s.decode(errors="replace")))
        LIB.emu64_on_output(e, cb, None)
        rc = LIB.emu64_run(e, BASE, 1_000_000)
        return {
            "rc": rc,
            "pc": LIB.emu64_pc(e),
            "regs": [LIB.emu64_reg(e, i) for i in range(31)],
            "fregs": difftest._dump_fregs(e),
            "nzcv": LIB.emu64_nzcv(e),
            "fpsr": LIB.emu64_fpsr_get(e),
            "w7": (LIB.armemu_jit_wave7a_calls(e)
                   if hasattr(LIB, "armemu_jit_wave7a_calls") else 0),
            "out": outs,
            "err": LIB.emu64_last_error(e),
            "mem": bytes(ctypes.string_at(LIB.emu64_mem(e), RES + 0x400)),
        }
    finally:
        if e:
            LIB.emu64_free(e)


# ---------------------------------------------------------------- 比较
def diff_state(name, a, b, verbose=False):  # noqa: ARG001
    bad = []
    for i, (x, y) in enumerate(zip(a["regs"], b["regs"])):
        if x != y:
            bad.append(f"x{i}: C={x:#018x} U={y:#018x}")
    for i, (x, y) in enumerate(zip(a["fregs"], b["fregs"])):
        if x != y:
            bad.append(f"v{i}: C={x.hex()} U={y.hex()}")
    if a["nzcv"] != b["nzcv"]:
        bad.append(f"nzcv: C={a['nzcv']:#x} U={b['nzcv']:#x}")
    if a["fpsr"] != b["fpsr"]:
        bad.append(f"fpsr: C={a['fpsr']:#x} U={b['fpsr']:#x}")
    if a["mem"] != b["mem"]:
        # 定位首个差异（两侧均从地址 0 起）
        ca, cb = a["mem"], b["mem"]
        k = next((i for i in range(min(len(ca), len(cb))) if ca[i] != cb[i]),
                 min(len(ca), len(cb)))
        bad.append(f"mem: 首差 +{k:#x} C={ca[k] if k < len(ca) else 0:#x}"
                   f" U={cb[k] if k < len(cb) else 0:#x}")
    if verbose:
        print(f"  [state] {name}: rc={a['rc']} pc={a['pc']:#x} "
              f"nzcv={a['nzcv']:#x} fpsr={a['fpsr']:#x} err={a['err']}")
    return bad


# ---------------------------------------------------------------- 用例
F32 = {
    "zero": 0x00000000, "nz": 0x80000000, "one": 0x3F800000,
    "mone": 0xBF800000, "two": 0x40000000, "inf": 0x7F800000,
    "ninf": 0xFF800000, "qnan": 0x7FC00000, "snan": 0x7F800001,
    "den": 0x00000001, "mden": 0x007FFFFF, "max": 0x7F7FFFFF,
    "pi": 0x40490FDB, "tiny": 0x33800000, "huge": 0x7EFFFFFF,
}
F64 = {
    "zero": 0x0000000000000000, "nz": 0x8000000000000000,
    "one": 0x3FF0000000000000, "mone": 0xBFF0000000000000,
    "two": 0x4000000000000000, "inf": 0x7FF0000000000000,
    "ninf": 0xFFF0000000000000, "qnan": 0x7FF8000000000000,
    "snan": 0x7FF0000000000001, "den": 0x0000000000000001,
    "mden": 0x000FFFFFFFFFFFFF, "max": 0x7FEFFFFFFFFFFFFF,
    "pi": 0x400921FB54442D18, "tiny": 0x3CA0000000000000,
    "huge": 0x7FDFFFFFFFFFFFFF,
}


def case_scalar_bin():
    """FADD/FSUB/FMUL/FDIV/FSQRT/FABS/FNEG/FMOV 组合。"""
    cases = []
    pairs = [("one", "two"), ("pi", "mone"), ("inf", "one"),
             ("ninf", "inf"), ("qnan", "one"), ("snan", "qnan"),
             ("den", "one"), ("mden", "mden"), ("zero", "zero"),
             ("max", "huge"), ("nz", "one")]
    for op in ("add", "sub", "mul", "div"):
        for wide, tab, sfx in ((0, F32, "s"), (1, F64, "d")):
            for a, b in pairs:
                p = P()
                if wide:
                    p.set_d(2, tab[a]); p.set_d(3, tab[b])
                else:
                    p.set_s(2, tab[a]); p.set_s(3, tab[b])
                p.w(fp_bin(op, 1, 2, 3, wide))
                p.res_d(1) if wide else p.res_s(1)
                blob = p.finish()
                cases.append((f"{op}.{sfx}({a},{b})", blob))
    for op in ("abs", "neg", "sqrt", "mov"):
        for wide, tab, sfx in ((0, F32, "s"), (1, F64, "d")):
            for a in ("one", "mone", "qnan", "snan", "inf", "den", "nz"):
                p = P()
                if wide:
                    p.set_d(2, tab[a])
                else:
                    p.set_s(2, tab[a])
                p.w(fp_un(op, 1, 2, wide))
                p.res_d(1) if wide else p.res_s(1)
                blob = p.finish()
                cases.append((f"{op}.{sfx}({a})", blob))
    return cases


def case_fmov_imm():
    out = []
    for wide, sfx in ((0, "s"), (1, "d")):
        for imm8 in (0x00, 0x01, 0x0F, 0x10, 0x70, 0x78, 0x80, 0x9A, 0xFF, 0x38):
            p = P()
            p.w(0x1E201000 | (wide << 22) | (imm8 << 13) | 5)
            p.res_d(5) if wide else p.res_s(5)
            out.append((f"fmov.{sfx} imm={imm8:#04x}", p.finish()))
    return out


def case_fcvt_int():
    out = []
    vals = [-5, 0, 7, 123456789]
    for wide_src in (0, 1):
        for a in vals:
            for op, kind in (("scvtf", False), ("ucvtf", True)):
                # SCVTF/UCVTF S/W,X -> S/D
                for dest_d in (0, 1):
                    for src_x in (0, 1):
                        p = P()
                        if src_x:
                            p.set_x(3, a & ((1 << 64) - 1))
                        else:
                            p.set_x(3, a & 0xFFFFFFFF)
                        p.w(fp_scvtf(dest_d, bool(src_x), kind) |
                           (3 << 5) | 1)
                        p.res_d(1) if dest_d else p.res_s(1)
                        out.append((f"{op}.{'d' if dest_d else 's'}."
                                    f"{'x' if src_x else 'w'}({a})", p.finish()))
    # FCVTZS/ZU FP -> int
    for wide, tab, sfx in ((0, F32, "s"), (1, F64, "d")):
        for a in ("one", "mone", "pi", "max", "huge", "inf", "qnan",
                  "den", "zero", "two", "tiny"):
            for zop in (False, True):
                for dest_x in (False, True):
                    for src_x in (False, True):
                        p = P()
                        if wide:
                            p.set_d(2, tab[a])
                        else:
                            p.set_s(2, tab[a])
                        p.w(fp_fcvtz(dest_x, src_x, zop) | (2 << 5) | 1)
                        p.res_x(0, 1)
                        out.append((f"fcvt{'zu' if zop else 'zs'}."
                                    f"{'x' if dest_x else 'w'},"
                                    f"{sfx}({a})", p.finish()))
    return out


def case_frint():
    out = []
    names = ["n", "p", "m", "z", "a", "x", "i"]
    for wide, tab, sfx in ((0, F32, "s"), (1, F64, "d")):
        for a in ("one", "pi", "mone", "tiny", "huge", "qnan"):
            for mode, nm in enumerate(names):
                p = P()
                if wide:
                    p.set_d(2, tab[a])
                else:
                    p.set_s(2, tab[a])
                p.w(fp_frint(mode, 1, 2, wide))
                p.res_d(1) if wide else p.res_s(1)
                out.append((f"frint{nm}.{sfx}({a})", p.finish()))
    return out


def case_cmp():
    out = []
    for wide, tab, sfx in ((0, F32, "s"), (1, F64, "d")):
        for a, b in [("one", "two"), ("two", "one"), ("one", "one"),
                     ("qnan", "one"), ("one", "snan"), ("inf", "inf"),
                     ("ninf", "inf"), ("zero", "nz")]:
            for is_e in (False, True):
                p = P()
                if wide:
                    p.set_d(2, tab[a]); p.set_d(3, tab[b])
                else:
                    p.set_s(2, tab[a]); p.set_s(3, tab[b])
                p.w(fp_fcmp(wide, 2, 3, is_e=is_e))
                out.append((f"{'fcmpe' if is_e else 'fcmp'}.{sfx}"
                            f"({a},{b})", p.finish()))
            for is_e in (False, True):
                p = P()
                if wide:
                    p.set_d(2, tab[a])
                else:
                    p.set_s(2, tab[a])
                p.w(fp_fcmp(wide, 2, 0, is_e=is_e, zero=True))
                out.append((f"{'fcmpe' if is_e else 'fcmp'}.{sfx}"
                            f"({a},#0)", p.finish()))
        # FCCMP / FCCMPE：先构造 NZCV（subs 结果）再条件执行
        for cond, cname in ((0, "eq"), (1, "ne"), (2, "cs"), (11, "lt"),
                            (12, "gt"), (14, "al")):
            for nzcv_imm in (0, 4, 6, 8, 3):
                for is_e in (False, True):
                    p = P()
                    p.set_x(4, 5); p.set_x(5, 9)
                    p.w(subs_w(4, 5))                 # 5-9 < 0 → N=1
                    if wide:
                        p.set_d(2, tab["one"]); p.set_d(3, tab["two"])
                    else:
                        p.set_s(2, tab["one"]); p.set_s(3, tab["two"])
                    p.w(fp_fccmp(wide, 2, 3, cond, nzcv_imm, is_e))
                    p.res_x(0, 10)                    # x10 未写 → 观察 NZCV
                    out.append((f"{'fccmpe' if is_e else 'fccmp'}.{sfx}"
                                f" {cname} nzcv={nzcv_imm}", p.finish()))
    return out


def case_neon_dup_movi():
    out = []
    # DUP general：从 W/X 复制 lane
    for k, q, lanes in ((0, 1, 16), (1, 1, 8), (2, 1, 4), (3, 1, 2), (0, 0, 8)):
        p = P()
        p.set_x(3, 0x1122334455667788)
        p.w(dup_gen(k, q, 4, 3))
        p.res_q(0, 4)
        out.append((f"dup.v{lanes}{'b' if k==0 else 'h' if k==1 else 's' if k==2 else 'd'}", p.finish()))
    # DUP element
    for k, q, idx in ((0, 0, 2), (1, 0, 3), (2, 0, 1), (3, 1, 1)):
        p = P()
        p.set_q(3, bytes(range(16)))
        p.w(dup_elem(k, q, 5, 3, idx))
        p.res_q(0, 5)
        out.append((f"dup elem k={k} idx={idx}", p.finish()))
    # MOVI 字面值
    for i, w in enumerate(MOVI_WORDS):
        p = P()
        p.w(w)
        p.res_q(0, w & 31)
        out.append((f"movi #{i:#x} word={w:#010x}", p.finish()))
    return out


def case_neon_ivec():
    out = []
    for op, enc in (("add", n_add), ("sub", n_sub), ("mul", n_mul)):
        for sz, lanes in ((0, "16b"), (1, "8h"), (2, "4s")):
            for q in (0, 1):
                p = P()
                p.set_q(2, bytes([(i * 3 + 1) & 0xFF for i in range(16)]))
                p.set_q(3, bytes([(i * 5 + 7) & 0xFF for i in range(16)]))
                p.w(enc(sz, q, 1, 2, 3))
                p.res_q(0, 1)
                out.append((f"{op}.v{lanes} q={q}", p.finish()))
    # 2d add/sub（仅 Q=1）
    for op, enc in (("add", n_add), ("sub", n_sub)):
        p = P()
        p.set_q(2, struct.pack("<QQ", 0x1111111111111111, 0x2222222222222222))
        p.set_q(3, struct.pack("<QQ", 0x3333333333333333, 0x4444444444444444))
        p.w(enc(3, 1, 1, 2, 3))
        p.res_q(0, 1)
        out.append((f"{op}.2d", p.finish()))
    return out


def case_neon_longshl():
    """波19：SSHLL/SSHLL2/USHLL/USHLL2 金标准对拍（Unicorn）。
    源两半区填充不同数据以区分 Q=0/1；每族覆盖 shift=0/1/esz-1。"""
    out = []
    lo = bytes([0x01, 0xFF, 0x80, 0x7F, 0x40, 0x20, 0x00, 0x81])
    hi = bytes([0x02, 0xFE, 0x81, 0x3F, 0xC0, 0x10, 0x7F, 0xAA])
    src = lo + hi
    for esz, sfx in ((8, "8h"), (16, "4s"), (32, "2d")):
        for u, uname in ((1, "ushll"), (0, "sshll")):
            for q in (0, 1):
                for shift in (0, 1, esz - 1):
                    p = P()
                    p.set_q(2, src)
                    p.w(n_longshl(esz, shift, u, q, 1, 2))
                    p.res_q(0, 1)
                    out.append((f"{uname}{'2' if q else ''}.v{sfx}"
                                f" sh={shift}", p.finish()))
    return out


def n_ldr(kind, esz, q, rd, rn, wb=0, rm=None):
    """LD1R/LD2R/LD3R/LD4R（波19）：kind=1..4，esz∈{1,2,4,8}。
    编码 0 Q 0 01101 wb 1 nstruct(2) Rm/31 size 11 0 Rn Rt。"""
    assert 1 <= kind <= 4 and esz in (1, 2, 4, 8)
    w = (0x0D40C000 | (q << 30) | (((kind - 1) & 1) << 21) |
         ((((kind - 1) >> 1) & 1) << 13) | ((esz.bit_length() - 1) << 10))
    if wb:
        w |= (1 << 23) | ((rm if rm is not None else 31) << 16)
    return w | (rn << 5) | rd


def case_neon_ld1r():
    """波19：LD1R/LD2R/LD3R/LD4R 金标准对拍（Unicorn）。
    覆盖 kind×size×Q×寻址（无写回/后变址立即数/后变址寄存器）。"""
    out = []
    payload = bytes(range(0x10, 0x30))
    specs = [(1, s) for s in (1, 2, 4, 8)] + \
            [(k, s) for k in (2, 3, 4) for s in (1, 4, 8)]
    for kind, esz in specs:
        for q in ((0, 1) if kind == 1 else (1,)):
            for mode in ("plain", "postimm", "postreg"):
                p = P()
                buf = p.const(payload)
                p.set_x(1, buf)
                n = kind * esz
                p.set_x(2, n)                    # 后变址寄存器增量
                wb = 0 if mode == "plain" else 1
                rm = 2 if mode == "postreg" else 31
                p.w(n_ldr(kind, esz, q, 3, 1, wb, rm))
                p.set_x(SCR_X, RES)
                for s in range(kind):
                    p.res_q(s, (3 + s) & 31)
                p.res_x(8, 1)                   # 写回后的基址
                name = f"ld{kind}r.{esz}B q={q} {mode}"
                out.append((name, p.finish()))
    return out


def n_mla(sz, q, u, rd, rn, rm):
    """MLA/MLS（vector，波19）：U=1 → MLS（累减），U=0 → MLA（累加）。"""
    return (0x0E209400 | (u << 29) | (q << 30) | (sz << 22) |
            (rm << 16) | (rn << 5) | rd)


def case_neon_mla():
    out = []
    for sz, sfx in ((0, "16b"), (1, "8h"), (2, "4s")):
        for q in (0, 1):
            for u, uname in ((0, "mla"), (1, "mls")):
                p = P()
                p.set_q(2, bytes([(i * 3 + 1) & 0xFF for i in range(16)]))
                p.set_q(3, bytes([(i * 5 + 7) & 0xFF for i in range(16)]))
                p.set_q(1, bytes([(i * 7 + 0x40) & 0xFF for i in range(16)]))
                p.w(n_mla(sz, q, u, 1, 2, 3))
                p.res_q(0, 1)
                out.append((f"{uname}.v{sfx} q={q}", p.finish()))
    return out


def case_neon_fvec():
    out = []
    vals = [F64["one"], F64["mone"], F64["pi"], F64["inf"],
            F64["qnan"], F64["snan"], F64["den"], F64["zero"]]
    for op, enc in (("fadd", n_fadd), ("fsub", n_fsub), ("fmul", n_fmul)):
        for sz, sfx, q in ((0, "2s", 0), (0, "4s", 1), (1, "2d", 1)):
            for i, va in enumerate(vals):
                vb = vals[(i + 3) % len(vals)]
                p = P()
                if sz == 0:
                    p.set_q(2, struct.pack("<IIII",
                                           F32[list(F32)[i]],
                                           F32[list(F32)[i + 1]],
                                           F32[list(F32)[i + 2]],
                                           F32[list(F32)[i + 3]]))
                    p.set_q(3, struct.pack("<IIII",
                                           F32[list(F32)[i + 3]],
                                           F32[list(F32)[i]],
                                           F32[list(F32)[i + 1]],
                                           F32[list(F32)[i + 2]]))
                else:
                    p.set_q(2, struct.pack("<QQ", va, vb))
                    p.set_q(3, struct.pack("<QQ", vb, va))
                p.w(enc(sz, q, 1, 2, 3))
                p.res_q(0, 1)
                out.append((f"{op}.{sfx}[{i}]", p.finish()))
    for op, enc in (("fabs", n_fabs), ("fneg", n_fneg)):
        for sz, sfx, q in ((0, "2s", 0), (0, "4s", 1), (1, "2d", 1)):
            p = P()
            if sz == 0:
                p.set_q(2, struct.pack("<IIII", F32["one"], F32["mone"],
                                       F32["qnan"], F32["den"]))
            else:
                p.set_q(2, struct.pack("<QQ", F64["one"], F64["mone"]))
            p.w(enc(sz, q, 1, 2))
            p.res_q(0, 1)
            out.append((f"{op}.{sfx}", p.finish()))
    # 比较：reg / #0
    for op, enc in (("fcmeq", n_fcmeq), ("fcmgt", n_fcmgt),
                    ("fcmge", n_fcmge)):
        for sz, sfx, q in ((0, "2s", 0), (0, "4s", 1), (1, "2d", 1)):
            p = P()
            if sz == 0:
                p.set_q(2, struct.pack("<IIII", F32["one"], F32["mone"],
                                       F32["pi"], F32["inf"]))
                p.set_q(3, struct.pack("<IIII", F32["one"], F32["two"],
                                       F32["pi"], F32["inf"]))
            else:
                p.set_q(2, struct.pack("<QQ", F64["one"], F64["mone"]))
                p.set_q(3, struct.pack("<QQ", F64["one"], F64["two"]))
            p.w(enc(sz, q, 1, 2, 3))
            p.res_q(0, 1)
            out.append((f"{op}.{sfx} reg", p.finish()))
    for op, enc in (("fcmeq", n_fcm_eq_z), ("fcmgt", n_fcm_gt_z),
                    ("fcmge", n_fcm_ge_z)):
        for sz, sfx, q in ((0, "2s", 0), (0, "4s", 1), (1, "2d", 1)):
            p = P()
            if sz == 0:
                p.set_q(2, struct.pack("<IIII", F32["zero"], F32["nz"],
                                       F32["one"], F32["mone"]))
            else:
                p.set_q(2, struct.pack("<QQ", F64["zero"], F64["mone"]))
            p.w(enc(sz, q, 1, 2))
            p.res_q(0, 1)
            out.append((f"{op}.{sfx} #0", p.finish()))
    return out


def case_neon_ldst1():
    out = []
    payload = bytes(range(64))
    for q in (0, 1):
        per = 16 if q else 8
        for load in (0, 1):
            for nregs in (1, 2, 3, 4):
                p = P()
                buf = p.const(payload[:per * nregs])
                p.set_x(1, buf)
                p.set_q(5, bytes([(i * 7 + 3) & 0xFF for i in range(16)]))
                if nregs > 1:
                    p.set_q(6, bytes([(i * 11 + 5) & 0xFF for i in range(16)]))
                if nregs > 2:
                    p.set_q(7, bytes([(i * 13 + 9) & 0xFF for i in range(16)]))
                if nregs > 3:
                    p.set_q(8, bytes([(i * 17 + 1) & 0xFF for i in range(16)]))
                # 先保存基址，后变址后对比内存
                p.w(ldst1(q, load, nregs, 0, 31, 1, 5))
                p.set_x(SCR_X, RES)
                p.res_q(0, 5)
                p.res_x(8, 1)
                out.append((f"{'ld1' if load else 'st1'} q={q} n={nregs}", p.finish()))
    # 后变址：立即数与寄存器
    for load in (0, 1):
        for post_kind in ("imm", "reg"):
            p = P()
            buf = p.const(payload[:32])
            p.set_x(1, buf)
            p.set_q(5, bytes([(i * 3 + 2) & 0xFF for i in range(16)]))
            p.set_q(6, bytes([(i * 5 + 1) & 0xFF for i in range(16)]))
            p.set_x(2, 32 if post_kind == "reg" else 0)
            rm = 2 if post_kind == "reg" else 31
            p.w(ldst1(1, load, 2, 1, rm, 1, 5))
            p.set_x(SCR_X, RES)
            p.res_q(0, 5)
            p.res_q(1, 6)
            p.res_x(8, 1)
            out.append((f"{'ld1' if load else 'st1'} post {post_kind}", p.finish()))
    return out


def case_csel():
    out = []
    for cond, name in ((0, "eq"), (1, "ne"), (11, "lt"), (12, "gt")):
        for wide in (0, 1):
            for takeoff in (True, False):
                p = P()
                p.set_x(2, 0x11111111 if wide else 0)
                p.set_x(3, 0x22222222)
                p.set_x(4, 5); p.set_x(5, 9)
                p.w(subs_w(4, 5))            # N=1,Z=0,C=0,V=0 → lt 真、eq 假
                p.w(csel(wide, 1, 2, 3, cond))
                p.res_x(0, 1)
                out.append((f"csel.{'x' if wide else 'w'} {name} "
                            f"({'lt' if takeoff else 'other'})", p.finish()))
    return out


def case_w26_fp_sel_max():
    out = []
    # FCSEL：subs 造 N=1（lt 真 / eq 假），再测 al/ne
    for wide, tab in ((0, F32), (1, F64)):
        for cond, cname in ((0, "eq"), (11, "lt"), (14, "al")):
            for a, b in (("one", "two"), ("pi", "mone")):
                p = P()
                p.set_x(4, 5); p.set_x(5, 9)
                p.w(subs_w(4, 5))
                if wide:
                    p.set_d(2, tab[a]); p.set_d(3, tab[b])
                else:
                    p.set_s(2, tab[a]); p.set_s(3, tab[b])
                p.w(fp_fcsel(wide, 1, 2, 3, cond))
                p.res_d(1) if wide else p.res_s(1)
                out.append((f"fcsel.{'d' if wide else 's'} {cname}({a},{b})",
                            p.finish()))
    # FMAX/FMIN：数值、零符号、NaN 传播、SNaN
    vals = ["one", "mone", "two", "inf", "ninf", "zero", "nz",
            "qnan", "snan"]
    for wide, tab in ((0, F32), (1, F64)):
        for mx in (True, False):
            for a in vals:
                for b in vals[:7]:
                    p = P()
                    if wide:
                        p.set_d(2, tab[a]); p.set_d(3, tab[b])
                    else:
                        p.set_s(2, tab[a]); p.set_s(3, tab[b])
                    p.w(fp_fmaxmin(mx, wide, 1, 2, 3))
                    p.res_d(1) if wide else p.res_s(1)
                    out.append((f"{'fmax' if mx else 'fmin'}."
                                f"{'d' if wide else 's'}({a},{b})", p.finish()))
    # UCVTF（FP lane 位型→FP）：典型整数位型与随机位
    for wide in (0, 1):
        for u in (0, 1, 0xFFFFFFFF, 0x7FFFFFFF, 0x80000000,
                  0x12345678, 0xDEADBEEF):
            p = P()
            if wide:
                p.set_d(2, u)
            else:
                p.set_s(2, u & 0xFFFFFFFF)
            p.w(fp_ucvtf_r(wide, 1, 2))
            p.res_d(1) if wide else p.res_s(1)
            out.append((f"ucvtf_r.{'d' if wide else 's'}({u:#x})", p.finish()))
    # 波34：SCVTF（FP lane 位型→有符号 FP）；netd/libnetdutils 计时路径实测。
    for wide in (0, 1):
        for u in (0, 1, 0xFFFFFFFF, 0x7FFFFFFF, 0x80000000,
                  0x12345678, 0xDEADBEEF, 0xFFFFFFFFFFFFFFFF):
            p = P()
            if wide:
                p.set_d(2, u)
            else:
                p.set_s(2, u & 0xFFFFFFFF)
            p.w(fp_scvtf_r(wide, 1, 2))
            p.res_d(1) if wide else p.res_s(1)
            out.append((f"scvtf_r.{'d' if wide else 's'}({u:#x})", p.finish()))
    return out


def case_w26_neon_widen_cmp():
    out = []
    payloads = [bytes(range(16)), bytes((i * 13 + 7) & 0xFF for i in range(16)),
                b"\xff" * 16, b"\x00" * 16]
    for enc, nm in ((n_uaddw, "uaddw"), (n_cmhi, "cmhi"),
                    (n_uqsub, "uqsub"), (n_cmtst, "cmtst")):
        for sz, lanes in ((0, "16b/8h"), (1, "8h/4s"), (2, "4s/2d")):
            for q in (0, 1):
                for pay in payloads[:2]:
                    p = P()
                    p.set_q(2, pay)
                    p.set_q(3, bytes((i * 5 + 3) & 0xFF for i in range(16)))
                    p.w(enc(sz, q, 1, 2, 3))
                    p.res_q(0, 1)
                    out.append((f"{nm} sz={sz} q={q}", p.finish()))
    for sz, lanes in ((0, "16b"), (1, "8h"), (2, "4s"), (3, "2d")):
        for q in (0, 1):
            if sz == 3 and not q:
                continue
            p = P()
            p.set_q(2, bytes((i * 11 + 5) & 0xFF for i in range(16)))
            p.w(n_vneg(sz, q, 1, 2))
            p.res_q(0, 1)
            out.append((f"vneg sz={sz} q={q}", p.finish()))
    return out


def case_w26_neon_ld234():
    out = []
    payload = bytes((i * 7 + 3) & 0xFF for i in range(64))
    for nib, nstruct, lanes in ((8, 2, "2reg"), (4, 3, "3reg"), (0, 4, "4reg")):
        for sz, esz in ((0, 1), (1, 2), (2, 4), (3, 8)):
            for q in (0, 1):
                if q == 0 and sz == 3:
                    continue
                # load
                p = P()
                buf = p.const(payload)
                p.set_x(10, buf)
                p.w(ld234(nib, sz, q, 1, 0, 0, 10, 5))
                for s in range(nstruct):
                    p.res_q(s, (5 + s) & 31)
                out.append((f"ld{nstruct} sz={sz} q={q}", p.finish()))
                # store + 回读
                p = P()
                buf = p.const(b"\x00" * 64)
                p.set_x(10, buf)
                for s in range(nstruct):
                    p.set_q((5 + s) & 31,
                             bytes(((i + s * 17 + 1) & 0xFF) for i in range(16)))
                p.w(ld234(nib, sz, q, 0, 0, 0, 10, 5))
                for s in range(nstruct):
                    p.w(ldr_q((5 + s) & 31, 10))
                    p.res_q(nstruct + s, (5 + s) & 31)
                p.res_x(8, 10)
                out.append((f"st{nstruct} sz={sz} q={q}", p.finish()))
                # 波34：后变址（立即数 Rm=31）——传输总字节 nstruct*(Q?16:8)。
                inc = nstruct * (16 if q else 8)
                p = P()
                buf = p.const(payload)
                p.set_x(10, buf)
                p.w(ld234(nib, sz, q, 1, 1, 0x1F, 10, 5))
                for s in range(nstruct):
                    p.res_q(s, (5 + s) & 31)
                p.res_x(8, 10)
                out.append((f"ld{nstruct} post-imm sz={sz} q={q} +{inc}", p.finish()))
                p = P()
                buf = p.const(b"\x00" * 64)
                p.set_x(10, buf)
                p.set_x(11, buf)          # 回读用不动指针
                for s in range(nstruct):
                    p.set_q((5 + s) & 31,
                             bytes(((i + s * 17 + 1) & 0xFF) for i in range(16)))
                p.w(ld234(nib, sz, q, 0, 1, 0x1F, 10, 5))
                for s in range(nstruct):
                    p.w(ldr_q((5 + s) & 31, 11))
                    p.res_q(nstruct + s, (5 + s) & 31)
                p.res_x(8, 10)
                out.append((f"st{nstruct} post-imm sz={sz} q={q} +{inc}", p.finish()))
                # 波34：后变址（寄存器 Rm=12）。
                p = P()
                buf = p.const(payload)
                p.set_x(10, buf)
                p.set_x(12, 0x25)
                p.w(ld234(nib, sz, q, 1, 1, 12, 10, 5))
                for s in range(nstruct):
                    p.res_q(s, (5 + s) & 31)
                p.res_x(8, 10)
                out.append((f"ld{nstruct} post-reg sz={sz} q={q} +0x25", p.finish()))
    return out


def fmov_vec_imm(q, imm8, rd, d2=False):
    """波34：FMOV 向量立即数。imm8[7]=符号，E=((imm8[6:4]+4)&7)-3。"""
    hi = (imm8 >> 5) & 7
    lo = imm8 & 0x1F
    if d2:
        return (0x6F000000 | (0xF << 12) | (hi << 16) | (1 << 10) |
                (lo << 5) | rd)
    top = 0x4F if q else 0x0F
    return (top << 24) | (q << 30) | (0xF << 12) | (hi << 16) | \
           (1 << 10) | (lo << 5) | rd


def fma_scalar(wide, o1, o0, rd, rn, rm, ra):
    return (0x1F000000 | (wide << 22) | (o1 << 21) | (rm << 16) |
            (o0 << 15) | (ra << 10) | (rn << 5) | rd)


def case_w34_fmov_fma():
    out = []
    for d2 in (False, True):
        for q in ((0, 1) if not d2 else (0,)):
            for imm in (0x70, 0x00, 0x40, 0x80, 0x01, 0xFF, 0xF0, 0x71):
                p = P()
                p.w(fmov_vec_imm(q, imm, 0, d2=d2))
                p.res_q(0, 0)
                out.append((f"fmov_{'2d' if d2 else ('4s' if q else '2s')}"
                            f"_imm={imm:#x}", p.finish()))
    # 标量 FMADD/FMSUB/FNMADD/FNMSUB：简单可精确表示值
    vals_d = [(0x4000000000000000, 0x4008000000000000, 0x3FF0000000000000),
              (0xC000000000000000, 0x4008000000000000, 0x4000000000000000)]
    vals_s = [(0x40000000, 0x40400000, 0x3F800000),
              (0xC0000000, 0x40400000, 0x40000000)]
    for wide in (0, 1):
        for o1, o0 in ((0, 0), (0, 1), (1, 0), (1, 1)):
            for k, (abits, bbits, cbits) in enumerate(vals_d if wide
                                                       else vals_s):
                p = P()
                if wide:
                    p.set_d(1, abits); p.set_d(2, bbits); p.set_d(3, cbits)
                    p.w(fma_scalar(wide, o1, o0, 0, 1, 2, 3))
                    p.res_d(0)
                else:
                    p.set_s(1, abits); p.set_s(2, bbits); p.set_s(3, cbits)
                    p.w(fma_scalar(wide, o1, o0, 0, 1, 2, 3))
                    p.res_s(0)
                name = (f"{'fmadd' if not o1 and not o0 else 'fmsub' if not o1 else 'fnmadd' if not o0 else 'fnmsub'}"
                        f".{'d' if wide else 's'}(#{k})")
                out.append((name, p.finish()))
    return out


CASES = []
CASES += case_fmov_imm()
CASES += case_w26_fp_sel_max()
CASES += case_w26_neon_widen_cmp()
CASES += case_w26_neon_ld234()
CASES += case_w34_fmov_fma()


def case_w26_ldadd():
    out = []
    for sz, name in ((2, "w"), (3, "x")):
        for a in (0, 1):
            for l in (0, 1):
                for old, addv in ((0x11, 0x22), (0xFFFFFFFF, 1),
                                  (0, 0xFFFFFFFFFFFFFFFF if sz == 3 else 0xFFFFFFFF)):
                    p = P()
                    raw = (old & ((1 << (8 * (1 << sz))) - 1)).to_bytes(8, "little")
                    buf = p.const(raw + b"\x00" * 8)
                    p.set_x(10, buf)
                    p.set_x(11, addv)
                    p.w(ldadd(sz, a, l, 11, 0, 10))     # ldadd rt=x0, rs=x11
                    p.w(ldr_x(1, 10, 0))
                    p.res_x(0, 0)                       # 旧值
                    p.res_x(1, 1)                       # 新内存值
                    out.append((f"ldadd{'al' if a and l else 'a' if a else 'l' if l else ''}"
                                f".{name} old={old:#x} add={addv:#x}", p.finish()))
    return out


# LDADD 不列入 Unicorn 用例：实测 Unicorn 2.1.4 在任何 CPU 模型下均对 LSE
# 原子抛 UC_ERR_EXCEPTION（build/w26-ldadd-unicorn.err），语义改由
# tools/simd_ref._ldadd + difftest（tools/programs/w26_ldadd.asm）与
# tests/test_core.c::test_w26_ldadd 覆盖。
CASES += case_scalar_bin()
CASES += case_fcvt_int()
CASES += case_frint()
CASES += case_cmp()
CASES += case_neon_dup_movi()
CASES += case_neon_ivec()
CASES += case_neon_fvec()
CASES += case_neon_ldst1()
CASES += case_neon_longshl()
CASES += case_neon_ld1r()
CASES += case_neon_mla()
CASES += case_csel()


def main():
    verbose = "-v" in sys.argv
    filt = None
    for a in sys.argv[1:]:
        if a.startswith("--filter="):
            filt = a.split("=", 1)[1]
    npass = nfail = 0
    ntcg = nfb = 0
    fbs = []
    fails = []
    for name, blob in CASES:
        if filt and filt not in name:
            continue
        # svc 是代码最后一个字：在代码区（BASE..DATA）从后向前找 svc 字。
        base_code_len = DATA - BASE
        idx = None
        for i in range(base_code_len // 4 - 1, -1, -1):
            w = struct.unpack_from("<I", blob, i * 4)[0]
            if w == 0xD4000001:
                idx = i
                break
        if idx is None:
            print(f"[SKIP] {name}: 未找到 svc")
            continue
        svc_off = idx * 4
        ci = c_run_full(blob, jit=False)
        cj = c_run_full(blob, jit=True)
        cu = uc_run(blob, svc_off)
        bad = []
        if ci["rc"] != 0 or ci["err"] not in (0, None):
            bad.append(f"C-interp rc={ci['rc']} err={ci['err']}")
        if cj["rc"] != 0 or cj["err"] not in (0, None):
            bad.append(f"C-jit rc={cj['rc']} err={cj['err']}")
        if cu["err"]:
            bad.append(f"unicorn err={cu['err']}")
        if cj.get("w7", 0) > 0:
            ntcg += 1
        else:
            nfb += 1
            fbs.append(name)
        d1 = diff_state(name, ci, cu, verbose)
        d2 = diff_state(name, cj, cu, verbose)
        bad += [f"vs-unicorn: {x}" for x in d1]
        bad += [f"jit-vs-unicorn: {x}" for x in d2]
        if bad:
            nfail += 1
            fails.append(name)
            print(f"[FAIL] {name}")
            for b in bad[:6]:
                print(f"       {b}")
        else:
            npass += 1
            if verbose:
                print(f"[PASS] {name}")
    print(f"---- fpvec_diff: {npass} passed, {nfail} failed, "
          f"{npass + nfail} total; TCG={ntcg} fallback={nfb}")
    if fbs:
        print("JIT 回退用例：" + ", ".join(fbs[:20]) +
              (" ..." if len(fbs) > 20 else ""))
    if fails:
        print("失败用例：" + ", ".join(fails[:20]) +
              (" ..." if len(fails) > 20 else ""))
    return 1 if nfail else 0


if __name__ == "__main__":
    sys.exit(main())
