#!/usr/bin/env python3
"""difftest.py — C 内核 vs Python 参考模型 差分测试

对每个程序：同一二进制分别交给 core/*.c（经 tools/simd_shim.c 暴露向量寄存器，
build/libsimdshim.so）与 refmodel.py + simd_ref.py 执行，比较
返回码/PC/X0-X30/V0-V31/NZCV/输出/内存哈希；非法指令要求两侧同判非法。
程序可在 0x7FF0 写「进度标记」，失败时随差异一并打印以定位到块。
"""
import ctypes
import hashlib
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import asm
from refmodel import RefModel, RefError

CC = os.environ.get("CC", "clang")
PHYS = os.environ.get("BOOT_PHYS_BASE", "0x40000000")
MEMMB = os.environ.get("BOOT_MEM_MB", "1024")  # 波9 DEV-03：与 Makefile 默认契约一致
SHIM = os.path.join(ROOT, "build", "libsimdshim.so")
TRACE_ADDR = 0x7FF0


def _ensure_shim():
    """TD-03：把 simd_shim.c 与 core/*.c 编入独立 .so（core 只读复用）。"""
    srcs = [os.path.join(ROOT, "core", f) for f in ("arm64.c", "machine.c", "boot.c",
                                                    "virtio.c", "virtio_net.c")]
    srcs.append(os.path.join(HERE, "simd_shim.c"))
    if os.path.exists(SHIM) and all(os.path.getmtime(s) <= os.path.getmtime(SHIM) for s in srcs):
        return
    cmd = [CC, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-fPIC", "-shared",
           "-I" + os.path.join(ROOT, "core"),
           "-DARMEMU_PHYS_BASE=" + PHYS, "-DARMEMU_DRAM_MB=" + MEMMB,
           "-o", SHIM] + srcs + ["-lm"]
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=ROOT)
    with open(os.path.join(ROOT, "build", "simdshim_build.log"), "w") as f:
        f.write(" ".join(cmd) + "\n" + r.stdout + r.stderr)
    if r.returncode != 0:
        raise RuntimeError("libsimdshim.so 构建失败，见 build/simdshim_build.log")


_ensure_shim()
LIB = ctypes.CDLL(SHIM, mode=ctypes.RTLD_GLOBAL)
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
LIB.armemu_uart_putc.restype = ctypes.c_int
LIB.armemu_uart_putc.argtypes = [ctypes.c_void_p, ctypes.c_char]
LIB.emu64_simd_dump.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint8)]

OUT_FN = ctypes.CFUNCTYPE(None, ctypes.c_char_p, ctypes.c_void_p)


def _dump_fregs(e):
    buf = (ctypes.c_uint8 * 512)()
    LIB.emu64_simd_dump(e, buf)
    return [bytes(buf[i * 16:(i + 1) * 16]) for i in range(32)]


def run_c(blob, base=0x1000, memsize=1 << 20, push_char=None, jit=False):
    e = LIB.emu64_new(memsize)
    LIB.emu64_set_jit.argtypes = [ctypes.c_void_p, ctypes.c_int]
    LIB.emu64_set_jit(e, 1 if jit else 0)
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
        "fregs": _dump_fregs(e),
        "nzcv": LIB.emu64_nzcv(e),
        "fpsr": LIB.emu64_fpsr_get(e),
        "out": outs,
        "err": LIB.emu64_last_error(e),
        "mem_sha": hashlib.sha256(
            ctypes.string_at(LIB.emu64_mem(e), LIB.emu64_memsize(e))).hexdigest(),
    }
    mem = ctypes.string_at(LIB.emu64_mem(e), 0x8000)
    res["marker"] = int.from_bytes(mem[TRACE_ADDR:TRACE_ADDR + 8], "little")
    LIB.emu64_free(e)
    return res


def run_py(blob, base=0x1000, memsize=1 << 20, push_char=None):
    m = RefModel(memsize)
    if push_char is not None:
        m.machine.uart.putc(push_char)
    m.load(blob, base)
    try:
        r = m.run(base)
        illegal = False
    except RefError:
        r = None
        illegal = True
    res = {
        "rc": 0 if (r and r["pc"] == 0) else 1,
        "pc": r["pc"] if r else -1,
        "regs": r["regs"] if r else [],
        "fregs": r["fregs"] if r else [],
        "nzcv": r["nzcv"] if r else 0,
        "fpsr": r["fpsr"] if r else 0,
        "out": r["out"] if r else [],
        "err": 0,
        "mem_sha": r["mem_sha"] if r else "",
        "marker": int.from_bytes(m.mem[TRACE_ADDR:TRACE_ADDR + 8], "little"),
        "illegal": illegal,
    }
    return res


def compare(a, b):
    ca_illegal = bool(a["rc"] == -1 or a.get("illegal"))
    py_illegal = bool(b["rc"] == -1 or b.get("illegal"))
    if ca_illegal != py_illegal:
        return ["legality(core=%s/%d py=%s)" % (a["rc"], a.get("err", 0), b["rc"])]
    if ca_illegal:
        return []                       # 双侧同判非法即一致
    diffs = []
    for k in ("rc", "pc", "nzcv", "fpsr", "out", "mem_sha"):
        if a[k] != b[k]:
            diffs.append(k)
    for i, (x, y) in enumerate(zip(a["regs"], b["regs"])):
        if x != y:
            diffs.append(f"x{i}")
    for i, (x, y) in enumerate(zip(a["fregs"], b["fregs"])):
        if x != y:
            diffs.append(f"v{i}")
    return diffs


def _fpvec_cases():
    """波7a：惰性导入 fpvec_diff 的 FP/NEON 用例（避免与 difftest 循环导入）。"""
    try:
        import fpvec_diff
        return list(fpvec_diff.CASES)
    except Exception as e:              # noqa: BLE001
        print(f"[FPVEC-IMPORT-ERR] {e}")
        return []


def main():
    progdir = os.path.join(HERE, "programs")
    files = sorted(f for f in os.listdir(progdir) if f.endswith(".asm"))
    if not files:
        print("没有找到程序"); return 1
    bad = jit_bad = 0
    push = os.environ.get("PUSH_CHAR") or None
    for f in files:
        text = open(os.path.join(progdir, f)).read()
        try:
            blob, _ = asm.assemble(text, base=0x1000)
        except Exception as ex:
            print(f"[ASM-ERR] {f}: {ex}"); bad += 1; continue
        # 解释器与 JIT 两种模式分别对拍 Python oracle（含 FPSR）。
        ra = run_c(blob, push_char=push)
        rj = run_c(blob, push_char=push, jit=True)
        rb = run_py(blob, push_char=push)
        d = compare(ra, rb)
        dj = compare(rj, rb)
        tag = "PASS" if not (d or dj) else "FAIL"
        extra = f"  marker={ra['marker']} vx_marker={rb['marker']}"
        if d:
            extra += f"  interp_diffs={d[:8]}"
        if dj:
            extra += f"  jit_diffs={dj[:8]}"
            jit_bad += 1
        print(f"[{tag}] {f}  out={ra['out']}  nzcv={ra['nzcv']:#x}  "
              f"pc={ra['pc']:#x}{extra}")
        if d:
            bad += 1

    # 波7a FP/NEON 逐指令用例：同样要求解释器与 JIT 均与参考模型一致。
    fcases = _fpvec_cases()
    fpass = fbad = 0
    for name, blob in fcases:
        ra = run_c(blob, base=0x1000)
        rj = run_c(blob, base=0x1000, jit=True)
        rb = run_py(blob, base=0x1000)
        d = compare(ra, rb)
        dj = compare(rj, rb)
        if d or dj:
            fbad += 1
            print(f"[FAIL-fpvec] {name}  interp={d[:8]}  jit={dj[:8]}")
        else:
            fpass += 1
    print(f"---- {len(files) - bad}/{len(files)} asm passed "
          f"(interp vs ref; jit_fail={jit_bad})")
    print(f"---- {fpass}/{fpass + fbad} fpvec passed (interp+JIT vs ref)")
    return 1 if (bad or jit_bad or fbad) else 0


if __name__ == "__main__":
    sys.exit(main())
