#!/usr/bin/env python3
"""scalar_isa_diff.py — 波28：BN 相关标量整数指令的 Unicorn 金标准差分

编码来自 clang（tools/scalar_enc.S，52 条），随机操作数对拍
core/arm64.c 解释器与 Unicorn，比较 X0-X30/NZCV。用于快速定位
RSA KAT（BN_mod_exp_mont 路径）失败的指令级根因。

用法：python3 tools/scalar_isa_diff.py [轮数]
"""
import ctypes
import random
import struct
import subprocess
import sys

HERE = __file__.rsplit("/", 1)[0]
sys.path.insert(0, HERE)
import difftest  # noqa: E402
import fpvec_diff as F  # noqa: E402

ENC_S = """add x;add w;sub x;sub w;adc x;adc w;adcs x;adcs w;sbc x;sbc w;
sbcs x;sbcs w;adds x;adds w;subs x;subs w;cmp x;mul x;mul w;
umulh x;smulh x;madd x;madd w;msub x;msub w;udiv x;udiv w;
sdiv x;sdiv w;lsl x;lsl w;lsr x;lsr w;asr x;asr w;ror x;ror w;
csel x eq;csel w ne;csinc x;csinv x;csneg x;
and x;orr x;eor x;bic x;bics x;and w;orr w;eor w;bic w;bics w""".split(";")

ENC_O = "build/w28/scalar_enc.o"


def build_enc():
    subprocess.run(["clang", "--target=aarch64-linux-gnu", "-c",
                    "tools/scalar_enc.S", "-o", ENC_O], check=True,
                   cwd=F.ROOT)
    d = open(F.ROOT + "/" + ENC_O, "rb").read()
    e_shoff = struct.unpack_from("<Q", d, 0x28)[0]
    es = struct.unpack_from("<H", d, 0x3A)[0]
    n = struct.unpack_from("<H", d, 0x3C)[0]
    for i in range(n):
        nm, typ, fl, addr, off, size = struct.unpack_from("<IIQQQQ", d,
                                                            e_shoff + i * es)
        if typ == 1 and size >= 4 * len(ENC_S):
            return list(struct.unpack_from("<%dI" % (size // 4), d, off))
    raise SystemExit("enc .text not found")


def run_c(blob):
    e = difftest.LIB.emu64_new(F.MEMSZ)
    difftest.LIB.emu64_set_jit.argtypes = [ctypes.c_void_p, ctypes.c_int]
    difftest.LIB.emu64_set_jit(e, 0)
    if difftest.LIB.emu64_load(e, blob, len(blob), F.BASE) != 0:
        raise RuntimeError("load failed")
    rc = difftest.LIB.emu64_run(e, F.BASE, 1_000_000)
    res = {
        "rc": rc,
        "regs": [difftest.LIB.emu64_reg(e, i) for i in range(31)],
        "nzcv": difftest.LIB.emu64_nzcv(e),
        "err": difftest.LIB.emu64_last_error(e),
        "pc": difftest.LIB.emu64_pc(e),
    }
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
            "nzcv": (uc.reg_read(F.UC_ARM64_REG_NZCV) >> 28) & 0xF,
            "pc": uc.reg_read(F.UC_ARM64_REG_PC)}


def make_prog(insn, rng):
    p = F.P()
    for reg, val in ((1, rng.getrandbits(64)), (2, rng.getrandbits(64)),
                     (3, rng.getrandbits(64))):
        F.P.set_x(p, reg, val)
    p.w(insn)
    p.res_x(0, 0)
    n_before = len(p.code)      # finish() 会追加 movz x0,#0x18 与 svc
    blob = p.finish()
    svc_off = (n_before + 1) * 4
    return blob, svc_off


def main():
    rounds = int(sys.argv[1]) if len(sys.argv) > 1 else 300
    enc = build_enc()
    assert len(enc) == len(ENC_S), (len(enc), len(ENC_S))
    rng = random.Random(28)
    bad = 0
    per = {}
    for i in range(rounds):
        k = rng.randrange(len(enc))
        name = ENC_S[k].strip()
        blob, svc_off = make_prog(enc[k], rng)
        c = run_c(blob)
        u = run_uc(blob, svc_off)
        ue = 0 if u["err"] is None else 1
        ce = 0 if c["err"] == 0 else 1
        ok = (ce == ue and c["regs"] == u["regs"] and
              c["nzcv"] == u["nzcv"])
        per[name] = per.get(name, 0) + (0 if ok else 1)
        if not ok:
            bad += 1
            print("MISMATCH", name, hex(enc[k]), "err", c["err"], u["err"])
            for j in range(31):
                if c["regs"][j] != u["regs"][j]:
                    print("  x%d c=%#018x u=%#018x" % (j, c["regs"][j], u["regs"][j]))
            print("  nzcv c=%#x u=%#x" % (c["nzcv"], u["nzcv"]))
            if bad >= 15:
                break
    print("rounds=%d mismatches=%d bad_by_kind=%s" %
          (rounds, bad, {k: v for k, v in per.items() if v}))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
