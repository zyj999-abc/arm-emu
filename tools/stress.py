#!/usr/bin/env python3
"""stress.py — 波7c：JIT 长跑稳定性 / SMC 压力 / 异常路径双跑对拍

对每个 stress/*.asm 程序：同一二进制分别以 JIT 关（解释器）与 JIT 开
（块级 TCG）运行，按固定指令预算分块快照，逐块比对 PC/寄存器/NZCV/
SP/EL/DAIF/cycles/内存哈希/输出；任一区块不一致即报首差位置。
另含宿主注入的异步 IRQ（在 pc==块首边界调 emu64_raise_irq），
验证异常注入与翻译缓存不冲突。

用法：
  python3 tools/stress.py                 # 默认四个压力程序逐块对拍
  python3 tools/stress.py --chunk 8192    # 更细快照粒度（诊断用）
  python3 tools/stress.py --json build/wave7c-stress.json
  python3 tools/stress.py --long --rounds 3   # long_mix N 轮长跑对照
"""
import argparse
import ctypes
import hashlib
import json
import os
import statistics
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
BUILD = os.path.join(ROOT, "build")
sys.path.insert(0, HERE)
import asm  # noqa: E402

LIB = None
OUT_FN = ctypes.CFUNCTYPE(None, ctypes.c_char_p, ctypes.c_void_p)
HOOK_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p)

# 程序自身 marker 期望（0x7FF0/0x7FF8/0x8000）；防止两种模式同错也算通过
EXPECT = {
    "smc_selfmod.asm": {"0x7ff0": 8, "0x7ff8": 0, "out": "SMC SELFMOD OK"},
    "smc_cache_storm.asm": {"0x7ff0": 4096, "0x7ff8": 0, "out": "SMC STORM OK"},
    "exc_undef_el0.asm": {"0x7ff0": 707, "0x7ff8": 8, "out": "EXC UNDEF OK"},
    "exc_async.asm": {"0x7ff8": 8, "out": "EXC ASYNC OK"},
}


def load_lib():
    global LIB
    path = os.path.join(BUILD, "libarmemu.so")
    if not os.path.exists(path):
        subprocess.run(["make", "all"], cwd=ROOT, check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    LIB = ctypes.CDLL(path)
    LIB.emu64_new.restype = ctypes.c_void_p
    LIB.emu64_new.argtypes = [ctypes.c_size_t]
    LIB.emu64_free.argtypes = [ctypes.c_void_p]
    LIB.emu64_load.restype = ctypes.c_int
    LIB.emu64_load.argtypes = [ctypes.c_void_p, ctypes.c_char_p,
                               ctypes.c_size_t, ctypes.c_uint64]
    LIB.emu64_run.restype = ctypes.c_int
    LIB.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64]
    LIB.emu64_pc.restype = ctypes.c_uint64
    LIB.emu64_pc.argtypes = [ctypes.c_void_p]
    LIB.emu64_reg.restype = ctypes.c_uint64
    LIB.emu64_reg.argtypes = [ctypes.c_void_p, ctypes.c_int]
    LIB.emu64_sp.restype = ctypes.c_uint64
    LIB.emu64_sp.argtypes = [ctypes.c_void_p]
    LIB.emu64_nzcv.restype = ctypes.c_uint32
    LIB.emu64_nzcv.argtypes = [ctypes.c_void_p]
    LIB.emu64_daif.restype = ctypes.c_uint32
    LIB.emu64_daif.argtypes = [ctypes.c_void_p]
    LIB.emu64_el.restype = ctypes.c_uint32
    LIB.emu64_el.argtypes = [ctypes.c_void_p]
    LIB.emu64_cycles.restype = ctypes.c_uint64
    LIB.emu64_cycles.argtypes = [ctypes.c_void_p]
    LIB.emu64_last_error.restype = ctypes.c_int
    LIB.emu64_last_error.argtypes = [ctypes.c_void_p]
    LIB.emu64_mem.restype = ctypes.POINTER(ctypes.c_uint8)
    LIB.emu64_mem.argtypes = [ctypes.c_void_p]
    LIB.emu64_memsize.restype = ctypes.c_size_t
    LIB.emu64_memsize.argtypes = [ctypes.c_void_p]
    LIB.emu64_set_jit.restype = ctypes.c_int
    LIB.emu64_set_jit.argtypes = [ctypes.c_void_p, ctypes.c_int]
    LIB.emu64_jit_enabled.restype = ctypes.c_int
    LIB.emu64_jit_enabled.argtypes = [ctypes.c_void_p]
    LIB.emu64_on_output.argtypes = [ctypes.c_void_p, OUT_FN, ctypes.c_void_p]
    LIB.emu64_set_step_hook.argtypes = [ctypes.c_void_p, HOOK_FN, ctypes.c_void_p]
    LIB.emu64_raise_irq.restype = ctypes.c_int
    LIB.emu64_raise_irq.argtypes = [ctypes.c_void_p]
    LIB.emu64_inject_serror.restype = ctypes.c_int
    LIB.emu64_inject_serror.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    LIB.armemu_jit_stats.argtypes = [ctypes.c_void_p,
                                     ctypes.POINTER(ctypes.c_uint64),
                                     ctypes.POINTER(ctypes.c_uint64),
                                     ctypes.POINTER(ctypes.c_uint64)]
    return LIB


def rss_kb():
    try:
        with open("/proc/self/status") as f:
            for line in f:
                if line.startswith(("VmRSS:", "VmHWM:")):
                    yield line.split()[0], int(line.split()[1])
    except OSError:
        return


def snap(e):
    memsize = LIB.emu64_memsize(e)
    mem = ctypes.string_at(LIB.emu64_mem(e), memsize)
    s = {
        "pc": LIB.emu64_pc(e),
        "sp": LIB.emu64_sp(e),
        "el": LIB.emu64_el(e),
        "daif": LIB.emu64_daif(e),
        "nzcv": LIB.emu64_nzcv(e),
        "err": LIB.emu64_last_error(e),
        "cycles": LIB.emu64_cycles(e),
        "regs": [LIB.emu64_reg(e, i) for i in range(31)],
        "mem_sha": hashlib.sha256(mem).hexdigest(),
        "markers": [int.from_bytes(mem[a:a + 8], "little")
                    for a in (0x7FF0, 0x7FF8, 0x8000)],
    }
    return s


def diff_snap(a, b, keys=("pc", "sp", "el", "daif", "nzcv", "err",
                           "cycles", "mem_sha")):
    d = []
    for k in keys:
        if a[k] != b[k]:
            d.append(f"{k}: interp={a[k]!r} jit={b[k]!r}")
    for i, (x, y) in enumerate(zip(a["regs"], b["regs"])):
        if x != y:
            d.append(f"x{i}: interp={x:#x} jit={y:#x}")
    if a["markers"] != b["markers"]:
        d.append(f"markers: interp={[hex(v) for v in a['markers']]} "
                 f"jit={[hex(v) for v in b['markers']]}")
    return d


def make_hook(triggers):
    """triggers: [(addr, kind, count)] 或 [(addr, kind, count, reg, values)]；
    kind='irq'/'serror'。边沿触发（pc==addr 且上一拍不同），避免 JIT 链式
    hook 批次内重复计数；可选 reg/values 用 guest 可见状态门控注入点，使
    解释器与 JIT 在完全相同的架构状态下投递异常。"""
    state = {"prev": None, "counts": [0] * len(triggers),
              "fn": None}  # fn 持有 CFUNCTYPE，防止被 GC 变成悬垂指针
    kinds = [t[1] for t in triggers]
    addrs = [t[0] for t in triggers]
    limits = [t[2] for t in triggers]
    gate_regs = [t[3] if len(t) > 3 else None for t in triggers]
    gate_vals = [t[4] if len(t) > 4 else None for t in triggers]

    def cb(user):
        e = ctypes.cast(user, ctypes.c_void_p)
        pc = LIB.emu64_pc(e)
        if pc == state["prev"]:
            state["prev"] = pc
            return
        state["prev"] = pc
        for i, addr in enumerate(addrs):
            if pc == addr and state["counts"][i] < limits[i]:
                if gate_regs[i] is not None and \
                        LIB.emu64_reg(e, gate_regs[i]) not in gate_vals[i]:
                    continue
                state["counts"][i] += 1
                if kinds[i] == "irq":
                    LIB.emu64_raise_irq(e)
                else:
                    LIB.emu64_inject_serror(e, 0)
    state["fn"] = HOOK_FN(cb)
    return state["fn"], state


def run_mode(blob, jit, max_insns, chunk, hook_triggers=None, machine=False):
    e = LIB.emu64_new(1 << 20)
    if not e:
        raise RuntimeError("emu64_new failed")
    LIB.emu64_set_jit(e, 1 if jit else 0)
    if machine:
        LIB.armemu_machine_default(e)
    if LIB.emu64_load(e, blob, len(blob), 0x1000) != 0:
        raise RuntimeError("load failed")
    outs = []
    out_fn = OUT_FN(lambda s, u: outs.append(s.decode(errors="replace")))
    LIB.emu64_on_output(e, out_fn, None)
    hook_state = None
    hook_fn = None
    if hook_triggers:
        hook_fn, hook_state = make_hook(hook_triggers)
        LIB.emu64_set_step_hook(e, hook_fn, ctypes.cast(e, ctypes.c_void_p))
    pc = 0x1000
    snaps = []
    executed = 0
    t0 = time.monotonic()
    while executed < max_insns:
        rc = LIB.emu64_run(e, pc, min(chunk, max_insns - executed))
        executed_before = executed
        executed += chunk if rc == 1 else 0
        snaps.append((rc, snap(e), tuple(outs)))
        pc = LIB.emu64_pc(e)
        if rc != 1:
            break
        if executed <= executed_before:
            break
    wall = time.monotonic() - t0
    lk = ctypes.c_uint64(); hit = ctypes.c_uint64(); tr = ctypes.c_uint64()
    LIB.armemu_jit_stats(e, ctypes.byref(lk), ctypes.byref(hit),
                         ctypes.byref(tr))
    final = snap(e)
    res = {
        "rc": snaps[-1][0], "pc": final["pc"], "cycles": final["cycles"],
        "wall_s": wall, "insns_per_s": final["cycles"] / wall if wall else 0,
        "snaps": snaps, "final": final, "out": "".join(outs),
        "lookups": lk.value, "hits": hit.value, "translations": tr.value,
        "hook_counts": list(hook_state["counts"]) if hook_state else [],
    }
    LIB.emu64_free(e)
    return res


def compare_chunked(name, ra, rb):
    bad = []
    n = min(len(ra["snaps"]), len(rb["snaps"]))
    for idx in range(n):
        rca, sa, oa = ra["snaps"][idx]
        rcb, sb, ob = rb["snaps"][idx]
        if rca != rcb or oa != ob:
            bad.append(f"chunk{idx}: rc/out interp={rca},{oa} jit={rcb},{ob}")
            break
        d = diff_snap(sa, sb)
        if d:
            bad.append(f"chunk{idx} (pc={sa['pc']:#x} cyc={sa['cycles']}): "
                       + "; ".join(d[:6]))
            break
    if not bad and len(ra["snaps"]) != len(rb["snaps"]):
        bad.append(f"snap count interp={len(ra['snaps'])} jit={len(rb['snaps'])}")
    if not bad:
        d = diff_snap(ra["final"], rb["final"])
        if d:
            bad.append("final: " + "; ".join(d[:6]))
    if not bad and ra["out"] != rb["out"]:
        bad.append(f"output: interp={ra['out']!r} jit={rb['out']!r}")
    return bad


def run_suite(files, chunk, do_long_rounds=None, verbose=True):
    results = {}
    for f in files:
        path = os.path.join(HERE, "stress", f)
        text = open(path).read()
        labels = {}
        blob, _ = asm.assemble(text, base=0x1000, labels_out=labels)
        hook = None
        if f == "exc_async.asm":
            # 在循环块首（main）注入 8 次 IRQ。JIT 的 step_hook 按块返回批量
            # 回调，块内可能多圈不经过 main，故不追求逐拍同点投递；用例断言
            # 8 次全部处理且最终架构状态收敛一致（见 exc_async.asm 头注释）。
            hook = [(labels["main"], "irq", 8)]
        ra = run_mode(blob, False, 2_000_000, chunk, hook_triggers=hook)
        rb = run_mode(blob, True, 2_000_000, chunk, hook_triggers=hook)
        bad = compare_chunked(f, ra, rb)
        exp = EXPECT.get(f, {})
        markers = {f"0x{0x7FF0 + 8*i:x}": ra["final"]["markers"][i]
                   for i in range(3)}
        for k, v in exp.items():
            if not k.startswith("0x"):
                continue
            if markers.get(k) != v:
                bad.append(f"selfcheck {k}={markers.get(k)} != {v}")
        # 程序自报输出必须为 OK（防「marker 过、报告字符串却走错分支」的假 PASS）
        exp_out = exp.get("out")
        if exp_out is not None and ra["out"].strip() != exp_out:
            bad.append(f"selfcheck out={ra['out'].strip()!r} != {exp_out!r}")
        results[f] = {"ok": not bad, "detail": bad,
                      "interp": {k: ra[k] for k in
                                 ("rc", "pc", "cycles", "wall_s", "out")},
                      "jit": {k: rb[k] for k in
                              ("rc", "pc", "cycles", "wall_s", "out",
                               "lookups", "hits", "translations")},
                      "jit_speedup": (rb["insns_per_s"] / ra["insns_per_s"]
                                      if ra["insns_per_s"] else 0),
                      "markers": markers}
        if verbose:
            tag = "PASS" if not bad else "FAIL"
            print(f"[{tag}] {f}  rc={ra['rc']}/{rb['rc']} "
                  f"cyc={ra['cycles']}/{rb['cycles']} "
                  f"wall={ra['wall_s']:.3f}s/{rb['wall_s']:.3f}s "
                  f"insn/s={ra['insns_per_s']/1e6:.2f}M/{rb['insns_per_s']/1e6:.2f}M "
                  f"jit_hits={rb['hits']} trans={rb['translations']}")
            if bad:
                for line in bad:
                    print("       " + line)
    return results


def run_long(rounds, chunk=1 << 16):
    path = os.path.join(HERE, "stress", "long_mix.asm")
    blob, _ = asm.assemble(open(path).read(), base=0x1000)
    rows = []
    for r in range(rounds):
        for jit in (0, 1):
            st0 = dict(rss_kb())
            rss0 = st0.get("VmRSS:", 0)
            hwm0 = st0.get("VmHWM:", 0)
            res = run_mode(blob, bool(jit), 2_000_000_000, chunk)
            st1 = dict(rss_kb())
            rss1 = st1.get("VmRSS:", 0)
            hwm1 = st1.get("VmHWM:", 0)
            rows.append({"round": r + 1, "jit": jit, **{
                "rc": res["rc"], "cycles": res["cycles"],
                "wall_s": round(res["wall_s"], 3),
                "mips": round(res["insns_per_s"] / 1e6, 2),
                "rss_before_kb": rss0, "rss_after_kb": rss1,
                "hwm_before_kb": hwm0, "hwm_after_kb": hwm1,
                "mem_sha": res["final"]["mem_sha"],
                "out": res["out"].strip()}})
            print(f"long r{r+1} jit={jit}: rc={res['rc']} "
                  f"cyc={res['cycles']} wall={res['wall_s']:.2f}s "
                  f"insn/s={res['insns_per_s']/1e6:.2f}M "
                  f"rss {rss0}->{rss1}KB hwm {hwm0}->{hwm1}KB "
                  f"out={res['out'].strip()!r}")
    # 一致性：所有轮的 cycles/mem/out/rc 必须一致；两模式 mem/out 必须一致
    ok = True
    for jit in (0, 1):
        sub = [r for r in rows if r["jit"] == jit]
        if len({r["cycles"] for r in sub}) != 1 or \
           len({r["mem_sha"] for r in sub}) != 1 or \
           len({r["rc"] for r in sub}) != 1 or \
           len({r["out"] for r in sub}) != 1:
            ok = False
    a = [r for r in rows if r["jit"] == 0][0]
    b = [r for r in rows if r["jit"] == 1][0]
    if a["mem_sha"] != b["mem_sha"] or a["out"] != b["out"]:
        ok = False
    print(f"[LONG] {'PASS' if ok else 'FAIL'} "
          f"jit_off median={statistics.median([r['mips'] for r in rows if not r['jit']])}M "
          f"jit_on median={statistics.median([r['mips'] for r in rows if r['jit']])}M")
    return {"ok": ok, "rows": rows}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--chunk", type=int, default=1 << 16)
    ap.add_argument("--json")
    ap.add_argument("--long", action="store_true")
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--files", nargs="*")
    a = ap.parse_args()
    load_lib()
    summary = {}
    if a.long:
        summary["long"] = run_long(a.rounds, a.chunk)
    files = a.files or ["smc_selfmod.asm", "smc_cache_storm.asm",
                        "exc_undef_el0.asm", "exc_async.asm"]
    if files:
        summary["suite"] = run_suite(files, a.chunk)
    if a.json:
        with open(os.path.join(ROOT, a.json), "w") as f:
            json.dump(summary, f, indent=1)
        print(f"json: {a.json}")
    bad = []
    if "suite" in summary:
        bad = [f for f, r in summary["suite"].items() if not r["ok"]]
    if "long" in summary and not summary["long"]["ok"]:
        bad.append("long")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
