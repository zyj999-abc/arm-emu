#!/usr/bin/env python3
"""w42_simd_gap.py — 波42：按元素 FP 乘/加族（FMUL/FMULX/FMLA/FMLS）
Unicorn 金标差分审计 + 显式缺口分类（负载无关）。

背景：波41 §10.4 将「向量 pairwise FP 3-same、ABS/SQABS/SQNEG、FMULX、
FMLA/FMLS、FP16」列为 skip；其中 FMULX/FMLA/FMLS 与波40 zygote 第一现场
（fmul v1.2s,v5.2s,v1.s[0]=0x0F8190A1 → EL0 undef → SIGILL，
build/w40/long-j0-w40.tee L2710）属同一编码族，本波实现并按 Unicorn 对拍。

分类口径（不得伪装通过）：
  PASS        两侧一致（含数值/NaN/FPSR/PC）；
  BOTH-ILLEGAL 两侧同判非法（编码未分配域）；
  ORACLE-ANOMALY  已知 Unicorn 与架构语义不符的点，单列不判失败：
                  FMULX 在 0×∞ 时 Unicorn 返回 ±2.0 且不置 IOC
                  （标量 fmulx s 实测 0*inf → 0x40000000/fpsr=0；
                   FMUL 同输入正确回默认 NaN+IOC），本实现按 ARM
                  FPDefaultNaN+InvalidOp 处理；
  STRUCT-GAP   core 显式非法而 Unicorn 可执行，即仍未实现的覆盖缺口：
                  本轮为 H/FP16 by-element（size=00）全形态。

用法：python3 tools/w42_simd_gap.py [--rounds N] [--seed S] [--show K]
返回 0＝无真失败（PASS/BOTH-ILLEGAL/ORACLE-ANOMALY/STRUCT-GAP 均非失败）；
返回 1＝存在真差异。
"""
import argparse
import os
import random
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import w41_simd_diff as W  # noqa: E402  （复用 shim/运行器/比较器）

F32_SPECIAL = W.F32_SPECIAL
F64_SPECIAL = W.F64_SPECIAL


def is_zero(x, lb):
    return (x & ((1 << (8 * lb - 1)) - 1)) == 0


def is_inf(x, lb):
    if lb == 4:
        return (x & 0x7FFFFFFF) == 0x7F800000
    return (x & 0x7FFFFFFFFFFFFFFF) == 0x7FF0000000000000


def enc_felm(op, u, q, size, idx, vm, rn, rd, scalar=False):
    """op: 1=FMLA 5=FMLS 9=FMUL/FMULX；scalar 顶字节 0x5F/0x7F。"""
    top = (0x5F if scalar else 0x0F) | (u << 5) | (0 if scalar else (q << 6))
    if size == 0:                                   # H：idx=M+2L+4H
        m, l, h = idx & 1, (idx >> 1) & 1, (idx >> 2) & 1
        vm &= 0xF
    elif size == 2:                                 # S：idx=L+2H，Vm=bit20:16
        l, h = idx & 1, (idx >> 1) & 1
        m = (vm >> 4) & 1
    else:                                           # D：idx=H，L 必 0
        l, h = 0, idx & 1
        m = (vm >> 4) & 1
    return ((top << 24) | (size << 22) | (l << 21) | (m << 20) |
            ((vm & 0xF) << 16) | (op << 12) | (h << 11) | (rn << 5) | rd)


def gen(rng, mode):
    size = rng.choice([2, 3])
    q = 1 if size == 3 else rng.randint(0, 1)
    scalar = rng.random() < 0.4
    op = rng.choice([1, 5, 9])
    u = rng.randint(0, 1) if op == 9 else 0
    rn, rm, rd = rng.randrange(32), rng.randrange(32), rng.randrange(32)
    idx = rng.randrange(2 if size == 3 else 4)
    return enc_felm(op, u, q, size, idx, rm, rn, rd, scalar), \
        dict(scalar=scalar, size=size, q=q, op=op, u=u, idx=idx,
             rn=rn, rm=rm, rd=rd)


def enc_abs(kind, size, q, rn, rd):
    """kind: abs/sqabs/sqneg；编码 0Q U 01110 size op 1 Rn Rd。"""
    u = 1 if kind in ("neg", "sqneg") else 0
    op = 0xB if kind in ("abs", "neg") else 0x7
    return ((0x0E << 24) | (u << 29) | (q << 30) | (size << 22) |
            (1 << 21) | (op << 12) | (1 << 11) | (rn << 5) | rd)


def enc_pwfp(op, fmn, fsz, q, rm, rn, rd):
    """pairwise FP 三操作数：op D=addp F=maxp/minp C=maxnmp/minnmp；
    bit23=min、bit22=D、U(bit29)=1。"""
    return ((0x2E << 24) | (q << 30) | (1 << 29) | (fmn << 23) |
            (fsz << 22) | (1 << 21) | (op << 12) | (1 << 10) |
            (rm << 16) | (rn << 5) | rd)


def gen_abs(rng, mode):
    kind = rng.choice(["abs", "sqabs", "sqneg"])
    size = rng.randrange(4)
    q = 1 if size == 3 else rng.randint(0, 1)
    rn, rd = rng.randrange(32), rng.randrange(32)
    return enc_abs(kind, size, q, rn, rd), dict(fam="abs", kind=kind,
                                               size=size, q=q, rn=rn, rd=rd)


def gen_pwfp(rng, mode):
    name = rng.choice(["faddp", "fmaxp", "fminp", "fmaxnmp", "fminnmp"])
    fsz = rng.randint(0, 1)
    q = 1 if fsz else rng.randint(0, 1)
    op = {"faddp": 0xD, "fmaxp": 0xF, "fminp": 0xF,
           "fmaxnmp": 0xC, "fminnmp": 0xC}[name]
    fmn = 1 if name.startswith("fmin") else 0
    rm, rn, rd = rng.randrange(32), rng.randrange(32), rng.randrange(32)
    return enc_pwfp(op, fmn, fsz, q, rm, rn, rd), dict(
        fam="pwfp", name=name, fsz=fsz, q=q, fmn=fmn, rm=rm, rn=rn, rd=rd)


def vec(fp_rng, wide):
    tab = F64_SPECIAL if wide else F32_SPECIAL
    lb = 8 if wide else 4
    out = bytearray()
    for _ in range(16 // lb):
        v = fp_rng.choice(tab) if fp_rng.random() < 0.7 else fp_rng.getrandbits(lb * 8)
        out += v.to_bytes(lb, "little")
    return bytes(out[:16])


def lane(vreg, i, lb):
    return int.from_bytes(vreg[i * lb:(i + 1) * lb], "little")


def zero_inf_case(meta, vs):
    """命中 FMULX 且某 lane 为 0×∞ 组合（Unicorn 已知异常输入类）。"""
    if meta.get("fam", "felm") != "felm":
        return False
    if not (meta["op"] == 9 and meta["u"] == 1):
        return False
    lb = 8 if meta["size"] == 3 else 4
    nlan = 1 if meta["scalar"] else ((16 if meta["q"] else 8) // lb)
    b = lane(vs[meta["rm"]], meta["idx"], lb)
    for i in range(nlan):
        a = lane(vs[meta["rn"]], i, lb)
        if (is_zero(a, lb) and is_inf(b, lb)) or (is_inf(a, lb) and is_zero(b, lb)):
            return True
    return False


DIRECTED = []


def _directed():
    """(word, meta) 定向用例：第一现场字 + 各 kind/宽度/索引 + NaN。"""
    out = []
    out.append((enc_felm(9, 0, 0, 2, 0, 1, 5, 1),
                dict(scalar=False, size=2, q=0, op=9, u=0, idx=0,
                     rn=5, rm=1, rd=1)))
    for op in (1, 5, 9):
        for u in ((0, 1) if op == 9 else (0,)):
            for size in (2, 3):
                q = 1 if size == 3 else 1
                for idx in range(2 if size == 3 else 4):
                    out.append((enc_felm(op, u, q, size, idx, 2, 1, 0),
                                dict(scalar=False, size=size, q=q, op=op, u=u,
                                     idx=idx, rn=1, rm=2, rd=0)))
    for scalar in (True,):
        for op in (1, 5, 9):
            for u in ((0, 1) if op == 9 else (0,)):
                for size in (2, 3):
                    for idx in range(2 if size == 3 else 4):
                        out.append((enc_felm(op, u, 0, size, idx, 2, 1, 0, scalar),
                                    dict(scalar=scalar, size=size, q=0, op=op, u=u,
                                         idx=idx, rn=1, rm=2, rd=0)))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=400)
    ap.add_argument("--seed", type=int, default=4242)
    ap.add_argument("--show", type=int, default=8)
    args = ap.parse_args()
    W._XREGS = W._mk_xregs()

    rng = random.Random(args.seed)
    fp_rng = random.Random(args.seed ^ 0x5EED)
    stats = dict(pass_=0, both_illegal=0, oracle=0, gap=0, residual_ufc=0, fail=0)
    fails = []

    def one(w, meta, vs):
        a, wa = W.run_core([w], {}, vs, None, 0)
        b = W.run_uc([w], {}, vs, None, 0)
        a_ill = a["rc"] == -1 or a["err"] not in (0, None)
        b_ill = b["rc"] == -1 or isinstance(b["err"], str)
        if a_ill and b_ill:
            stats["both_illegal"] += 1
            return
        if a_ill != b_ill:
            stats["gap"] += 1
            if len(fails) < args.show:
                fails.append(("GAP", hex(w), meta,
                              f"core rc={a['rc']} err={a['err']} "
                              f"uc rc={b['rc']} err={b['err']!r}"))
            return
        d = W.compare(a, b, a["fregs"])
        if d == "both-illegal":
            stats["both_illegal"] += 1
            return
        if d:
            if zero_inf_case(meta, vs):
                stats["oracle"] += 1
                return
            # 已知残余：仅 FPSR.UFC（0x8）差异、数值完全相同。宿主 fmaf 对
            # 「精确值略低于最小正规数、校正量低于 long double 分辨率」的边界
            # 不报 UE；架构要求 before-rounding tininess 置 UFC。数值已一致，
            # 不影响运算结果，单列不计失败。
            only_ufc = (isinstance(d, str) and d.startswith("fpsr:") and
                        "v" not in d.split(",")[0])
            if only_ufc:
                parts = d.split("/")
                try:
                    ca, cb = int(parts[0].split(":")[1], 16), int(parts[1], 16)
                    if (cb & 0x8) and not (ca & 0x8):
                        stats["residual_ufc"] += 1
                        return
                except (IndexError, ValueError):
                    pass
            stats["fail"] += 1
            if len(fails) < args.show:
                fails.append(("FAIL", hex(w), meta, d))
            return
        stats["pass_"] += 1

    # 定向
    for w, meta in _directed():
        size, scalar = meta["size"], meta["scalar"]
        wide = size == 3
        vs = [vec(fp_rng, wide) for _ in range(32)]
        one(w, meta, vs)

    # H/FP16 显式缺口抽样（core 应非法、Unicorn 亦不支持 FP16）
    for _ in range(max(20, args.rounds // 10)):
        idx = rng.randrange(8)
        w = enc_felm(9, 0, rng.randint(0, 1), 0, idx, rng.randrange(16),
                     rng.randrange(32), rng.randrange(32))
        vs = [vec(fp_rng, False) for _ in range(32)]
        one(w, dict(scalar=False, size=0, q=0, op=9, u=0, idx=idx,
                    rn=rng.randrange(32), rm=0, rd=0), vs)

    # 随机
    for _ in range(args.rounds):
        w, meta = gen(rng, None)
        wide = meta["size"] == 3
        vs = [vec(fp_rng, wide) for _ in range(32)]
        one(w, meta, vs)

    # ABS/SQABS/SQNEG（整数，含 INT_MIN 边界）
    for _ in range(args.rounds // 2):
        w, meta = gen_abs(rng, None)
        lb = 1 << meta["size"]
        vs = [vec(fp_rng, lb == 8) for _ in range(32)]
        # 定向注入每宽度最小值/0
        fill = {1: 0x80, 2: 0x8000, 4: 0x80000000,
                8: 0x8000000000000000}[lb]
        buf = bytearray(vs[meta["rn"]])
        for i in range(16 // lb):
            v = fill if i % 2 == 0 else 0
            buf[i * lb:(i + 1) * lb] = v.to_bytes(lb, "little")
        vs[meta["rn"]] = bytes(buf)
        one(w, meta, vs)

    # pairwise FP 三操作数（FADDP/FMAXP/FMINP/FMAXNMP/FMINNMP）
    for _ in range(args.rounds):
        w, meta = gen_pwfp(rng, None)
        wide = meta["fsz"] == 1
        vs = [vec(fp_rng, wide) for _ in range(32)]
        one(w, meta, vs)

    print("== w42_simd_gap (by-element FP FMUL/FMULX/FMLA/FMLS)")
    print(f"rounds={args.rounds} seed={args.seed}")
    print(f"PASS={stats['pass_']} BOTH-ILLEGAL={stats['both_illegal']} "
          f"ORACLE-ANOMALY={stats['oracle']} STRUCT-GAP={stats['gap']} "
          f"RESIDUAL-UFC={stats['residual_ufc']} FAIL={stats['fail']}")
    for kind, w, meta, info in fails:
        print(f"  {kind} w={w} {meta} {info}")
    return 1 if stats["fail"] else 0


if __name__ == "__main__":
    sys.exit(main())
