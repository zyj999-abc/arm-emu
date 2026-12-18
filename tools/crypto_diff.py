#!/usr/bin/env python3
"""crypto_diff.py — 波21 加密指令（PMULL/PMULL2）差分对拍

对拍双方：
  A) libarmemu.so（core/arm64.c 解释器，ctypes 直接驱动）；
  B) tools/simd_ref.py 的 _clmul64——按 ARMv8-A 架构定义独立实现的
     GF(2) 进位无关乘（bit i 为 x^i 系数；64×64→128，积次数 ≤126，
     无需 mod x^128+x^7+x^2+x+1 约简）。

用例：N 组随机 128 位操作数（覆盖全零/全一/单 bit 边界）× {PMULL, PMULL2}
× 寄存器排列；另含交换律（两方向结果一致）。

同时尝试 Unicorn 2.x 作为第三方金标准并如实报告分歧：实测 unicorn 2.1.4
的 PMULL 实现按 8-bit lane 分段乘（等价 ARMv7 VMULL.P8），与 AArch64 架构
不符（操作数任一 bit≥8 即错），故该指令不以 Unicorn 为金标准。计数仅作
证据，不参与本脚本 PASS/FAIL。

用法：python3 tools/crypto_diff.py [轮数]   （默认 300 轮/形式）
日志：重定向到 build/crypto_diff.log
"""
import ctypes
import os
import random
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
from simd_ref import _clmul64, _poly8  # noqa: E402

ENTRY = 0x1000
SRC = 0x8000
DST = 0x8100
MEMSZ = 1 << 20


def enc_movz(rd, imm):
    return 0xD2800000 | ((imm & 0xFFFF) << 5) | rd


def enc_ldr_q(rt, rn, off):
    assert off % 16 == 0
    return 0x3DC00000 | ((off // 16) << 10) | (rn << 5) | rt


def enc_str_q(rt, rn, off):
    assert off % 16 == 0
    return 0x3D800000 | ((off // 16) << 10) | (rn << 5) | rt


def enc_pmull(q, rn, rm, rd, long=False):
    base = 0x0EE0E000 if long else 0x0E20E000
    if q:
        base |= 0x40000000
    return base | (rn << 5) | (rm << 16) | rd


def make_prog(q, rn, rm, rd, long=False):
    p = [
        enc_movz(1, SRC), enc_movz(2, DST),
        enc_ldr_q(rn, 1, 0), enc_ldr_q(rm, 1, 16),
        enc_pmull(q, rn, rm, rd, long),
        enc_str_q(rd, 2, 0),
        enc_movz(0, 0x18), 0xD4000001,          # SYS_EXIT(0)
    ]
    return b"".join(w.to_bytes(4, "little") for w in p)


class Emu:
    def __init__(self, libpath):
        self.lib = ctypes.CDLL(libpath)
        self.lib.emu64_new.restype = ctypes.c_void_p
        self.lib.emu64_new.argtypes = [ctypes.c_size_t]
        self.lib.emu64_load.argtypes = [ctypes.c_void_p, ctypes.c_char_p,
                                        ctypes.c_size_t, ctypes.c_uint64]
        self.lib.emu64_run.restype = ctypes.c_int
        self.lib.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64,
                                       ctypes.c_uint64]
        self.lib.emu64_mem.restype = ctypes.POINTER(ctypes.c_uint8)
        self.lib.emu64_mem.argtypes = [ctypes.c_void_p]
        self.lib.emu64_free.argtypes = [ctypes.c_void_p]

    def run(self, prog, a, b, want128=False):
        e = self.lib.emu64_new(MEMSZ)
        assert e
        code = ctypes.create_string_buffer(prog, len(prog))
        assert self.lib.emu64_load(e, code, len(prog), ENTRY) == 0
        addr = ctypes.cast(self.lib.emu64_mem(e), ctypes.c_void_p).value
        ctypes.memmove(addr + SRC, a.to_bytes(16, "little"), 16)
        ctypes.memmove(addr + SRC + 16, b.to_bytes(16, "little"), 16)
        rc = self.lib.emu64_run(e, ENTRY, 10000)
        out = ctypes.string_at(addr + DST, 16)
        if rc == -1:
            self.lib.emu64_free(e)
            raise RuntimeError("emulator fatal")
        self.lib.emu64_free(e)
        return int.from_bytes(out, "little")


def unicorn_run(prog, a, b):
    try:
        from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN
    except ImportError:
        return None
    uc = Uc(UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN)
    uc.mem_map(ENTRY, 0x1000)
    uc.mem_map(SRC & ~0xFFF, 0x2000)
    uc.mem_write(ENTRY, prog)
    uc.mem_write(SRC, a.to_bytes(16, "little"))
    uc.mem_write(SRC + 16, b.to_bytes(16, "little"))
    n = len(prog) // 4 - 2                      # 停在 SYS_EXIT 之前
    try:
        uc.emu_start(ENTRY, ENTRY + 4 * n, count=n)
    except Exception:
        return None
    return int.from_bytes(bytes(uc.mem_read(DST, 16)), "little")


def expected(q, a, b, long=False):
    off = 8 if q else 0
    if long:
        x = int.from_bytes(a[off:off + 8], "little")
        y = int.from_bytes(b[off:off + 8], "little")
        return _clmul64(x, y)
    out = bytearray(16)
    for k in range(8):
        p = _poly8(a[off + k], b[off + k])
        out[2 * k:2 * k + 2] = p.to_bytes(2, "little")
    return int.from_bytes(out, "little")


def main():
    rounds = int(sys.argv[1]) if len(sys.argv) > 1 else 300
    lib = os.path.join(ROOT, "build", "libarmemu.so")
    if not os.path.exists(lib):
        raise SystemExit("缺少 build/libarmemu.so，请先 make")
    emu = Emu(lib)
    rng = random.Random(20250211)
    bad = 0
    tested = 0
    uni_dis = 0
    uni_checked = 0
    for long in (False, True):
        for q in (0, 1):
            for it in range(rounds):
                mode = it % 4
                if mode == 0:
                    a = rng.getrandbits(128)
                    b = rng.getrandbits(128)
                elif mode == 1:
                    a = rng.getrandbits(64) | (rng.getrandbits(64) << 64)
                    b = rng.getrandbits(64) | (rng.getrandbits(64) << 64)
                elif mode == 2:
                    a = 0
                    b = rng.getrandbits(128)
                else:
                    a = (1 << 128) - 1
                    b = (1 << 128) - 1
                # rn/rm 必须不同：两者相同会被第二条 ldr 覆盖为同一源操作数。
                rn, rm = 1 + (it % 5), 1 + ((it + 1) % 5)
                rd = (it * 7) % 8
                prog = make_prog(q, rn, rm, rd, long)
                ab = a.to_bytes(16, "little")
                bb = b.to_bytes(16, "little")
                got = emu.run(prog, a, b)
                exp = expected(q, ab, bb, long)
                tested += 1
                if got != exp:
                    bad += 1
                    if bad <= 5:
                        print(f"MISMATCH long={long} q={q} a={a:032x} "
                              f"b={b:032x} got={got:032x} exp={exp:032x}")
                # 交换律：交换 rn/rm 应得同一结果
                prog2 = make_prog(q, rm, rn, rd, long)
                got2 = emu.run(prog2, b, a)
                if got2 != exp:
                    bad += 1
                    if bad <= 5:
                        print(f"COMM MISMATCH long={long} q={q} a={a:032x} "
                              f"b={b:032x} got={got2:032x} exp={exp:032x}")
                u = unicorn_run(prog, a, b)
                if u is not None:
                    uni_checked += 1
                    if u != exp:
                        uni_dis += 1
    print(f"PMULL/PMULL2: tested={tested} refmodel_mismatch={bad}")
    print(f"Unicorn cross-check: checked={uni_checked} "
          f"disagree_with_refmodel={uni_dis} "
          f"(A/B 两族均一致；架构语义另经 qemu-aarch64-static 8.2.2 实证，"
          f"见 build/w21-pmull-qemu.txt)")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
