#!/usr/bin/env python3
"""boot_android_run.py — Android 引导全量串口取证（等价 cli/androidboot，但不限 8KB）

cli/main.go 的 C shim 为保留早期日志只截尾部 8KB；本工具用同一 libarmemu ABI
采集完整输出到日志，便于定位 FirstStageMount 之后的内核/init 行。

用法:
  python3 tools/boot_android_run.py \
      --boot build/android/boot.img --vendor-boot build/android/vendor_boot-blk.img \
      --init-boot build/android/init_boot-blk.img --disk tools/assets/gsi-system.img \
      --max 900000000 --out build/w17-android-blk-full.log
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
    ap.add_argument("--boot", required=True)
    ap.add_argument("--vendor-boot", default="")
    ap.add_argument("--init-boot", default="")
    ap.add_argument("--dtb", default="")
    ap.add_argument("--disk", default="")
    ap.add_argument("--disk2", default="", help="第二 virtio-blk（vendor 分区，vdb）")
    # 波44：第三 virtio-blk（userdata 分区，vdc；需 DTB 含 virtio-blk@0a000800）
    ap.add_argument("--disk3", default="", help="第三 virtio-blk（userdata 分区，vdc）")
    ap.add_argument("--max", type=lambda x: int(x, 0), default=900_000_000)
    ap.add_argument("--jit", type=int, default=0)
    ap.add_argument("--out", required=True)
    ap.add_argument("--lib", default="")
    # 波31：--tee PATH 把 guest 串口实时落盘（回调即写即 flush），长跑不再
    # 盲等结束时才可见；便于提前发现 panic / zygote 事件并中止。
    ap.add_argument("--tee", default="")
    # 波35：跑完把 framebuffer 扫描区（默认 GPA 0x5F00_0000，1280x720 XRGB8888）
    # 读出成 PPM，作为 D1「能出画」的验收通道。
    ap.add_argument("--fb-out", default="")
    ap.add_argument("--fb-gpa", type=lambda x: int(x, 0), default=0x5F000000)
    ap.add_argument("--fb-width", type=int, default=1280)
    ap.add_argument("--fb-height", type=int, default=720)
    a = ap.parse_args()

    libpath = a.lib if a.lib else os.path.join(ROOT, "build", "libarmemu.so")
    lib = ctypes.CDLL(libpath)
    lib.emu64_new.restype = ctypes.c_void_p
    lib.emu64_new.argtypes = [ctypes.c_size_t]
    lib.armemu_machine_default.restype = ctypes.c_void_p
    lib.armemu_machine_default.argtypes = [ctypes.c_void_p]
    lib.armemu_machine_blk_attach.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    lib.armemu_machine_blk_attach.restype = ctypes.c_int
    lib.armemu_machine_blk2_attach.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    lib.armemu_machine_blk2_attach.restype = ctypes.c_int
    lib.armemu_machine_blk3_attach.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    lib.armemu_machine_blk3_attach.restype = ctypes.c_int
    lib.armemu_boot_android_setup.restype = ctypes.c_int
    lib.armemu_boot_android_setup.argtypes = [
        ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t,
        ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t,
        ctypes.c_char_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_uint64)]
    lib.emu64_set_jit.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.emu64_run.restype = ctypes.c_int
    lib.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64,
                              ctypes.c_uint64]
    lib.emu64_cycles.restype = ctypes.c_uint64
    lib.emu64_cycles.argtypes = [ctypes.c_void_p]
    lib.emu64_pc.restype = ctypes.c_uint64
    lib.emu64_pc.argtypes = [ctypes.c_void_p]
    lib.emu64_last_error.restype = ctypes.c_int
    lib.emu64_last_error.argtypes = [ctypes.c_void_p]

    OUT_FN = ctypes.CFUNCTYPE(None, ctypes.c_char_p, ctypes.c_void_p)
    outs = []
    tee_fp = open(os.path.join(ROOT, a.tee), "w") if a.tee else None
    def on_out(s, u):
        line = s.decode(errors="replace")
        outs.append(line)
        if tee_fp is not None:
            tee_fp.write(line)
            tee_fp.flush()
    out_fn = OUT_FN(on_out)
    lib.emu64_on_output.argtypes = [ctypes.c_void_p, OUT_FN, ctypes.c_void_p]

    def rd(p):
        return open(os.path.join(ROOT, p), "rb").read() if p else b""

    # 波28：磁盘镜像只把路径交给 C 层 blk_attach（pread/pwrite 按需），不再
    # 读入 Python——原实现 map(rd,...) 会把 2GB 的 gsi-system.img 整读进宿主
    # 内存，在容器可用内存紧张时 OOM 杀死模拟进程。磁盘内容变量不会被使用。
    boot, vb, ib, dtb = map(rd, (a.boot, a.vendor_boot, a.init_boot, a.dtb))
    memsize = 0x40000000 + (1 << 30) + (64 << 20)
    e = lib.emu64_new(memsize)
    if not e:
        raise SystemExit("emu64_new failed")
    m = lib.armemu_machine_default(e)
    if a.disk:
        rc = lib.armemu_machine_blk_attach(m, a.disk.encode())
        if rc != 0:
            raise SystemExit("blk attach failed: %s" % a.disk)
    if a.disk2:
        rc = lib.armemu_machine_blk2_attach(m, a.disk2.encode())
        if rc != 0:
            raise SystemExit("blk2 attach failed: %s" % a.disk2)
    if a.disk3:
        rc = lib.armemu_machine_blk3_attach(m, a.disk3.encode())
        if rc != 0:
            raise SystemExit("blk3(userdata) attach failed: %s" % a.disk3)

    cboot = ctypes.create_string_buffer(boot, len(boot))
    cvb = ctypes.create_string_buffer(vb, len(vb)) if vb else None
    cib = ctypes.create_string_buffer(ib, len(ib)) if ib else None
    cdtb = ctypes.create_string_buffer(dtb, len(dtb)) if dtb else None
    entry = ctypes.c_uint64()
    rc_setup = lib.armemu_boot_android_setup(
        e, cboot, len(boot), cvb, len(vb), cib, len(ib), cdtb, len(dtb),
        ctypes.byref(entry))
    if rc_setup != 0:
        raise SystemExit("android setup failed: %d" % rc_setup)

    lib.emu64_on_output(e, out_fn, None)
    lib.emu64_set_jit(e, a.jit)
    t0 = time.monotonic()
    rc = lib.emu64_run(e, entry.value, a.max)
    wall = time.monotonic() - t0
    if a.fb_out:
        lib.emu64_mem.restype = ctypes.POINTER(ctypes.c_uint8)
        lib.emu64_mem.argtypes = [ctypes.c_void_p]
        mem = lib.emu64_mem(e)
        n = a.fb_width * a.fb_height * 4
        raw = bytes(mem[a.fb_gpa:a.fb_gpa + n])
        rgb = bytearray(a.fb_width * a.fb_height * 3)
        j = 0
        for i in range(0, n, 4):
            rgb[j] = raw[i + 2]
            rgb[j + 1] = raw[i + 1]
            rgb[j + 2] = raw[i]
            j += 3
        with open(os.path.join(ROOT, a.fb_out), "wb") as f:
            f.write(b"P6\n%d %d\n255\n" % (a.fb_width, a.fb_height))
            f.write(rgb)
        print("fb dump: %s (%d B rgb)" % (a.fb_out, len(rgb)))
    serial = "".join(outs)
    summary = {
        "rc": rc, "cycles": lib.emu64_cycles(e), "pc": lib.emu64_pc(e),
        "err": lib.emu64_last_error(e), "entry": entry.value,
        "wall_s": round(wall, 3),
        "serial_bytes": len(serial.encode()),
        "serial_sha256": hashlib.sha256(serial.encode()).hexdigest(),
        "disk": a.disk,
        "disk2": a.disk2,
        "disk3": a.disk3,
    }
    with open(os.path.join(ROOT, a.out), "w") as f:
        f.write(json.dumps(summary, ensure_ascii=False) + "\n")
        f.write(serial)
    print(json.dumps(summary, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
