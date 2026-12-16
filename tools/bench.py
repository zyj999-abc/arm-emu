#!/usr/bin/env python3
"""bench.py — arm-emu 性能基准采集（波5 JIT-01）

口径与 docs/research/arm64-emulation.md §1 对齐：
  - 同一 guest 程序、同一 entry、同一内存布局；
  - 每轮新建 emu64 实例，只对 emu64_run() 计时（CLOCK_MONOTONIC）；
  - 动态指令数取自内核精确计数 emu64_cycles()；
  - 多轮取中位数，规避容器负载抖动。

基准程序（tools/programs/）：
  - bench_int.asm  紧整数循环，5 条/迭代（ADD×3、SUBS、B.NE），≈2.5e8 条指令
  - bench_mem.asm  访存混合循环，7 条/迭代（LDR/ADD/STR/ADD×2/SUBS/B.NE），≈3.5e8 条指令

用法：
  python3 tools/bench.py                       # 两个基准各 5 轮，日志 build/bench-baseline.log
  python3 tools/bench.py --rounds 7 --tag jit # 自定义轮数/日志名
  python3 tools/bench.py --suite int          # 仅紧整数
"""
import argparse
import os
import re
import subprocess
import sys
from datetime import datetime

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
BUILD = os.path.join(ROOT, "build")
RUNNER = os.path.join(BUILD, "bench_runner")
CC = os.environ.get("CC", "clang")
# 与 Makefile 默认 CFLAGS 对齐（-O1），保证基准即交付配置，不虚高。
CPPFLAGS = [
    "-std=c11", "-O1", "-g", "-Wall", "-Wextra",
    "-DARMEMU_PHYS_BASE=" + os.environ.get("BOOT_PHYS_BASE", "0x40000000"),
    "-DARMEMU_DRAM_MB=" + os.environ.get("BOOT_MEM_MB", "1024"),
]
SRCS = [os.path.join(ROOT, "core", f) for f in ("arm64.c", "machine.c", "boot.c")]

SUITES = {
    "int": ("programs", "bench_int.asm", "紧整数循环 (ADD×3/SUBS/B.NE)"),
    "mem": ("programs", "bench_mem.asm", "访存混合循环 (LDR/ADD/STR/ADD×2/SUBS/B.NE)"),
    "fp": ("bench", "bench_fp.asm",
           "FP/NEON 混合循环（标量 FP+NEON FP+整数向量；见 tools/bench/bench_fp.asm）"),
}

# 波7a：fp 套件固定输出三种模式，便于同口径对比。
FP_MODES = [
    ("jit-off", {"ARMEMU_JIT": "0"}, "解释器（旧基线）"),
    ("jit-old", {"ARMEMU_JIT": "1", "ARMEMU_JIT_FP": "0"},
     "JIT on，FP/NEON 仍走解释器回退（旧覆盖）"),
    ("jit-new", {"ARMEMU_JIT": "1"}, "JIT on，发射 FP/NEON helper（新覆盖）"),
]


def build_runner():
    if os.path.exists(RUNNER) and all(
        os.path.getmtime(s) <= os.path.getmtime(RUNNER)
        for s in SRCS + [os.path.join(HERE, "bench_runner.c")]
    ):
        return
    cmd = [CC] + CPPFLAGS + ["-I" + os.path.join(ROOT, "core"), "-o", RUNNER,
                             os.path.join(HERE, "bench_runner.c")] + SRCS + ["-lm"]
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=ROOT)
    with open(os.path.join(BUILD, "bench_build.log"), "w") as f:
        f.write(" ".join(cmd) + "\n" + r.stdout + r.stderr)
    if r.returncode != 0:
        raise SystemExit("bench_runner 构建失败，见 build/bench_build.log")


def assemble(name, subdir="programs"):
    src = os.path.join(HERE, subdir, name)
    out = os.path.join(BUILD, name.replace(".asm", ".bin"))
    r = subprocess.run([sys.executable, os.path.join(HERE, "asm.py"), src, "-o", out],
                       capture_output=True, text=True, cwd=ROOT)
    if r.returncode != 0:
        raise SystemExit(r.stdout + r.stderr)
    return out


def _parse_runner(text):
    """解析 bench_runner CSV：返回 (rows, median)。"""
    med = None
    rows = []
    for ln in text.splitlines():
        m = re.match(r"^median,([0-9.]+),(\d+),([0-9.]+)$", ln)
        if m:
            med = (float(m.group(1)), int(m.group(2)), float(m.group(3)))
        elif re.match(r"^\d+,", ln):
            p = ln.split(",")
            rows.append((int(p[0]), float(p[1]), int(p[2]), float(p[3])))
    return rows, med


def _log_rounds(log, rows):
    for (i, secs, insns, mips) in rows:
        log.write(f"round {i}: secs={secs:.6f} insns={insns} mips={mips:.3f}\n")


def run_fp(binpath, desc, rounds, log):
    """fp 套件：同一二进制在 jit-off / jit-old / jit-new 三模式下各跑 rounds 轮。"""
    results = {}
    for label, env_extra, note in FP_MODES:
        cmd = [RUNNER, binpath, str(rounds), "0x1000", "4"]
        env = dict(os.environ)
        env.update(env_extra)
        r = subprocess.run(cmd, capture_output=True, text=True, cwd=ROOT, env=env)
        rows, med = _parse_runner(r.stdout)
        log.write(f"## {desc} [{label}]（{note}）\n")
        log.write(f"# 命令: {' '.join(cmd)}\n")
        log.write(f"# 环境: {env_extra}\n")
        _log_rounds(log, rows)
        if med is None:
            log.write(f"ERROR[{label}]: runner 无 median 输出 rc={r.returncode}\n"
                      f"{r.stderr}\n\n")
            print(f"fp/{label}: ERROR rc={r.returncode}")
            continue
        log.write(f"MEDIAN[{label}]: secs={med[0]:.6f} insns={med[1]} "
                  f"mips={med[2]:.3f}\n\n")
        print(f"fp/{label:>8}: median {med[2]:.2f} M insn/s  "
              f"(secs={med[0]:.3f}, insns={med[1]}, rounds={len(rows)})")
        results[label] = {"median_mips": med[2], "median_secs": med[0],
                          "insns": med[1], "rounds": len(rows)}
    if {"jit-off", "jit-new"} <= set(results):
        base = results["jit-off"]["median_mips"]
        old = results.get("jit-old", {}).get("median_mips")
        new = results["jit-new"]["median_mips"]
        log.write(f"# 加速比（中位 M insn/s）：jit-new/jit-off={new / base:.3f}"
                  + (f"，jit-old/jit-off={old / base:.3f}" if old else "") + "\n")
        print(f"fp 加速比: jit-new/jit-off={new / base:.2f}x"
              + (f"，jit-old/jit-off={old / base:.2f}x" if old else ""))
    return results


def run_suite(key, rounds, log):
    subdir, name, desc = SUITES[key]
    binpath = assemble(name, subdir)
    if key == "fp":
        return run_fp(binpath, desc, rounds, log)
    cmd = [RUNNER, binpath, str(rounds), "0x1000", "4"]
    env = dict(os.environ)
    env.setdefault("ARMEMU_JIT", "0")
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=ROOT, env=env)
    lines = [ln for ln in r.stdout.splitlines() if ln.strip()]
    med = None
    rows = []
    for ln in lines:
        m = re.match(r"^median,([0-9.]+),(\d+),([0-9.]+)$", ln)
        if m:
            med = (float(m.group(1)), int(m.group(2)), float(m.group(3)))
        elif re.match(r"^\d+,", ln):
            p = ln.split(",")
            rows.append((int(p[0]), float(p[1]), int(p[2]), float(p[3])))
    log.write(f"## {desc}\n")
    log.write(f"# 命令: {' '.join(cmd)}\n")
    log.write(f"# ARMEMU_JIT={env.get('ARMEMU_JIT')}\n")
    _log_rounds(log, rows)
    if med:
        log.write(f"MEDIAN: secs={med[0]:.6f} insns={med[1]} "
                  f"mips={med[2]:.3f} ({key})\n\n")
        print(f"{key:>3}: median {med[2]:.2f} M insn/s  "
              f"(secs={med[0]:.3f}, insns={med[1]}, rounds={len(rows)})")
    else:
        log.write(f"ERROR: runner 无 median 输出 rc={r.returncode}\n{r.stderr}\n")
        print(f"{key:>3}: ERROR rc={r.returncode}")
        return None
    return {"key": key, "desc": desc, "median_mips": med[2], "median_secs": med[0],
            "insns": med[1], "rounds": len(rows)}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--tag", default=None, help="日志名后缀，默认按日期生成")
    ap.add_argument("--suite", choices=["all"] + list(SUITES), default="all")
    args = ap.parse_args()

    os.makedirs(BUILD, exist_ok=True)
    tag = args.tag or datetime.now().strftime("%Y%m%d-%H%M%S")
    logpath = os.path.join(BUILD, f"bench-{tag}.log")
    keys = list(SUITES) if args.suite == "all" else [args.suite]

    build_runner()
    results = {}
    with open(logpath, "w") as log:
        head = subprocess.run(["git", "-C", ROOT, "rev-parse", "--short", "HEAD"],
                              capture_output=True, text=True)
        log.write(f"# arm-emu benchmark  tag={tag}\n")
        log.write(f"# 时间: {datetime.now().isoformat(timespec='seconds')}\n")
        log.write(f"# HEAD: {head.stdout.strip()}\n")
        log.write(f"# 命令: python3 tools/bench.py --rounds {args.rounds} "
                  f"--suite {args.suite} --tag {tag}\n")
        log.write(f"# runner: {RUNNER}\n\n")
        for k in keys:
            res = run_suite(k, args.rounds, log)
            if res:
                results[k] = res
    print(f"\n日志: {logpath}")
    return 0 if results else 1


if __name__ == "__main__":
    sys.exit(main())
