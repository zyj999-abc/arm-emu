#!/usr/bin/env python3
"""asm.py — arm-emu 迷你汇编器（v0.1 子集）

独立于 C 内核的编码器实现，用于：
  1) 生成差分测试程序；
  2) 与 clang(--target=aarch64-linux-gnu) 编码基准做一致性对拍
     （tools/enc_conformance.py）。

支持：movz/movk、add/sub(imm/reg)、adds/subs、cmp(伪)、mul、udiv/sdiv、
      and_/orr/eor(reg)、b/bl/br/ret/b.cond/cbz/cbnz、ldr/str/ldrb/strb、
      mrs/msr(系统寄存器表)、svc/nop、标签、.org/.word/.byte/.ascii/.asciz。

用法：python3 tools/asm.py prog.asm -o prog.bin [--map out.map] [--base 0x1000]
"""
import argparse
import re

REGS = {f"x{i}": i for i in range(31)}
REGS.update({f"w{i}": i for i in range(31)})
REGS["xzr"] = REGS["wzr"] = 31
REGS["sp"] = 31  # 基址/目标为 31 时按当前 EL 的 SP（base_w/SP 写语义）

COND = {"eq": 0, "ne": 1, "cs": 2, "hs": 2, "cc": 3, "lo": 3, "mi": 4, "pl": 5,
        "vs": 6, "vc": 7, "hi": 8, "ls": 9, "ge": 10, "lt": 11, "gt": 12,
        "le": 13, "al": 14}

SHIFTS = {"lsl": 0, "lsr": 1, "asr": 2, "ror": 3}

SYSREGS = {
    # name: (mrs_pat, msr_pat)；None 表示不支持该方向（实测编码见 core/arm64.c）
    "sctlr_el1": (0xD5381000, 0xD5181000), "tcr_el1": (0xD5382040, 0xD5182040),
    "ttbr0_el1": (0xD5382000, 0xD5182000), "ttbr1_el1": (0xD5382020, 0xD5182020),
    "mair_el1": (0xD538A200, 0xD518A200), "vbar_el1": (0xD538C000, 0xD518C000),
    "cntfrq_el0": (0xD53BE000, 0xD51BE000), "cntpct_el0": (0xD53BE020, None),
    "cntvct_el0": (0xD53BE040, None), "sp_el0": (0xD5384100, 0xD5184100),
    "elr_el1": (0xD5384020, 0xD5184020), "spsr_el1": (0xD5384000, 0xD5184000),
    "esr_el1": (0xD5385200, 0xD5185200), "far_el1": (0xD5386000, 0xD5186000),
    "currentel": (0xD5384240, None), "hcr_el2": (0xD53C1100, 0xD51C1100),
    "sctlr_el2": (0xD53C1000, 0xD51C1000), "vbar_el2": (0xD53CC000, 0xD51CC000),
    "vttbr_el2": (0xD53C2100, 0xD51C2100), "cnthctl_el2": (0xD53CE100, 0xD51CE100),
    "daif": (0xD53B4220, 0xD51B4220),
    "midr_el1": (0xD5380000, None), "mpidr_el1": (0xD53800A0, None),
    "id_aa64pfr0_el1": (0xD5380400, None), "id_aa64isar0_el1": (0xD5380600, None),
    "id_aa64mmfr0_el1": (0xD5380700, None), "ctr_el0": (0xD53B0020, None),
    "elr_el2": (0xD53C4020, 0xD51C4020), "spsr_el2": (0xD53C4000, 0xD51C4000),
}


class AsmError(Exception):
    pass


def _reg(tok):
    tok = tok.strip().lower()
    if tok not in REGS:
        raise AsmError(f"bad register: {tok}")
    return REGS[tok]


def encode(line):
    """返回 int（已解析）或元组待标签解析：
    ('rel26', base, label) | ('rel19', base, label)   （base 已含 cond/op 位）
    """
    line = re.sub(r"//.*$", "", line).strip()
    if not line:
        return None
    m = re.match(r"^([a-z0-9_.]+)\s*(.*)$", line)
    if not m:
        raise AsmError(f"无法解析: {line}")
    op, rest = m.group(1), m.group(2)
    toks = [t for t in re.split(r"[,\s]+", rest.strip()) if t]

    def num(i):
        return int(toks[i].lstrip("#"), 0)

    def imm12(i):
        # ADD/SUB 立即数形式的 imm12 仅 12 位（0..4095），超范围必须报错，
        # 否则会被静默截断成错误语义（波7c 曾在 cmp x20,#4096 上踩坑）。
        v = num(i)
        if not 0 <= v <= 0xFFF:
            raise AsmError(f"imm12 超范围: {v}")
        return v

    if op in ("movz", "movk"):
        rd = _reg(toks[0])
        hw = 0
        if len(toks) >= 4 and toks[2].lower() == "lsl":
            hw = num(3) // 16
        base = 0xD2800000 if op == "movz" else 0xF2800000
        return base | (hw << 21) | (num(1) << 5) | rd
    if op in ("add", "sub", "adds", "subs"):
        if len(toks) == 3 and toks[2].startswith("#"):
            base = {"add": 0x91000000, "sub": 0xD1000000,
                    "adds": 0xB1000000, "subs": 0xF1000000}[op]
            return base | (imm12(2) << 10) | (_reg(toks[1]) << 5) | _reg(toks[0])
        base = {"add": 0x8B000000, "sub": 0xCB000000,
                "adds": 0xAB000000, "subs": 0xEB000000}[op]
        st, amt = 0, 0
        if len(toks) >= 5:
            st, amt = SHIFTS[toks[3].lower()], num(4)
        return base | (st << 22) | (_reg(toks[2]) << 16) | (amt << 10) | (_reg(toks[1]) << 5) | _reg(toks[0])
    if op == "cmp":
        if len(toks) == 2 and toks[1].startswith("#"):
            return 0xF1000000 | (imm12(1) << 10) | (_reg(toks[0]) << 5) | 31
        return 0xEB000000 | (_reg(toks[1]) << 16) | (_reg(toks[0]) << 5) | 31
    if op == "mul":
        return 0x9B007C00 | (_reg(toks[2]) << 16) | (_reg(toks[1]) << 5) | _reg(toks[0])
    if op in ("udiv", "sdiv"):
        return 0x9AC00800 | ((0 if op == "udiv" else 1) << 10) | (_reg(toks[2]) << 16) | (_reg(toks[1]) << 5) | _reg(toks[0])
    if op in ("and_", "orr", "eor"):
        real = "and" if op == "and_" else op
        base = {"and": 0x8A000000, "orr": 0xAA000000, "eor": 0xCA000000}[real]
        st, amt = 0, 0
        if len(toks) >= 5:
            st, amt = SHIFTS[toks[3].lower()], num(4)
        return base | (st << 22) | (_reg(toks[2]) << 16) | (amt << 10) | (_reg(toks[1]) << 5) | _reg(toks[0])
    if op in ("b", "bl"):
        return ("rel26", 0x14000000 if op == "b" else 0x94000000, toks[0])
    if op.startswith("b.") and op[2:] in COND:
        return ("rel19", 0x54000000 | COND[op[2:]], toks[0])
    if op in ("cbz", "cbnz"):
        return ("rel19", 0xB4000000 if op == "cbz" else 0xB5000000, toks[1], _reg(toks[0]))
    if op == "br":
        return 0xD61F0000 | (_reg(toks[0]) << 5)
    if op == "ret":
        return 0xD65F0000 | ((_reg(toks[0]) if toks else 30) << 5)
    if op in ("ldr", "str"):
        rt = _reg(toks[0]); w = toks[0].lower().startswith("w")
        m = re.search(r"\[\s*(x\d+|xzr)\s*(?:,\s*#(-?[0-9a-fA-FxX]+))?\s*\]", rest)
        if not m:
            raise AsmError(f"访存语法: {rest}")
        rn = _reg(m.group(1))
        off = int(m.group(2), 0) if m.group(2) else 0
        if op == "ldr":
            return (0xB9400000 if w else 0xF9400000) | (((off >> 2) if w else (off >> 3)) << 10) | (rn << 5) | rt
        return (0xB9000000 if w else 0xF9000000) | (((off >> 2) if w else (off >> 3)) << 10) | (rn << 5) | rt
    if op in ("ldrb", "strb"):
        rt = _reg(toks[0])
        m = re.search(r"\[\s*(x\d+|xzr)\s*(?:,\s*#(-?[0-9a-fA-FxX]+))?\s*\]", rest)
        rn = _reg(m.group(1)); off = int(m.group(2), 0) if m.group(2) else 0
        base = 0x39400000 if op == "ldrb" else 0x39000000
        return base | (off << 10) | (rn << 5) | rt
    if op in ("ldp", "stp"):
        rt = _reg(toks[0])
        rt2 = _reg(toks[1])
        sf = 0 if toks[0].lower().startswith("w") else 1
        m = re.search(r"\[\s*(x\d+|xzr)\s*(?:,\s*#(-?[0-9a-fA-FxX]+))?\s*\](?:\s*,\s*#(-?[0-9a-fA-FxX]+))?", rest)
        if not m:
            raise AsmError(f"访存语法: {rest}")
        rn = _reg(m.group(1))
        off = int(m.group(2), 0) if m.group(2) else 0
        post = int(m.group(3), 0) if m.group(3) else None
        imm7 = (post if post is not None else off) // (8 if sf else 4)
        if op == "ldp":
            word = ((0xA8 if (post is not None) else 0xA9) << 24) | (1 << 22)
        else:
            word = (0xA8 if (post is not None) else 0xA9) << 24
        if sf:
            word |= 1 << 31
        else:
            word &= ~(1 << 31)
        if post is not None:
            word |= 1 << 23  # post-index: mode=01
        return word | ((imm7 & 0x7F) << 15) | (rt2 << 10) | (rn << 5) | rt
    if op in ("adr", "adrp"):
        rd = _reg(toks[0])
        return (op, rd, toks[1])
    if op == "svc":
        return 0xD4000001
    if op == "eret":
        return 0xD69F03E0
    if op == "nop":
        return 0xD503201F
    if op in ("mrs", "msr"):
        if op == "msr" and toks[0].lower() in ("daifset", "daifclr"):
            # 实测编码：D503_4000 | imm<<8 | op2<<5（op2: 6=Set, 7=Clr）
            op2 = 6 if toks[0].lower() == "daifset" else 7
            return 0xD5034000 | (num(1) << 8) | (op2 << 5) | 0x1F
        if op == "mrs":
            reg_tok, name = toks[0], toks[1].lower()
        else:
            reg_tok, name = toks[1], toks[0].lower()
        if name not in SYSREGS:
            raise AsmError(f"未知系统寄存器: {name}")
        pat = SYSREGS[name][0 if op == "mrs" else 1]
        if pat is None:
            raise AsmError(f"{name} 不支持 {'读' if op == 'mrs' else '写'}")
        return pat | _reg(reg_tok)
    raise AsmError(f"未支持的助记符: {op}")


def assemble(text, base=0x1000, labels_out=None):
    """两趟汇编。返回 (bytes, [(addr, kind, payload, line_no)])；
    labels_out 传入 dict 时附带 {label: addr}（供宿主注入定位代码块首）。"""
    labels = {}
    items = []
    addr = base
    for ln, raw in enumerate(text.splitlines(), 1):
        s = raw.split("//")[0].strip()
        if not s:
            continue
        if s.endswith(":") and " " not in s:
            labels[s[:-1]] = addr
            continue
        if s.startswith("."):
            m = re.match(r"\.(\w+)\s*(.*)", s)
            d, arg = m.group(1), m.group(2).strip()
            if d == "org":
                addr = int(arg, 0)
            elif d in ("word", "byte", "ascii", "asciz"):
                if d in ("word", "byte"):
                    for t in arg.split(","):
                        items.append((addr, d, int(t, 0), ln))
                        addr += 4 if d == "word" else 1
                else:
                    arg = arg.strip('"').strip("'")
                    b = arg.encode("utf-8")
                    for i, c in enumerate(b):
                        items.append((addr + i, "byte", c, ln))
                    addr += len(b) + (1 if d == "asciz" else 0)
                    if d == "asciz":
                        items.append((addr - 1, "byte", 0, ln))
            else:
                raise AsmError(f"line {ln}: 未知 directive .{d}")
            continue
        enc = encode(s)
        if enc is not None:
            items.append((addr, "insn", (enc, s), ln))
            addr += 4

    out = bytearray()
    mapping = []
    cur = base
    for a, kind, payload, ln in sorted(items, key=lambda x: (x[0], x[1] != "insn")):
        if a < cur:
            raise AsmError(f"line {ln}: 地址重叠 @0x{a:x}")
        out += b"\x00" * (a - cur)
        cur = a
        if kind in ("word", "byte"):
            v = payload & (0xFF if kind == "byte" else 0xFFFFFFFF)
            out += bytes([v]) if kind == "byte" else v.to_bytes(4, "little")
            cur += 1 if kind == "byte" else 4
            mapping.append((a, kind, hex(v), ln))
            continue
        enc, src = payload
        if isinstance(enc, tuple):
            tag = enc[0]
            if tag == "rel26":
                _, bits, lab = enc
                if lab not in labels:
                    raise AsmError(f"line {ln}: 未定义标签 {lab}")
                word = bits | (((labels[lab] - a) // 4) & 0x3FFFFFF)
            elif tag in ("adr", "adrp"):
                _, rd, lab = enc
                if lab not in labels:
                    raise AsmError(f"line {ln}: 未定义标签 {lab}")
                if tag == "adr":
                    delta = labels[lab] - a
                    if not -(1 << 20) <= delta < (1 << 20):
                        raise AsmError(f"line {ln}: adr 距离超界")
                    imm = delta & 0x1FFFFF
                    word = 0x10000000 | ((imm & 3) << 29) | ((imm >> 2) << 5) | rd
                else:
                    page = (labels[lab] >> 12) - (a >> 12)
                    if not -(1 << 20) <= page < (1 << 20):
                        raise AsmError(f"line {ln}: adrp 距离超界")
                    imm = page & 0x1FFFFF
                    word = 0x90000000 | ((imm & 3) << 29) | ((imm >> 2) << 5) | rd
            else:  # rel19：('rel19', bits, label) 或 ('rel19', bits, label, rt)
                _, bits, lab = enc[0], enc[1], enc[2]
                rt = enc[3] if len(enc) > 3 else 0
                if lab not in labels:
                    raise AsmError(f"line {ln}: 未定义标签 {lab}")
                word = bits | (((labels[lab] - a) // 4) & 0x7FFFF) << 5 | rt
            enc = word
        out += enc.to_bytes(4, "little")
        cur += 4
        mapping.append((a, "insn", src, ln))
    if labels_out is not None:
        labels_out.update(labels)
    return bytes(out), mapping


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("-o", "--out", required=True)
    ap.add_argument("--map")
    ap.add_argument("--base", type=lambda x: int(x, 0), default=0x1000)
    args = ap.parse_args()
    blob, mapping = assemble(open(args.src).read(), args.base)
    open(args.out, "wb").write(blob)
    print(f"asm: {len(blob)} bytes -> {args.out}")
    if args.map:
        with open(args.map, "w") as f:
            for a, kind, payload, ln in mapping:
                f.write(f"0x{a:08x} {kind:4s} {payload}\n")


if __name__ == "__main__":
    main()
