#!/usr/bin/env python3
"""boot_run.py — 波7c：真实 boot（Image+DTB+busybox initramfs）端到端度量

用与 cli/main.go 相同的调用序列（emu64_new(1G+64M) + armemu_machine_default
+ armemu_boot_setup_initrd + emu64_run）直接驱动 build/libarmemu.so，额外采集
解释器内部 `_cycles`（退役指令数）与墙钟，用于 JIT 关/开对照：
  - 串口字节流 sha256 + 全文（判断两条路径是否逐字节一致）
  - insn/s = cycles / wall
  - rc/pc/err
用法：
  python3 tools/boot_run.py --jit 0 --max 3000000000 --out build/wave7c-boot-off.log
"""
import argparse
import ctypes
import hashlib
import json
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--jit", type=int, default=0)
    ap.add_argument("--max", type=lambda x: int(x, 0), default=3_000_000_000)
    ap.add_argument("--image", default="build/Image")
    ap.add_argument("--dtb", default="build/board.dtb")
    ap.add_argument("--initrd", default="build/rootfs.cpio.gz")
    ap.add_argument("--out", required=True)
    a = ap.parse_args()

    lib = ctypes.CDLL(os.path.join(ROOT, "build", "libarmemu.so"))
    lib.emu64_new.restype = ctypes.c_void_p
    lib.emu64_new.argtypes = [ctypes.c_size_t]
    lib.emu64_free.argtypes = [ctypes.c_void_p]
    lib.emu64_load.argtypes = [ctypes.c_void_p, ctypes.c_char_p,
                               ctypes.c_size_t, ctypes.c_uint64]
    lib.armemu_machine_default.restype = ctypes.c_void_p
    lib.armemu_machine_default.argtypes = [ctypes.c_void_p]
    lib.armemu_machine_free.argtypes = [ctypes.c_void_p]
    lib.armemu_boot_setup_initrd.restype = ctypes.c_int
    lib.armemu_boot_setup_initrd.argtypes = [
        ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t,
        ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t,
        ctypes.POINTER(ctypes.c_uint64)]
    lib.emu64_set_jit.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.emu64_run.restype = ctypes.c_int
    lib.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64,
                              ctypes.c_uint64]
    lib.emu64_pc.restype = ctypes.c_uint64
    lib.emu64_pc.argtypes = [ctypes.c_void_p]
    lib.emu64_cycles.restype = ctypes.c_uint64
    lib.emu64_cycles.argtypes = [ctypes.c_void_p]
    lib.emu64_last_error.restype = ctypes.c_int
    lib.emu64_last_error.argtypes = [ctypes.c_void_p]
    lib.armemu_jit_stats.restype = None
    lib.armemu_jit_stats.argtypes = [ctypes.c_void_p,
                                      ctypes.POINTER(ctypes.c_uint64),
                                      ctypes.POINTER(ctypes.c_uint64),
                                      ctypes.POINTER(ctypes.c_uint64)]

    OUT_FN = ctypes.CFUNCTYPE(None, ctypes.c_char_p, ctypes.c_void_p)
    outs = []
    out_fn = OUT_FN(lambda s, u: outs.append(s.decode(errors="replace")))
    lib.emu64_on_output.argtypes = [ctypes.c_void_p, OUT_FN, ctypes.c_void_p]

    img = open(os.path.join(ROOT, a.image), "rb").read()
    dtb = open(os.path.join(ROOT, a.dtb), "rb").read()
    initrd = open(os.path.join(ROOT, a.initrd), "rb").read()

    # 波9 DEV-03：后备 = PHYS_BASE + 1GiB DRAM + 64MiB 余量 = 0x8400_0000，
    # 与 cli/main.go 默认一致；backing 惰性分配（mmap NORESERVE）
    memsize = 0x40000000 + (1 << 30) + (64 << 20)
    e = lib.emu64_new(memsize)
    if not e:
        raise SystemExit("emu64_new failed")
    m = lib.armemu_machine_default(e)
    entry = ctypes.c_uint64()
    rc_setup = lib.armemu_boot_setup_initrd(
        e, img, len(img), dtb, len(dtb), initrd, len(initrd),
        ctypes.byref(entry))
    if rc_setup != 0:
        raise SystemExit(f"boot_setup_initrd failed: {rc_setup}")
    lib.emu64_on_output(e, out_fn, None)
    lib.emu64_set_jit(e, a.jit)

    t0 = time.monotonic()
    rc = lib.emu64_run(e, entry.value, a.max)
    wall = time.monotonic() - t0
    cycles = lib.emu64_cycles(e)
    pc = lib.emu64_pc(e)
    err = lib.emu64_last_error(e)
    lk = ctypes.c_uint64(); hit = ctypes.c_uint64(); tr = ctypes.c_uint64()
    lib.armemu_jit_stats(e, ctypes.byref(lk), ctypes.byref(hit),
                         ctypes.byref(tr))
    serial = "".join(outs)
    summary = {
        "jit": a.jit, "rc": rc, "cycles": cycles, "wall_s": round(wall, 3),
        "insn_per_s": round(cycles / wall, 1) if wall else 0,
        "pc": pc, "err": err, "entry": entry.value,
        "serial_bytes": len(serial.encode()),
        "serial_sha256": hashlib.sha256(serial.encode()).hexdigest(),
        "jit_lookups": lk.value, "jit_hits": hit.value,
        "jit_translations": tr.value,
    }
    lib.armemu_machine_free(m)
    lib.emu64_free(e)

    log = os.path.join(ROOT, a.out)
    with open(log, "w") as f:
        f.write(json.dumps(summary, ensure_ascii=False) + "\n")
        f.write(serial)
    print(json.dumps(summary, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
