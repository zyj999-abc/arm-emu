#!/usr/bin/env python3
"""simd_oracle_check.py — TD-03：参考模型 vs Unicorn(QEMU) 黄金语义对拍

对每个 AdvSIMD 族随机生成合法编码，在相同初态下分别执行：
  A) tools/refmodel.py + simd_ref.py（本项目的独立参考模型）
  B) Unicorn Engine 2.x（QEMU 派生，AArch64 语义黄金基准）
比较 X/V 寄存器、SP、指定内存窗口与「合法/非法」判定。
用于证明 refmodel 的架构语义正确性；不参与 make diff（差分只跑 refmodel）。
"""
import os
import random
import struct
import sys

from unicorn import Uc, UcError
import unicorn.arm64_const as _ac
from unicorn.arm64_const import UC_ARM64_REG_SP, UC_ARM64_REG_Q0
XREG = [getattr(_ac, f'UC_ARM64_REG_X{i}') for i in range(31)]

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from refmodel import RefModel, RefError
import simd_ref

CODE = 0x1000
DATA = 0x8000
MEMSZ = 1 << 20
MASK128 = (1 << 128) - 1


def _enc(fam, **kw):
    """按族构造编码（字段含义见 simd_ref.py 的掩码注释）。"""
    if fam == "fmov_dx":
        return 0x9E670000 | (kw["rn"] << 5) | kw["rd"]
    if fam == "fmov_sx":
        return 0x1E270000 | (kw["rn"] << 5) | kw["rd"]
    if fam == "fmov_xd":
        return 0x9E660000 | (kw["rn"] << 5) | kw["rd"]
    if fam == "fmov_ws":
        return 0x1E260000 | (kw["rn"] << 5) | kw["rd"]
    if fam == "cnt":
        return 0x0E205800 | (kw["q"] << 30) | (kw["rn"] << 5) | kw["rd"]
    if fam == "addv":
        lb = kw["lb"]
        size = {1: 0, 2: 1, 4: 2}[lb]
        return 0x0E31B800 | (size << 22) | (kw["q"] << 30) | (kw["rn"] << 5) | kw["rd"]
    if fam in ("ld1_nowb", "ld1_post"):
        nib = {1: 7, 2: 0xA, 3: 6, 4: 2}[kw["nregs"]]
        w = 0x0C000000 | (kw["q"] << 30) | (kw["L"] << 22) | (nib << 12) | (kw["rn"] << 5) | kw["rt"]
        if fam == "ld1_post":
            w |= 0x00800C00
            w |= (kw.get("rm", 31) & 31) << 16
        return w
    if fam == "cmeq0":
        lb = kw["lb"]
        size = {1: 0, 2: 1, 4: 2}[lb]
        return 0x0E209800 | (size << 22) | (kw["q"] << 30) | (kw["rn"] << 5) | kw["rd"]
    if fam == "shrn":
        lb = kw["lb"]
        size = {1: 0, 2: 1, 4: 2}[lb]
        immh6 = 16 * lb - kw["shift"]
        return 0x0F008400 | (immh6 << 16) | (kw["rn"] << 5) | kw["rd"]
    if fam == "cmeqr":
        size = {1: 0, 2: 1, 4: 2}[kw["lb"]]
        return 0x2E208C00 | (size << 22) | (kw["q"] << 30) | (kw["rm"] << 16) | (kw["rn"] << 5) | kw["rd"]
    if fam == "bit":
        return 0x2EA01C00 | (kw["q"] << 30) | (kw["rm"] << 16) | (kw["rn"] << 5) | kw["rd"]
    if fam == "ext":
        return 0x2E004000 | (kw["q"] << 30) | (kw["index"] << 12) | (kw["rm"] << 16) | (kw["rn"] << 5) | kw["rd"]
    if fam == "cmhs":
        size = {1: 0, 2: 1, 4: 2}[kw["lb"]]
        return 0x2E203C00 | (size << 22) | (kw["q"] << 30) | (kw["rm"] << 16) | (kw["rn"] << 5) | kw["rd"]
    if fam == "cmzero":
        kind, lb = kw["kind"], kw["lb"]
        size = {1: 0, 2: 1, 4: 2}[lb]
        op6 = {0: 0x22, 1: 0x22, 2: 0x2A, 3: 0x26}[kind]
        u = 1 if kind in (1, 3) else 0
        return (0x0E208800 | (u << 29) | (op6 << 10) | (size << 22) |
                (kw["q"] << 30) | (kw["rn"] << 5) | kw["rd"])
    if fam == "maxminp":
        size = {1: 0, 2: 1, 4: 2}[kw["lb"]]
        op10 = 3 if kw["is_min"] else 1
        return (0x0E20A000 | (kw["u"] << 29) | (op10 << 10) | (size << 22) |
                (kw["q"] << 30) | (kw["rm"] << 16) | (kw["rn"] << 5) | kw["rd"])
    if fam == "shr":
        esz = kw["esz"]
        size = {8: 0, 16: 1, 32: 2, 64: 3}[esz]
        imm = 2 * esz - kw["shift"]
        return (0x0F000400 | (kw["u"] << 29) | (imm << 16) | (size << 22) |
                (kw["q"] << 30) | (kw["rn"] << 5) | kw["rd"])
    if fam == "bic":
        return 0x0E601C00 | (kw["q"] << 30) | (kw["rm"] << 16) | (kw["rn"] << 5) | kw["rd"]
    if fam == "ldrstr_imm12":
        return (0x3D000000 | (kw["size"] << 30) | (kw["opc"] << 22) |
                (kw["imm"] << 10) | (kw["rn"] << 5) | kw["rt"])
    if fam == "ldurstur":
        mode = kw["mode"]
        w = (0x3C000000 | (kw["size"] << 30) | (kw["opc"] << 22) |
             (kw.get("rm", 0) & 31) << 16 | (mode << 10) | (kw["rn"] << 5) | kw["rt"])
        if kw["regoff"]:
            # 官方 regoff 形式 bits11:10 = 10（bit11 固定 1），否则译码非法
            w |= 0x00200000 | 0x00000800 | (kw["opt"] << 13) | ((kw["sh"] & 1) << 12)
        else:
            w |= (kw["imm9"] & 0x1FF) << 12
        return w
    raise ValueError(fam)


def _gen(rng, fam):
    q = rng.randint(0, 1)
    rd, rn, rm = rng.randrange(32), rng.randrange(32), rng.randrange(32)
    if fam == "fmov":
        sub = rng.choice(["dx", "sx", "xd", "ws"])
        rn, rd = rng.randrange(32), rng.randrange(32)
        return _enc("fmov_" + sub, rn=rn, rd=rd)
    if fam == "cnt":
        return _enc("cnt", q=q, rn=rn, rd=rd)
    if fam == "addv":
        lb = rng.choice([1, 2, 4])
        qq = 1 if lb == 4 else rng.randint(0, 1)
        return _enc("addv", lb=lb, q=qq, rn=rn, rd=rd)
    if fam in ("ld1_nowb", "ld1_post"):
        nregs = rng.randint(1, 4)
        qq = rng.randint(0, 1)
        L = rng.randint(0, 1)
        kw = dict(nregs=nregs, q=qq, L=L, rn=rng.randrange(1, 31), rt=rng.randrange(32))
        if fam == "ld1_post":
            kw["rm"] = 31 if rng.random() < 0.5 else rng.randrange(1, 31)
        return _enc(fam, **kw)
    if fam == "cmeq0":
        return _enc("cmeq0", lb=rng.choice([1, 2, 4]), q=q, rn=rn, rd=rd)
    if fam == "shrn":
        lb = rng.choice([1, 2, 4])                 # SHRN（q=0）/ SHRN2（q=1）
        q = rng.randint(0, 1)
        return (0x0F008400 | (q << 30) |
                ((16 * lb - rng.randint(1, 8 * lb)) << 16) | (rn << 5) | rd)
    if fam == "cmeqr":
        return _enc("cmeqr", lb=rng.choice([1, 2, 4]), q=q, rn=rn, rm=rm, rd=rd)
    if fam == "bit":
        return _enc("bit", q=q, rn=rn, rm=rm, rd=rd)
    if fam == "ext":
        ln = 16 if q else 8
        return _enc("ext", q=q, index=rng.randint(0, ln - 1), rn=rn, rm=rm, rd=rd)
    if fam == "cmhs":
        return _enc("cmhs", lb=rng.choice([1, 2, 4]), q=q, rn=rn, rm=rm, rd=rd)
    if fam == "cmzero":
        return _enc("cmzero", kind=rng.randint(0, 3), lb=rng.choice([1, 2, 4]),
                    q=q, rn=rn, rd=rd)
    if fam == "maxminp":
        return _enc("maxminp", lb=rng.choice([1, 2, 4]), q=q, u=rng.randint(0, 1),
                    is_min=rng.randint(0, 1) == 1, rn=rn, rm=rm, rd=rd)
    if fam == "shr":
        esz = rng.choice([8, 16, 32, 64])
        qq = 1 if esz == 64 else q
        return _enc("shr", esz=esz, shift=rng.randint(1, esz), u=rng.randint(0, 1),
                    q=qq, rn=rn, rd=rd)
    if fam == "bic":
        return _enc("bic", q=q, rn=rn, rm=rm, rd=rd)
    if fam == "ldrstr_imm12":
        size = rng.randint(0, 3)
        opc = rng.randint(0, 3)
        if size != 0 and opc >= 2:
            opc = rng.choice([0, 1])
        return _enc("ldrstr_imm12", size=size, opc=opc,
                    imm=rng.randint(0, 0xFFF), rn=rng.randrange(1, 31), rt=rd)
    if fam == "ldurstur":
        regoff = rng.random() < 0.5
        size, opc = rng.randint(0, 3), rng.randint(0, 3)
        if size != 0 and opc >= 2:
            opc = rng.choice([0, 1])
        kw = dict(size=size, opc=opc, rn=rng.randrange(1, 31),
                  rt=rd, regoff=regoff)
        if regoff:
            kw.update(opt=rng.choice([2, 3, 6, 7]), sh=0,
                      rm=rng.randrange(1, 31), mode=0)
        else:
            kw.update(mode=rng.choice([0, 1, 3]), imm9=rng.randint(-256, 255))
        return _enc("ldurstur", **kw)
    if fam == "dup":
        lb = rng.choice([1, 2, 4, 8])
        q = 1 if lb == 8 else rng.randint(0, 1)
        eb = lb
        p = eb.bit_length() - 1              # esize=8<<p? 见下：1->0,2->1,4->2,8->3
        idx = rng.randrange((16 if q else 8) // eb)
        imm5 = (1 << p) | (idx << (p + 1))
        if rng.random() < 0.5:
            return 0x0E000000 | (q << 30) | (imm5 << 16) | (3 << 10) | (rn << 5) | rd
        return 0x0E000000 | (q << 30) | (imm5 << 16) | (1 << 10) | (rn << 5) | rd
    if fam == "tbl":
        nregs = rng.randint(1, 4)
        q = rng.randint(0, 1)
        tbx = rng.randint(0, 1)
        return (0x0E000000 | (q << 30) | (tbx << 12) | ((nregs - 1) << 13) |
                (rng.randrange(32) << 16) | (rn << 5) | rd)
    if fam == "sshl":
        lb = rng.choice([1, 2, 4, 8])              # 含 .2d（仅 Q=1）
        q = 1 if lb == 8 else rng.randint(0, 1)
        return (0x0E204400 | (rng.randint(0, 1) << 29) | (q << 30) |
                ({1: 0, 2: 1, 4: 2, 8: 3}[lb] << 22) | (rm << 16) | (rn << 5) | rd)
    if fam == "zip":
        lb = rng.choice([1, 2, 4, 8])              # 含 .2d（仅 Q=1）
        q = 1 if lb == 8 else rng.randint(0, 1)
        op = 0x7800 if rng.random() < 0.5 else 0x3800
        return (0x0E000000 | (q << 30) | ({1: 0, 2: 1, 4: 2, 8: 3}[lb] << 22) |
                (rm << 16) | op | (rn << 5) | rd)
    if fam == "rev":
        op = rng.choice(["rev16", "rev32", "rev64"])
        q = rng.randint(0, 1)
        if op == "rev16":
            u, opcode, sizes = 0, 0x06, [0]
        elif op == "rev32":
            u, opcode, sizes = 1, 0x02, [0, 1]
        else:
            u, opcode, sizes = 0, 0x02, [0, 1, 2]
        size = rng.choice(sizes)
        return (0x0E000000 | (1 << 21) | (u << 29) | (opcode << 10) |
                (q << 30) | (size << 22) | (rn << 5) | rd)
    if fam == "addsubmul":
        op = rng.choice(["add", "sub", "mul"])
        lb = rng.choice([1, 2, 4]) if op == "mul" else rng.choice([1, 2, 4, 8])
        q = 1 if lb == 8 else rng.randint(0, 1)
        base = 0x0E208400 if op in ("add", "sub") else 0x0E209C00
        u = 1 if op == "sub" else 0
        return (base | (u << 29) | (q << 30) | ({1: 0, 2: 1, 4: 2, 8: 3}[lb] << 22) |
                (rm << 16) | (rn << 5) | rd)
    raise ValueError(fam)


def _state(seed_rng):
    x = [seed_rng.getrandbits(64) for _ in range(31)]
    sp = 0x9000
    q = [seed_rng.getrandbits(128) for _ in range(32)]
    data = bytes(seed_rng.getrandbits(8) for _ in range(0x200))
    return x, sp, q, data


def _ref_run(word, x, sp, q, data):
    m = RefModel(MEMSZ, with_machine=False)
    for i, v in enumerate(x):
        m.x[i] = v
    m.sp = sp
    for i, v in enumerate(q):
        m.fregs[i][:] = v.to_bytes(16, "little")
    m.mem[DATA:DATA + len(data)] = data
    m.mem[CODE:CODE + 4] = word.to_bytes(4, "little")
    m.pc = CODE
    try:
        m.step()
        illegal = False
    except RefError:
        illegal = True
    return {
        "illegal": illegal,
        "x": list(m.x[:31]), "sp": m.sp,
        "q": [int.from_bytes(bytes(b), "little") for b in m.fregs],
        "data": bytes(m.mem[DATA:DATA + len(data)]),
    }


def uc_run(word, x, sp, q, data):
    from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
    mu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    mu.mem_map(0, 0x20000)
    mu.mem_write(CODE, word.to_bytes(4, "little"))
    mu.mem_write(DATA, data)
    for i, v in enumerate(x):
        mu.reg_write(XREG[i], v)
    mu.reg_write(UC_ARM64_REG_SP, sp)
    for i, v in enumerate(q):
        mu.reg_write(UC_ARM64_REG_Q0 + i, v & MASK128)
    try:
        mu.emu_start(CODE, CODE + 4, count=1)
        illegal = False
    except UcError:
        illegal = True
    return {
        "illegal": illegal,
        "x": [mu.reg_read(XREG[i]) for i in range(31)],
        "sp": mu.reg_read(UC_ARM64_REG_SP),
        "q": [mu.reg_read(UC_ARM64_REG_Q0 + i) for i in range(32)],
        "data": bytes(mu.mem_read(DATA, len(data))),
    }


FAMS = ["fmov", "cnt", "addv", "ld1_nowb", "ld1_post", "cmeq0", "shrn",
        "cmeqr", "bit", "ext", "cmhs", "cmzero", "maxminp", "shr", "bic",
        "ldrstr_imm12", "ldurstur", "dup", "tbl", "sshl", "zip", "rev",
        "addsubmul"]


def main():
    seed = int(os.environ.get("SEED", "20261213"))
    per = int(os.environ.get("PER_FAM", "12"))
    rng = random.Random(seed)
    bad = 0
    total = 0
    log = []
    for fam in FAMS:
        for _ in range(per):
            word = _gen(rng, fam)
            x, sp, q, data = _state(rng)
            if fam in ("ld1_nowb", "ld1_post", "ldrstr_imm12", "ldurstur"):
                # 让基址落在 Unicorn 已映射的 DATA 页内，避免「双双访存故障」
                # 伪装成合法/非法一致，导致 regoff 语义未被真正对拍。
                rn = (word >> 5) & 31
                x[rn] = DATA + rng.randrange(0, 0x80)
                if fam == "ld1_post" and ((word >> 16) & 31) != 31:
                    x[(word >> 16) & 31] = rng.randrange(0, 0x40)
                if fam == "ldurstur" and ((word >> 21) & 1):
                    x[(word >> 16) & 31] = rng.randrange(0, 0x40)
            a = _ref_run(word, x, sp, q, data)
            b = uc_run(word, x, sp, q, data)
            total += 1
            diffs = []
            if a["illegal"] != b["illegal"]:
                diffs.append("legality")
            elif not a["illegal"]:
                if a["q"] != b["q"]:
                    diffs.append("q:" + ",".join(str(i) for i in range(32) if a["q"][i] != b["q"][i]))
                if a["x"] != b["x"]:
                    diffs.append("x:" + ",".join(str(i) for i in range(31) if a["x"][i] != b["x"][i]))
                if a["sp"] != b["sp"]:
                    diffs.append("sp")
                if a["data"] != b["data"]:
                    diffs.append("mem")
            if diffs:
                bad += 1
                log.append(f"[DIFF] {fam} {word:08X} {' '.join(diffs[:4])}")
    with open(os.path.join(HERE, "..", "build", "simd_oracle.log"), "w") as f:
        f.write("\n".join(log) + f"\n---- {total - bad}/{total} refmodel==unicorn\n")
    print("\n".join(log[:40]))
    print(f"---- {total - bad}/{total} refmodel==unicorn")
    print("log: build/simd_oracle.log")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
