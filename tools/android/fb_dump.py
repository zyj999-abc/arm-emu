#!/usr/bin/env python3
"""fb_dump.py — 波35：framebuffer 扫描区内容取证与出图（D1 第一段）

不依赖 Android：用裸机 guest 程序（默认 tools/programs/fb_scanout.asm 的汇编
产物）直接写扫描区并触碰 MMIO 寄存器，然后从宿主读回 guest RAM 的
0x5F00_0000 区域，输出 PPM 图并校验写入图案。

用法：
  python3 tools/asm.py tools/programs/fb_scanout.asm -o build/w35/fb_scanout.bin
  python3 tools/android/fb_dump.py --bin build/w35/fb_scanout.bin \
      --out build/w35/fb.ppm [--lib build/libarmemu.so]

验证点：
  * 扫描区每个 8B 槽 == 该槽 GPA（guest 程序写入的图案）；
  * PPM 可被标准工具打开（1280x720 RGB）。
"""
from __future__ import annotations

import argparse
import hashlib
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))

SCANOUT_GPA = 0x5F00_0000
WIDTH, HEIGHT = 1280, 720
BYTES_PER_PIX = 4


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--lib", default=os.path.join(ROOT, "build", "libarmemu.so"))
    ap.add_argument("--base", default="0x1000")
    ap.add_argument("--mem", type=lambda x: int(x, 0),
                    default=0x40000000 + (1 << 30) + (64 << 20))
    ap.add_argument("--scanout", type=lambda x: int(x, 0), default=SCANOUT_GPA)
    ap.add_argument("--width", type=int, default=WIDTH)
    ap.add_argument("--height", type=int, default=HEIGHT)
    ap.add_argument("--max", type=lambda x: int(x, 0), default=40_000_000)
    a = ap.parse_args()

    import ctypes
    lib = ctypes.CDLL(a.lib)
    lib.emu64_new.restype = ctypes.c_void_p
    lib.emu64_new.argtypes = [ctypes.c_size_t]
    lib.armemu_machine_default.restype = ctypes.c_void_p
    lib.armemu_machine_default.argtypes = [ctypes.c_void_p]
    lib.emu64_load.argtypes = [ctypes.c_void_p, ctypes.c_char_p,
                               ctypes.c_size_t, ctypes.c_uint64]
    lib.emu64_run.restype = ctypes.c_int
    lib.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64,
                              ctypes.c_uint64]
    lib.emu64_mem.restype = ctypes.POINTER(ctypes.c_uint8)
    lib.emu64_mem.argtypes = [ctypes.c_void_p]
    lib.emu64_cycles.restype = ctypes.c_uint64
    lib.emu64_cycles.argtypes = [ctypes.c_void_p]
    lib.emu64_reg.restype = ctypes.c_uint64
    lib.emu64_reg.argtypes = [ctypes.c_void_p, ctypes.c_int]

    e = lib.emu64_new(a.mem)
    if not e:
        raise SystemExit("emu64_new failed")
    m = lib.armemu_machine_default(e)
    blob = open(a.bin, "rb").read()
    cb = ctypes.create_string_buffer(blob, len(blob))
    base = int(a.base, 0)
    if lib.emu64_load(e, cb, len(blob), base) != 0:
        raise SystemExit("emu64_load failed")
    rc = lib.emu64_run(e, base, a.max)
    cyc = lib.emu64_cycles(e)
    mem = lib.emu64_mem(e)

    n = a.width * a.height * BYTES_PER_PIX
    if a.scanout + n > a.mem:
        raise SystemExit("scanout 超出内存")
    raw = bytes(mem[a.scanout:a.scanout + n])

    # 图案校验：每 8B 槽应等于该槽 GPA（小端）。
    import struct
    bad = 0
    checked = 0
    for off in range(0, n - n % 8, 8):
        want = a.scanout + off
        got = struct.unpack_from("<Q", raw, off)[0]
        checked += 1
        if got != want:
            bad += 1
            if bad <= 4:
                print(f"[mismatch] off={off:#x} got={got:#x} want={want:#x}")
    ok = bad == 0
    sha = hashlib.sha256(raw).hexdigest()

    # XRGB8888 -> RGB PPM
    rgb = bytearray(a.width * a.height * 3)
    j = 0
    for i in range(0, n, 4):
        b, g, r = raw[i], raw[i + 1], raw[i + 2]
        rgb[j] = r
        rgb[j + 1] = g
        rgb[j + 2] = b
        j += 3
    with open(a.out, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % (a.width, a.height))
        f.write(rgb)

    print(f"rc={rc} cycles={cyc} regs_w5={lib.emu64_reg(e, 5):#x} "
          f"regs_w6={lib.emu64_reg(e, 6):#x}")
    print(f"scanout={a.scanout:#x} bytes={n} checked={checked} bad={bad} "
          f"pattern={'PASS' if ok else 'FAIL'} sha256={sha[:16]}")
    print(f"ppm={a.out} ({len(rgb)} B)")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
