#!/usr/bin/env python3
"""simd_gap_probe.py — TD-03：已知内核缺陷探针（不改 core，只取证）

运行 tools/programs/gap/*.asm，比较内核与参考模型，输出差异定位到
寄存器/内存/合法性。用于固化 docs/research/simd-diff.md 的缺陷清单。
退出码：0 = 全部如预期分叉；1 = 出现未预期的「参考模型非法/内核合法」。
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import asm
import difftest

GAP = os.path.join(HERE, "programs", "gap")


def main():
    files = sorted(f for f in os.listdir(GAP) if f.endswith(".asm"))
    log = []
    unexpected = 0
    for f in files:
        blob, _ = asm.assemble(open(os.path.join(GAP, f)).read(), base=0x1000)
        a = difftest.run_c(blob)
        b = difftest.run_py(blob)
        ca_ill = bool(a["rc"] == -1 or a.get("illegal"))
        py_ill = bool(b["rc"] == -1 or b.get("illegal"))
        if ca_ill and not py_ill:
            tag = "CORE-REJECT"
            detail = f"core rc={a['rc']} err={a['err']} pc={a['pc']:#x}；refmodel 正常执行 marker={b['marker']}"
        elif ca_ill and py_ill:
            tag = "BOTH-REJECT"
            detail = "两侧同判非法（一致）"
        elif (not ca_ill) and py_ill:
            tag = "REF-REJECT(未预期)"
            unexpected += 1
            detail = "参考模型拒绝而内核执行——需修正参考模型或核对编码"
        else:
            diffs = []
            for i, (x, y) in enumerate(zip(a["fregs"], b["fregs"])):
                if x != y:
                    diffs.append(f"v{i}: core={x.hex()} ref={y.hex()}")
            for i, (x, y) in enumerate(zip(a["regs"], b["regs"])):
                if x != y:
                    diffs.append(f"x{i}: core={x:#x} ref={y:#x}")
            tag = "SEMANTIC-DIFF"
            detail = "; ".join(diffs[:6]) + ("..." if len(diffs) > 6 else "")
        line = f"[{tag}] {f}  {detail}"
        print(line)
        log.append(line)
    out = os.path.join(HERE, "..", "build", "simd_gap.log")
    with open(out, "w") as fh:
        fh.write("\n".join(log) + "\n")
    print(f"---- {len(files)} 条探针，日志 build/simd_gap.log")
    return 1 if unexpected else 0


if __name__ == "__main__":
    sys.exit(main())
