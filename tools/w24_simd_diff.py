#!/usr/bin/env python3
"""w24_simd_diff.py — 波24：SMIN/UMAX/SMAX/UMIN + MVN/NOT + XTN/XTN2
armemu vs Unicorn vs Python 参考的差分校验（随机 lane 模式）。

用法: python3 tools/w24_simd_diff.py [libarmemu.so 路径]
默认载入 build/libarmemu.so；需要 Unicorn（pip）与 clang 生成的编码族。
退出码 0=全部一致，1=存在 mismatch。
"""
import ctypes
import os
import random
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN
from unicorn.arm64_const import UC_ARM64_REG_X1, UC_ARM64_REG_X2

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
MEM = 1 << 20


def load_lib(path):
    lib = ctypes.CDLL(path)
    lib.emu64_new.restype = ctypes.c_void_p
    lib.emu64_new.argtypes = [ctypes.c_size_t]
    lib.emu64_load.argtypes = [ctypes.c_void_p, ctypes.c_char_p,
                               ctypes.c_size_t, ctypes.c_uint64]
    lib.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64,
                              ctypes.c_uint64]
    lib.emu64_mem.restype = ctypes.POINTER(ctypes.c_char * MEM)
    return lib


# x1=src(0x2000)：v1@[0x2000]、v2@[0x2010]；x2=脏 dest(0x3000)；
# ldur q0,[x2](脏) ; ldur q1,[x1] ; ldur q2,[x1,#0x10] ; op ; stur q0,[x1,#32]
def prog(op):
    ws = [0xD2840001, 0xD2860002, 0x3CC00040, 0x3CC00021,
          0x3CC10022, op, 0x3C820020]
    return b"".join(struct.pack("<I", w) for w in ws), len(ws) * 4


def run_arm(lib, v1, v2, dirty, op):
    e = lib.emu64_new(MEM)
    code, n = prog(op)
    lib.emu64_load(e, code, n, 0x1000)
    m = lib.emu64_mem(e)
    m[0][0x2000:0x2010] = v1
    m[0][0x2010:0x2020] = v2
    m[0][0x3000:0x3010] = dirty
    lib.emu64_run(e, 0x1000, 100)
    return bytes(m[0][0x2020:0x2030])


def run_uc(v1, v2, dirty, op):
    uc = Uc(UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN)
    uc.mem_map(0, MEM)
    code, n = prog(op)
    uc.mem_write(0x1000, code)
    uc.mem_write(0x2000, v1)
    uc.mem_write(0x2010, v2)
    uc.mem_write(0x3000, dirty)
    uc.reg_write(UC_ARM64_REG_X1, 0x2000)
    uc.reg_write(UC_ARM64_REG_X2, 0x3000)
    uc.emu_start(0x1000, 0x1000 + n)
    return bytes(uc.mem_read(0x2020, 16))


def minmax_ref(v1, v2, op, u, size, q):
    lb = 1 << size
    nl = (16 if q else 8) // lb
    out = bytearray(16)
    for i in range(nl):
        a = int.from_bytes(v1[i * lb:(i + 1) * lb], "little")
        b = int.from_bytes(v2[i * lb:(i + 1) * lb], "little")
        if u:
            r = b if (b < a if op == "min" else b > a) else a
        else:
            bits = lb * 8
            sa = a - (1 << bits) if a >> (bits - 1) else a
            sb = b - (1 << bits) if b >> (bits - 1) else b
            r = b if (sb < sa if op == "min" else sb > sa) else a
        out[i * lb:(i + 1) * lb] = r.to_bytes(lb, "little")
    return bytes(out)


def mvn_ref(v1, q):
    n = 16 if q else 8
    out = bytearray(16)
    for i in range(n):
        out[i] = (~v1[i]) & 0xFF
    return bytes(out)


def xtn_ref(v1, dirty, size, q):
    lb = 1 << size
    slb = lb * 2
    nl = 8 // lb
    out = bytearray(16)
    if q:
        out[:8] = dirty[:8]
    for i in range(nl):
        out[(8 if q else 0) + i * lb:(8 if q else 0) + (i + 1) * lb] = \
            v1[i * slb:i * slb + lb]
    return bytes(out)


def enc_minmax(op, u, q, size, rm=2, rn=1, rd=0):
    base = 0x0E206C00 if op == "min" else 0x0E206400
    return base | (u << 29) | (q << 30) | (size << 22) | (rm << 16) | (rn << 5) | rd


def main():
    libpath = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        ROOT, "build", "libarmemu.so")
    lib = load_lib(libpath)
    random.seed(24)
    cases = bad = 0
    dirty = bytes(random.getrandbits(8) for _ in range(16))
    for op in ("min", "max"):
        for u in (0, 1):
            for size in (0, 1, 2):
                for q in (0, 1):
                    for _ in range(12):
                        v1 = bytes(random.getrandbits(8) for _ in range(16))
                        v2 = bytes(random.getrandbits(8) for _ in range(16))
                        ow = enc_minmax(op, u, q, size)
                        a = run_arm(lib, v1, v2, dirty, ow)
                        c = run_uc(v1, v2, dirty, ow)
                        r = minmax_ref(v1, v2, op, u, size, q)
                        cases += 1
                        if not (a == c == r):
                            bad += 1
                            print("MINMAX MISMATCH", op, u, q, size,
                                  hex(ow), a.hex(), c.hex(), r.hex())
    for q in (0, 1):
        for _ in range(20):
            v1 = bytes(random.getrandbits(8) for _ in range(16))
            v2 = bytes(random.getrandbits(8) for _ in range(16))
            ow = 0x2E205800 | (q << 30) | (1 << 5)
            a = run_arm(lib, v1, v2, dirty, ow)
            c = run_uc(v1, v2, dirty, ow)
            r = mvn_ref(v1, q)
            cases += 1
            if not (a == c == r):
                bad += 1
                print("MVN MISMATCH", q, a.hex(), c.hex(), r.hex())
    for size in (0, 1, 2):
        for q in (0, 1):
            for _ in range(20):
                v1 = bytes(random.getrandbits(8) for _ in range(16))
                v2 = bytes(random.getrandbits(8) for _ in range(16))
                ow = 0x0E212800 | (q << 30) | (size << 22) | (1 << 5)
                a = run_arm(lib, v1, v2, dirty, ow)
                c = run_uc(v1, v2, dirty, ow)
                r = xtn_ref(v1, dirty, size, q)
                cases += 1
                if not (a == c == r):
                    bad += 1
                    print("XTN MISMATCH", size, q, a.hex(), c.hex(), r.hex())
    print("cases=%d mismatches=%d" % (cases, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
