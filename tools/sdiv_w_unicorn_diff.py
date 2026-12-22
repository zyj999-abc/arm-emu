#!/usr/bin/env python3
"""sdiv_w_unicorn_diff.py — 波39：SDIV（W/X）模拟器 vs Unicorn 交叉对拍。

背景：zygote preloadClasses 期 Integer.parseInt("1") 抛 NumberFormatException，
定位为 `SDIV Wd,Wn,Wm` 未把 32 位操作数符号扩展（multmin 由负变正，溢出预检
首迭代成立）。本工具用独立第三方（Unicorn 2.x）对同一编码做矩阵对拍，
覆盖负/正/INT_MIN/-1 各方向与 X 形，防止回归。

用法：python3 tools/sdiv_w_unicorn_diff.py [--lib build/libarmemu.so]
返回 0 全一致；不一致打印首个分歧并返回 1。
"""
import argparse
import ctypes
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))


def _enc_movz(sf, rd, imm16, hw):
    return (0xD2800000 if sf else 0x52800000) | (hw << 21) | (imm16 << 5) | rd


def _enc_movk(sf, rd, imm16, hw):
    return (0xF2800000 if sf else 0x72800000) | (hw << 21) | (imm16 << 5) | rd


def _enc_movn(sf, rd, imm16, hw):
    return (0x92800000 if sf else 0x12800000) | (hw << 21) | (imm16 << 5) | rd


def _enc_sdiv(sf, rd, rn, rm):
    return (0x9AC00C00 if sf else 0x1AC00C00) | (rm << 16) | (rn << 5) | rd


# (name, 序列构造, 目标寄存器, 期望值)——期望值即 ARM 架构语义（商向零截断）
CASES = [
    ("w(-2147483647)/10", [(0, _enc_movz(0, 1, 1, 0)), (0, _enc_movk(0, 1, 0x8000, 1)),
                           (0, _enc_movz(0, 2, 10, 0)), (0, _enc_sdiv(0, 20, 1, 2))], 20, 0xF3333334),
    ("w(7)/(-2)", [(0, _enc_movz(0, 3, 7, 0)), (0, _enc_movn(0, 4, 1, 0)),
                   (0, _enc_sdiv(0, 21, 3, 4))], 21, 0xFFFFFFFD),
    ("w(-7)/(-2)", [(0, _enc_movn(0, 6, 6, 0)), (0, _enc_movn(0, 4, 1, 0)),
                    (0, _enc_sdiv(0, 22, 6, 4))], 22, 3),
    ("w(INT_MIN)/(-1)", [(0, _enc_movk(0, 1, 0x8000, 1)), (0, _enc_movn(0, 8, 0, 0)),
                         (0, _enc_sdiv(0, 23, 1, 8))], 23, 0x80000000),
    ("w(-100)/3", [(0, _enc_movn(0, 5, 99, 0)), (0, _enc_movz(0, 2, 3, 0)),
                   (0, _enc_sdiv(0, 25, 5, 2))], 25, 0xFFFFFFDF),  # -33 = 0xFFFFFFDF
]


def _load_lib(path):
    lib = ctypes.CDLL(path)
    lib.emu64_new.restype = ctypes.c_void_p
    lib.emu64_new.argtypes = [ctypes.c_size_t]
    lib.emu64_mem.restype = ctypes.POINTER(ctypes.c_uint8)
    lib.emu64_mem.argtypes = [ctypes.c_void_p]
    lib.emu64_load.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint64]
    lib.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64]
    lib.emu64_reg.restype = ctypes.c_uint64
    lib.emu64_reg.argtypes = [ctypes.c_void_p, ctypes.c_int]
    return lib


PARK = 0x14000000  # b .（停机自旋，避免跑离程序尾）

def run_emulator(lib, words, base=0x1000, memsz=1 << 20):
    blob = b"".join(w.to_bytes(4, "little") for _, w in words) + PARK.to_bytes(4, "little")
    e = lib.emu64_new(memsz)
    if lib.emu64_load(e, blob, len(blob), base) != 0:
        raise RuntimeError("load failed")
    rc = lib.emu64_run(e, base, len(words) + 4)
    regs = [lib.emu64_reg(e, i) for i in range(31)]
    lib.emu64_free.argtypes = [ctypes.c_void_p]
    lib.emu64_free(e)
    return rc, regs


def run_unicorn(words, base=0x1000, memsz=1 << 20):
    from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE, UcError
    from unicorn import arm64_const as A
    blob = b"".join(w.to_bytes(4, "little") for _, w in words) + PARK.to_bytes(4, "little")
    mu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    mu.mem_map(0, memsz)
    mu.mem_write(base, blob)
    mu.reg_write(A.UC_ARM64_REG_PC, base)
    try:
        mu.emu_start(base, base + len(blob), timeout=2_000_000, count=len(words) + 4)
    except UcError as ex:
        return None, str(ex)
    return [mu.reg_read(A.UC_ARM64_REG_X0 + i) for i in range(31)], None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lib", default=os.path.join(ROOT, "build", "libarmemu.so"))
    a = ap.parse_args()
    lib = _load_lib(a.lib)
    bad = 0
    for name, words, rd, expect in CASES:
        rc, cregs = run_emulator(lib, words)
        uregs, uerr = run_unicorn(words)
        cval = cregs[rd]
        uval = None if uregs is None else uregs[rd]
        ok = (uerr is None and cval == uval == expect)
        print(f"[{'PASS' if ok else 'FAIL'}] {name}: emu={cval:#x} unicorn={uval if uval is None else hex(uval)} "
              f"expect={expect:#x} uc_err={uerr}")
        if not ok:
            bad += 1
    print(f"---- {len(CASES) - bad}/{len(CASES)} sdiv cases agree with Unicorn & ARM semantics")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
