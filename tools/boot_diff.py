#!/usr/bin/env python3
"""boot_diff.py — 波7c：真实 boot 串口一致性对照

boot_run.py 的日志 = 首行 JSON 摘要 + 其后全文串口。两条路径（JIT 关/开）的
内核打印时间戳来自 machine timer 的宿主墙钟，跨运行必然不同；PC/周期数也会
因异步 IRQ 在指令边界的采样点不同而微差。故比较时把 `[ <秒>` 时间戳归一化为
`[TS]`，其余文本逐行 diff，并单独列出摘要字段的差异。

用法：
  python3 tools/boot_diff.py build/wave7c-boot-off.log build/wave7c-boot-jit.log \
      --norm-off build/wave7c-boot-off.norm --norm-jit build/wave7c-boot-jit.norm \
      --diff-out build/wave7c-boot-diff.txt
退出码 0 = 归一化串口逐字节一致；1 = 有差异（diff 全文见 --diff-out）。
"""
import argparse
import difflib
import json
import re
import sys

TS = re.compile(r"\[\s*\d+\.\d+\]")


def load(path):
    with open(path, "r", errors="replace") as f:
        data = f.read()
    nl = data.find("\n")
    head = data[:nl] if nl >= 0 else data
    serial = data[nl + 1:] if nl >= 0 else ""
    try:
        summ = json.loads(head)
    except json.JSONDecodeError:
        summ = None
    return summ, serial


def norm(serial):
    return TS.sub("[TS]", serial)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("a")
    ap.add_argument("b")
    ap.add_argument("--norm-off")
    ap.add_argument("--norm-jit")
    ap.add_argument("--diff-out")
    a = ap.parse_args()

    sa, ba = load(a.a)
    sb, bb = load(a.b)
    na, nb = norm(ba), norm(bb)

    if a.norm_off:
        open(a.norm_off, "w").write(na)
    if a.norm_jit:
        open(a.norm_jit, "w").write(nb)

    la, lb = na.splitlines(), nb.splitlines()
    diff = list(difflib.unified_diff(la, lb, fromfile=a.a, tofile=a.b,
                                     lineterm=""))
    same = sum(1 for x in diff if not x.startswith(("+", "-", "@")))
    changed = len(diff) - same
    # unified_diff 的上下文行也算 "same" 统计意义不大，改为直接比行集合
    import hashlib
    ha = hashlib.sha256(na.encode()).hexdigest()
    hb = hashlib.sha256(nb.encode()).hexdigest()
    print(f"A={a.a}")
    print(f"B={a.b}")
    if sa and sb:
        keys = ("jit", "rc", "cycles", "wall_s", "insn_per_s", "pc", "err",
                "serial_bytes", "serial_sha256")
        for k in keys:
            va, vb = sa.get(k), sb.get(k)
            mark = "=" if va == vb else "!"
            print(f"  [{mark}] {k}: A={va} B={vb}")
    print(f"  serial lines: A={len(la)} B={len(lb)}")
    print(f"  normalized sha256: A={ha}")
    print(f"  normalized sha256: B={hb}")
    print(f"  normalized identical: {na == nb}")
    if diff:
        print(f"  diff hunks lines: {len(diff)}")
        for line in diff[:40]:
            print("    " + line)
    if a.diff_out:
        with open(a.diff_out, "w") as f:
            f.write("\n".join(diff) + ("\n" if diff else ""))
        print(f"  diff written: {a.diff_out}")
    return 0 if na == nb else 1


if __name__ == "__main__":
    sys.exit(main())
