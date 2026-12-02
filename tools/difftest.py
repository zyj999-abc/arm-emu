#!/usr/bin/env python3
"""difftest.py — C 内核 vs Python 参考模型 差分测试

对每个程序：同一二进制分别交给 core/arm64.c（经 ctypes 桥）与 refmodel.py
执行，比较 返回码/PC/寄存器/NZCV/输出/内存哈希，全部一致才通过。
"""
import ctypes
import hashlib
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import asm
from refmodel import RefModel

LIB = ctypes.CDLL(os.path.normpath(os.path.join(HERE, "..", "build", "libarmemu.so")))
LIB.emu64_new.restype = ctypes.c_void_p
LIB.emu64_new.argtypes = [ctypes.c_size_t]
LIB.emu64_free.argtypes = [ctypes.c_void_p]
LIB.emu64_load.restype = ctypes.c_int
LIB.emu64_load.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint64]
LIB.emu64_run.restype = ctypes.c_int
LIB.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64]
LIB.emu64_reg.restype = ctypes.c_uint64
LIB.emu64_reg.argtypes = [ctypes.c_void_p, ctypes.c_int]
LIB.emu64_pc.restype = ctypes.c_uint64
LIB.emu64_pc.argtypes = [ctypes.c_void_p]
LIB.emu64_nzcv.restype = ctypes.c_uint32
LIB.emu64_nzcv.argtypes = [ctypes.c_void_p]
LIB.emu64_mem.restype = ctypes.POINTER(ctypes.c_uint8)
LIB.emu64_mem.argtypes = [ctypes.c_void_p]
LIB.emu64_memsize.restype = ctypes.c_size_t
LIB.emu64_memsize.argtypes = [ctypes.c_void_p]
LIB.emu64_last_error.restype = ctypes.c_int
LIB.emu64_last_error.argtypes = [ctypes.c_void_p]
LIB.armemu_machine_default.restype = ctypes.c_void_p
LIB.armemu_machine_default.argtypes = [ctypes.c_void_p]
LIB.armemu_machine_free.argtypes = [ctypes.c_void_p]
LIB.armemu_uart_putc.restype = ctypes.c_int
LIB.armemu_uart_putc.argtypes = [ctypes.c_void_p, ctypes.c_char]

OUT_FN = ctypes.CFUNCTYPE(None, ctypes.c_char_p, ctypes.c_void_p)


def run_c(blob, base=0x1000, memsize=1 << 20, push_char=None):
    e = LIB.emu64_new(memsize)
    if not e:
        raise RuntimeError("emu64_new failed")
    m = LIB.armemu_machine_default(e)
    if push_char is not None:
        LIB.armemu_uart_putc(m, push_char.encode())
    if LIB.emu64_load(e, blob, len(blob), base) != 0:
        raise RuntimeError("load failed")
    outs = []
    cb = OUT_FN(lambda s, u: outs.append(s.decode(errors="replace")))
    LIB.emu64_on_output(e, cb, None)
    rc = LIB.emu64_run(e, base, 1_000_000)
    res = {
        "rc": rc,
        "pc": LIB.emu64_pc(e),
        "regs": [LIB.emu64_reg(e, i) for i in range(31)],
        "nzcv": LIB.emu64_nzcv(e),
        "out": outs,
        "err": LIB.emu64_last_error(e),
        "mem_sha": hashlib.sha256(
            ctypes.string_at(LIB.emu64_mem(e), LIB.emu64_memsize(e))).hexdigest(),
    }
    LIB.emu64_free(e)
    return res


def run_py(blob, base=0x1000, memsize=1 << 20, push_char=None):
    m = RefModel(memsize)
    if push_char is not None:
        m.machine.uart.putc(push_char)
    m.load(blob, base)
    r = m.run(base)
    return {"rc": 0 if r["pc"] == 0 else 1, "pc": r["pc"], "regs": r["regs"],
            "nzcv": r["nzcv"], "out": r["out"], "err": 0, "mem_sha": r["mem_sha"]}


def compare(a, b):
    diffs = []
    for k in ("rc", "pc", "nzcv", "out", "mem_sha"):
        if a[k] != b[k]:
            diffs.append(k)
    for i, (x, y) in enumerate(zip(a["regs"], b["regs"])):
        if x != y:
            diffs.append(f"x{i}")
    return diffs


def main():
    progdir = os.path.join(HERE, "programs")
    files = sorted(f for f in os.listdir(progdir) if f.endswith(".asm"))
    if not files:
        print("没有找到程序"); return 1
    bad = 0
    push = os.environ.get("PUSH_CHAR") or None
    for f in files:
        text = open(os.path.join(progdir, f)).read()
        try:
            blob, _ = asm.assemble(text, base=0x1000)
        except Exception as ex:
            print(f"[ASM-ERR] {f}: {ex}"); bad += 1; continue
        ra, rb = run_c(blob, push_char=push), run_py(blob, push_char=push)
        d = compare(ra, rb)
        tag = "PASS" if not d else "FAIL"
        print(f"[{tag}] {f}  out={ra['out']}  nzcv={ra['nzcv']:#x}  pc={ra['pc']:#x}"
              + (f"  diffs={d}" if d else ""))
        if d:
            bad += 1
    print(f"---- {len(files) - bad}/{len(files)} passed")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
