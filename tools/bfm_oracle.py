#!/usr/bin/env python3
"""bfm_oracle.py — 波29：BFM/BFXIL/SBFM/UBFM 的 qemu-aarch64-static 金标准

Unicorn 2.1.4 与 core/arm64.c 曾对 bfxil 语义分歧，故引入第三个独立
执行器 qemu-aarch64-static（8.2.2，tools/assets）裁决：按 crypto_qemu
的做法拼最小 ET_EXEC ELF（单段、代码紧随头），guest write(1,...) 取回
结果。用于钉死位域指令语义并验证修复。

用法：python3 tools/bfm_oracle.py [轮数]    # 返回 0=全部与 qemu 一致
"""
import os
import random
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import crypto_qemu as Q  # noqa: E402

class QBlocked(RuntimeError):
    pass


BASES = {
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


def gen_case_words(insn, src, dst):
    ws = Q.enc_set_reg(13, src)          # Rn
    ws += Q.enc_set_reg(8, dst)          # Rd（同时是入口初值）
    ws.append(insn)
    ws.append(Q.enc_str_q(8, 4, 0))      # 暂存到 [x4]；调用方先设 x4=oaddr
    return ws


def run_batch(qemu, cases):
    """cases: [(name,insn,src,dst)] -> {index: result_u64}"""
    n = len(cases)
    code = []
    for i, (_nm, insn, src, dst) in enumerate(cases):
        oaddr = Q.OUT + 8 * i
        code += Q.enc_set_reg(4, oaddr)
        code += gen_case_words(insn, src, dst)
    out_len = 8 * n
    code += Q.enc_set_reg(0, 1) + Q.enc_set_reg(1, Q.OUT)
    code += Q.enc_set_reg(2, out_len)
    code += Q.enc_set_reg(8, 64) + [Q.enc_svc()]
    code += Q.enc_set_reg(0, 0) + Q.enc_set_reg(8, 93) + [Q.enc_svc()]
    elf = Q._elf(code, b"", out_len)
    tmpd = os.path.join(ROOT, "build", "w29")
    os.makedirs(tmpd, exist_ok=True)
    elfp = os.path.join(tmpd, "bfm_oracle.elf")
    with open(elfp, "wb") as f:
        f.write(elf)
    r = subprocess.run([qemu, elfp], stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, timeout=120)
    if r.returncode != 0:
        # 本容器实测：qemu-user 8.2.2 对合法 ELF 在首个 TB 前静默 exit(1)
        # （与波27 记录一致，见 docs/HANDOFF §19）。此时判 QEMU-BLOCKED，
        # 由调用方 skip，不得据此宣称语义通过。
        raise QBlocked("qemu rc=%d err=%r" % (r.returncode, r.stderr[:300]))
    if len(r.stdout) != out_len:
        raise RuntimeError("qemu 输出 %d != %d" % (len(r.stdout), out_len))
    return [int.from_bytes(r.stdout[i * 8:(i + 1) * 8], "little")
            for i in range(n)]


def main():
    rounds = int(sys.argv[1]) if len(sys.argv) > 1 else 10
    qemu = Q.find_qemu()
    print("qemu:", qemu or "NOT FOUND")
    if not qemu:
        return 2
    rng = random.Random(29)
    cases = []
    meta = []
    # 定向边界 + 随机；W 变体只用 <32 的合法立即数
    for name in BASES:
        lim = 32 if BASES[name][0] == 0 else 64
        hi = lim - 1
        for immr, imms in ((1, hi), (0, 0), (0, hi), (hi, hi), (1, 0),
                           (0, 1), (lim // 2, lim // 2), (5, min(40, hi)),
                           (hi - 1, hi - 2)):
            cases.append((name, enc(name, 8, 13, immr, imms),
                          rng.getrandbits(64), rng.getrandbits(64)))
    for _ in range(rounds):
        for name in BASES:
            lim = 32 if BASES[name][0] == 0 else 64
            cases.append((name, enc(name, 8, 13, rng.randrange(lim),
                                    rng.randrange(lim)),
                          rng.getrandbits(64), rng.getrandbits(64)))
    bad = 0
    for s in range(0, len(cases), 60):
        batch = cases[s:s + 60]
        try:
            got = run_batch(qemu, batch)
        except QBlocked as ex:
            print("QEMU-BLOCKED: %s" % ex)
            return 2
        for (name, insn, src, dst), g in zip(batch, got):
            # 用 core/arm64.c 跑同一用例（经 Unicorn 之外的 C 引擎）
            exp = ref_arm(insn, src, dst)
            ok = g == exp
            if not ok:
                bad += 1
                print("MISMATCH %s insn=%#010x src=%#018x dst=%#018x "
                      "qemu=%#018x arm=%#018x" % (name, insn, src, dst, g, exp))
                if bad >= 20:
                    print("cases=%d mismatches>=%d" % (len(cases), bad))
                    return 1
    print("cases=%d mismatches=%d" % (len(cases), bad))
    return 1 if bad else 0


_REF = None


def ref_arm(insn, src, dst):
    """core/arm64.c 解释器对单条位域指令的结果（走 libarmemu）。"""
    global _REF
    import ctypes
    import difftest
    import fpvec_diff as F
    if _REF is None:
        e = difftest.LIB.emu64_new(F.MEMSZ)
        difftest.LIB.emu64_set_jit.argtypes = [ctypes.c_void_p, ctypes.c_int]
        difftest.LIB.emu64_set_jit(e, 0)
        _REF = e
    e = _REF
    import bn_diff_test as B  # noqa: F401  (复用编码器概念，无副作用)
    # 组装：mov x13,src; mov x8,dst; insn; str x8,[x4]; 停机 svc
    from fpvec_diff import P, set_x, str_x
    p = P()
    set_x(p, 13, src)
    set_x(p, 8, dst)
    set_x(p, 4, F.RES)
    p.w(insn)
    p.w(str_x(8, 4, 0))
    n = len(p.code)
    blob = p.finish()
    difftest.LIB.emu64_load(e, blob, len(blob), F.BASE)
    difftest.LIB.emu64_set_pc(e, F.BASE)
    rc = difftest.LIB.emu64_run(e, F.BASE, 1_000_000)
    if rc != 0:
        raise RuntimeError("arm run rc=%d err=%d" % (rc, difftest.LIB.emu64_last_error(e)))
    m = ctypes.cast(difftest.LIB.emu64_mem(e), ctypes.POINTER(ctypes.c_uint8))
    return int.from_bytes(bytes(m[F.RES:F.RES + 8]), "little")


if __name__ == "__main__":
    sys.exit(main())
