#!/usr/bin/env python3
"""simd_targeted_oracle.py — 波3a D1–D9 定向编码的 Unicorn 黄金对拍

对 docs/research/simd-diff.md §7 列出的每条修复，用其 clang 基准编码在随机
初态下对拍 refmodel 与 Unicorn(QEMU)，覆盖正常与非法边界。日志：
build/simd_targeted_oracle.log。退出码 0 = 全部一致。
"""
import os, random, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import simd_oracle_check as soc

WORDS = [
    ("cnt_q0", 237000714),
    ("cnt_q1", 1310742546),
    ("cnt_self", 237000704),
    ("bit_q0", 782310411),
    ("bit_q1", 1856052243),
    ("bit_self", 782310400),
    ("maxp_q0", 245474316),
    ("maxp_q1", 1315021846),
    ("bic_q0", 241245197),
    ("bic_q1", 1314987028),
    ("ushr4h", 790430734),
    ("ushr8h", 1864172565),
    ("cmgt_q0", 237013007),
    ("cmgt_q1", 1310754839),
    ("tbl_q0", 235143184),
    ("sshl_q0", 237126673),
    ("ext8_16", 1845575682),
    ("ext0_16", 1845559299),
    ("ext15_16", 1845590020),
    ("ext7_16", 1845573637),
    ("ext3_8", 771823622),
    ("ext7_8", 771831815),
    ("ext0_8", 771817480),
    ("smaxp_4s", 1319216130),
    ("sminp_4s", 1319218179),
    ("umaxp_4s", 1856087044),
    ("uminp_4s", 1856089093),
    ("smaxp_2s", 245474311),
    ("sminp_2s_v6", 245411016),
    ("umaxp_2s_v6", 782279881),
    ("cmeq_rm8", 1848151042),
    ("cmhs8h", 1851866115),
    ("cmeq_rm9_8b", 774474756),
    ("cmhs16_rm15", 1848589317),
    ("cmeq4h_rm10", 778734598),
    ("bit_rn8", 1855986946),
    ("bit_rn9_rm10", 782900515),
    ("bit_rn15", 1856445924),
    ("ld1_2x8b", 205562178),
    ("ld1_4x8b", 205529413),
    ("ld1_2x16b", 1279304009),
    ("st1_2x8b", 201367883),
    ("st1_2x16b", 1275109709),
    ("post_ld1_8b", 215970113),
    ("post_ld1_4h", 215971138),
    ("post_ld1_2s", 215972163),
    ("post_ld1_1d", 215973188),
    ("post_ld1_16b", 1289711941),
    ("post_ld1_2d", 1289715014),
    ("post_ld1_8h", 1289712967),
    ("post_st1_4h", 211776840),
    ("post_ld1_reg", 214266185),
    ("ushr_8h", 1864172545),
    ("ushr_4s", 1866138626),
    ("sshr_8h", 1327301635),
    ("sshr_2s", 255394820),
    ("ushr_2d", 1870070789),
    ("shrn_4h", 253527046),
    ("shrn_2s", 255362055),
    ("shrn_8b", 252675080),
    ("ushr8b8", 789054473),
    ("ushr4h16", 789578762),
    ("ldrq_sxtx", 1021569344),
    ("ldrq_sxtx4", 1021573440),
    ("ldrd_sxtx", 4234406208),
    ("ldrs_sxtx", 3160664384),
    ("ldrb_sxtx", 1013180736),
    ("ldrh_sxtx", 2086922560),
    ("strq_sxtx", 1017375041),
    ("ldrq_sxtx4_rd2", 1017379137),
    ("ldrd_lsl3", 1017379137),
    ("ldrs_lsl2", 1017379137),
    ("ldrh_lsl1", 1017379137),
    ("strq_sxtx4", 1017379137),
    ("cmeq2d_r7", 1860733959),
    ("cmhs2d_r9", 1860713481),
    ("cmeq0_2d_r10", 1323341834),
    ("cmgt0_2d_r11", 1323337739),
    ("cmge0_2d_r12", 1860208652),
    ("cmlt0_2d_r13", 1323345933),
    ("cmle0_2d_r14", 1860212750),
    # 波3b D10/D11：ZIP1/ZIP2、REV16/32/64、ADD/SUB/MUL、SSHL/USHL 非字节 lane、SHRN2
    ("zip1_16b", 0x4E003822),
    ("zip1_8b", 0x0E003822),
    ("zip1_8h", 0x4E403822),
    ("zip1_4h", 0x0E403822),
    ("zip1_4s", 0x4E803822),
    ("zip1_2s", 0x0E803822),
    ("zip1_2d", 0x4EC03822),
    ("zip2_16b", 0x4E007822),
    ("zip2_2d", 0x4EC07822),
    ("rev16_16b", 0x4E201801),
    ("rev16_8b", 0x0E201801),
    ("rev32_16b", 0x6E200801),
    ("rev32_8b", 0x2E200801),
    ("rev32_8h", 0x6E600801),
    ("rev32_4h", 0x2E600801),
    ("rev64_16b", 0x4E200801),
    ("rev64_8b", 0x0E200801),
    ("rev64_8h", 0x4E600801),
    ("rev64_4h", 0x0E600801),
    ("rev64_4s", 0x4EA00801),
    ("rev64_2s", 0x0EA00801),
    ("add_16b", 0x4E208422),
    ("sub_16b", 0x6E208422),
    ("mul_16b", 0x4E209C22),
    ("add_2d", 0x4EE08422),
    ("sub_2d", 0x6EE08422),
    ("add_8b", 0x0E208422),
    ("mul_4s", 0x4EA09C22),
    ("sshl_8h", 0x4E614402),
    ("ushl_8h", 0x6E614402),
    ("sshl_4s", 0x4EA14402),
    ("ushl_2s", 0x2EA14402),
    ("sshl_2d", 0x4EE14402),
    ("ushl_2d", 0x6EE14402),
    ("shrn2_8b_s4", 0x4F0C8420),
    ("shrn2_4h_s4", 0x4F1C8420),
    ("shrn2_2s_s4", 0x4F3C8420),
    ("shrn2_8b_s1", 0x4F0F8420),
    ("shrn2_2s_s32", 0x4F208420),
    # 波3b 非法边界（保留编码，两侧须同判非法）
    ("zip_1d_q0_bad", 0x0EC03822),
    ("mul_2d_bad", 0x4EE09C22),
    ("add_1d_q0_bad", 0x0EE08422),
    ("sub_1d_q0_bad", 0x2EE08422),
    ("rev16_size1_bad", 0x0E601801),
    ("rev32_size2_bad", 0x2EA00801),
    ("rev64_size3_bad", 0x0EE00801),
    ("sshl_1d_q0_bad", 0x0EE14402),
    ("ushl_1d_q0_bad", 0x2EE14402),
    # 非法边界（保留编码，两侧须同判非法）
    ("ext_bad_q0_idx8", 0x2E014002),
    ("cmeq_2d_q0_bad", 0x2EE88C02),
    ("ushr_1d_bad", 0x2F7F0401),
    ("ushr_2s32", 0x2F20040B),
    ("sshr_2s32", 0x0F20040C),
]

MEM = lambda k: k.startswith(("ld1", "st1", "post")) or k.startswith(
    ("ldrq", "ldrd", "ldrs", "ldrb", "ldrh", "strq"))


def main():
    rng = random.Random(4242)
    bad = total = 0
    log = []
    for name, w in WORDS:
        for _ in range(10):
            x, sp, q, data = soc._state(rng)
            rn, rm = (w >> 5) & 31, (w >> 16) & 31
            if MEM(name):
                x[rn] = soc.DATA + rng.randrange(0, 0x80)
                if ((w >> 21) & 1) and rm != 31:
                    x[rm] = 8
            if name in ("ldrq_neg8", "strq_neg8"):
                x[rn] = soc.DATA
                x[rm] = (-8) & ((1 << 64) - 1)
            a = soc._ref_run(w, x, sp, q, data)
            b = soc.uc_run(w, x, sp, q, data)
            total += 1
            diffs = []
            if a["illegal"] != b["illegal"]:
                diffs.append("legality")
            elif not a["illegal"]:
                if a["q"] != b["q"]:
                    diffs.append("q:" + ",".join(str(i) for i in range(32)
                                                if a["q"][i] != b["q"][i]))
                if a["x"] != b["x"]:
                    diffs.append("x:" + ",".join(str(i) for i in range(31)
                                                if a["x"][i] != b["x"][i]))
                if a["sp"] != b["sp"]:
                    diffs.append("sp")
                if a["data"] != b["data"]:
                    diffs.append("mem")
            if diffs:
                bad += 1
                if len([l for l in log if l.startswith("[DIFF]")]) < 20:
                    log.append(f"[DIFF] {name} {w:08X} {' '.join(diffs[:4])}")
    log.append(f"---- {total - bad}/{total} refmodel==unicorn"
               "（波3a D1–D9 + 波3b D10/D11/SHRN2 定向编码，各 10 随机态）")
    out = os.path.join(HERE, "..", "build", "simd_targeted_oracle.log")
    with open(out, "w") as f:
        f.write("\n".join(log) + "\n")
    print("\n".join(log))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
