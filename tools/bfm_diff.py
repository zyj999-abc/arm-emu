#!/usr/bin/env python3
"""bfm_diff.py — 波29：BFM/SBFM/UBFM（含 BFXIL/BFI 别名）差分探针

单指令随机+边界操作数，对拍 core/arm64.c 与 Unicorn。用于钉死
BN 路径首个分歧指令 bfxil x8, x13, #1, #63（step-diff 实测）。

用法：python3 tools/bfm_diff.py [轮数]
"""
import ctypes
import random
import struct
import sys

HERE = __file__.rsplit("/", 1)[0]
sys.path.insert(0, HERE)
import difftest  # noqa: E402
import fpvec_diff as F  # noqa: E402

BASES = {  # (name, sf, base)
    "bfm": (1, 0xB3400000),
    "sbfm": (1, 0x93400000),
    "ubfm": (1, 0xD3400000),
    "bfmw": (0, 0x33000000),
    "sbfmw": (0, 0x13000000),
    "ubfmw": (0, 0x53000000),
}


def enc(name, rd, rn, immr, imms):
    sf, base = BASES[name]
    return base | (immr << 16) | (imms << 10) | (rn << 5) | rd


def run_c(blob):
    e = difftest.LIB.emu64_new(F.MEMSZ)
    difftest.LIB.emu64_set_jit.argtypes = [ctypes.c_void_p, ctypes.c_int]
    difftest.LIB.emu64_set_jit(e, 0)
    if difftest.LIB.emu64_load(e, blob, len(blob), F.BASE) != 0:
        raise RuntimeError("load failed")
    rc = difftest.LIB.emu64_run(e, F.BASE, 1_000_000)
    res = {"rc": rc,
           "regs": [difftest.LIB.emu64_reg(e, i) for i in range(31)],
           "nzcv": difftest.LIB.emu64_nzcv(e),
           "err": difftest.LIB.emu64_last_error(e)}
    difftest.LIB.emu64_free(e)
    return res


def run_uc(blob, svc_off):
    uc = F.Uc(F.UC_ARCH_ARM64, F.UC_MODE_ARM)
    uc.mem_map(0, F.MEMSZ)
    uc.mem_write(F.BASE, blob)
    uc.reg_write(F.UC_ARM64_REG_SP, 0x1F000)
    uc.reg_write(F.UC_ARM64_REG_NZCV, 0)

    def stop_on_svc(u, addr, size, ud):
        if addr == F.BASE + svc_off:
            u.emu_stop()
    uc.hook_add(F.UC_HOOK_CODE, stop_on_svc)
    try:
        uc.emu_start(F.BASE, F.BASE + svc_off, count=2000)
        err = None
    except Exception as ex:  # noqa: BLE001
        err = str(ex)
    return {"err": err,
            "regs": [uc.reg_read(r) for r in F.UC_REGS],
            "nzcv": (uc.reg_read(F.UC_ARM64_REG_NZCV) >> 28) & 0xF}


def make_prog(insn, rng, sf):
    p = F.P()
    vals = {}
    for reg, val in ((13, rng.getrandbits(64)), (8, rng.getrandbits(64)),
                     (12, rng.getrandbits(64))):
        vals[reg] = val
        F.P.set_x(p, reg, val)
    p.w(insn)
    p.res_x(0, 8)
    n_before = len(p.code)
    blob = p.finish()
    svc_off = (n_before + 1) * 4
    return blob, svc_off, vals


def main():
    rounds = int(sys.argv[1]) if len(sys.argv) > 1 else 400
    rng = random.Random(29)
    bad = 0
    per = {}
    # 重点：观察到的分歧形态 immr=1, imms=63；另加随机/边界组合
    cases = []
    for name in BASES:
        lim = 32 if BASES[name][0] == 0 else 64
        hi = lim - 1
        for (immr, imms) in ((1, hi), (0, 0), (0, hi), (hi, hi), (1, 0),
                             (0, 1), (lim // 2, lim // 2), (5, min(40, hi))):
            cases.append((name, immr, imms))
    for _ in range(rounds):
        for name in BASES:
            lim = 32 if BASES[name][0] == 0 else 64
            cases.append((name, rng.randrange(lim), rng.randrange(lim)))
    for name, immr, imms in cases:
        insn = enc(name, 8, 13, immr, imms)
        sf = BASES[name][0]
        blob, svc_off, vals = make_prog(insn, rng, sf)
        c = run_c(blob)
        u = run_uc(blob, svc_off)
        ok = (c["err"] == 0 and u["err"] is None and
              c["regs"] == u["regs"] and c["nzcv"] == u["nzcv"])
        key = "%s r=%d s=%d" % (name, immr, imms)
        per[key] = per.get(key, 0) + (0 if ok else 1)
        if not ok:
            bad += 1
            print("MISMATCH", key, hex(insn), "err", c["err"], u["err"])
            print("  x13=%#018x x8=%#018x" % (vals[13], vals[8]))
            print("  arm x8=%#018x nzcv=%#x" % (c["regs"][8], c["nzcv"]))
            print("  uc  x8=%#018x nzcv=%#x" % (u["regs"][8], u["nzcv"]))
            if bad >= 20:
                print("rounds=%d mismatches=%d" % (len(cases), bad))
                return 1
    print("cases=%d mismatches=%d bad_by_kind=%s" %
          (len(cases), bad, {k: v for k, v in per.items() if v}))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
