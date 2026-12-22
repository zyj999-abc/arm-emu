#!/usr/bin/env python3
"""w41_simd_diff.py — 波41：AdvSIMD 三操作数/移位立即数/比较·绝对值·取反/
跨 lane/标量 FP 常用族的 Unicorn 金标准差分审计（负载无关）。

方法：同一单指令程序（可选 msr nzcv 前置）分别交 core/*.c（经 libsimd_shim.so
注入 V0-V31/FPSR）与 Unicorn 2.x，比较 X0-X30、V0-V31、NZCV、FPSR、PC、err。
每族 directed 边界 + 随机用例；编码公式由 build/w41/enc_ref.S clang 汇编基准
逐条自检（--enc-selftest）。Unicorn 不支持的编码记 skip，不以 refmodel 自证。

用法：python3 tools/w41_simd_diff.py [--rounds N] [--seed S] [--filter substr]
      [--show K] [--enc-selftest]
返回 0 全一致；发现分歧打印前 K 条并返回 1。
"""
import argparse
import ctypes
import os
import random
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import difftest  # noqa: E402  （触发 shim 构建；复用 core 侧运行器）

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM  # noqa: E402
from unicorn.arm64_const import *  # noqa: E402,F403

BASE = 0x1000
MEMSZ = 1 << 20
MSR_NZCV = 0xD51B4200          # msr nzcv, x0
MRS_NZCV = 0xD53B4200 | 30     # mrs x30, nzcv


def _mk_xregs():
    import unicorn.arm64_const as A
    return [A.UC_ARM64_REG_X0 + i for i in range(29)] + \
           [A.UC_ARM64_REG_X29, A.UC_ARM64_REG_X30]


_XREGS = None

LIB = difftest.LIB
LIB.emu64_simd_set.argtypes = [ctypes.c_void_p, ctypes.c_int,
                               ctypes.POINTER(ctypes.c_uint8)]
LIB.emu64_fpsr_set.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
LIB.emu64_set_reg.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_uint64]


# ---------------------------------------------------------------- 编码自检
# clang --target=aarch64-linux-gnu -march=armv8.2-a+fp16+crypto 汇编
# build/w41/enc_ref.S 的产物（rd=9, rn=5, rm=6, ra=7），逐条与编码器对拍。
REF_ENC = {
    "add_b": 0x4E2684A9, "add_s": 0x4EA684A9, "sub_s": 0x6EA684A9,
    "mul_s": 0x4EA69CA9, "mla_s": 0x4EA694A9, "mls_s": 0x6EA694A9,
    "and_b": 0x4E261CA9, "bic_b": 0x4E661CA9, "orr_b": 0x4EA61CA9,
    "orn_b": 0x4EE61CA9, "eor_b": 0x6E261CA9, "bsl_b": 0x6E661CA9,
    "bit_b": 0x6EA61CA9, "bif_b": 0x6EE61CA9,
    "cmeq_b": 0x6E268CA9, "cmhs_b": 0x6E263CA9, "cmhi_s": 0x6EA634A9,
    "cmgt_s": 0x4EA634A9, "cmge_s": 0x4EA63CA9, "cmtst_s": 0x4EA68CA9,
    "addp_s": 0x4EA6BCA9, "umaxp_s": 0x6EA6A4A9, "smaxp_s": 0x4EA6A4A9,
    "uminp_s": 0x6EA6ACA9,
    "ext_16b": 0x6E0618A9, "zip1_b": 0x4E0638A9, "zip2_b": 0x4E0678A9,
    "uzp1_b": 0x4E0618A9, "uzp2_b": 0x4E0658A9, "trn1_b": 0x4E0628A9,
    "trn2_b": 0x4E0668A9,
    "uaddw_s": 0x2E6610A9, "uaddw2_s": 0x6E6610A9,
    "smull_s": 0x0E66C0A9, "umlal_s": 0x2E6680A9,
    "umull_d": 0x2EA6C0A9, "umlal_d": 0x2EA680A9,
    "pmull_h": 0x0E26E0A9, "pmull2_h": 0x4E26E0A9, "pmull_q": 0x0EE6E0A9,
    "ushr_s": 0x6F3D04A9, "sshr_s": 0x4F3B04A9, "shl_s": 0x4F2354A9,
    "shrn_h": 0x0F1C84A9, "shrn2_h": 0x4F1C84A9,
    "sshll_s": 0x0F13A4A9, "ushll_s": 0x2F15A4A9,
    "cmeq0_b": 0x4E2098A9, "cmgt0_b": 0x0E2088A9, "cmge0_b": 0x2E2088A9,
    "cmlt0_b": 0x0E20A8A9, "cmle0_b": 0x2E2098A9,
    "neg_s": 0x6EA0B8A9, "addv_b": 0x4E31B8A9, "saddlv_h": 0x4E3038A9,
    "smaxv_s": 0x4EB0A8A9, "uminv_h": 0x6E71A8A9, "saddlp_s": 0x4E6028A9,
    "sadalp_s": 0x4E6068A9,
    "faddp_d": 0x7E70D8A9, "faddp_s": 0x7E30D8A9,
    "fmaxp_d": 0x7E70F8A9, "fminp_s": 0x7EB0F8A9,
    "fmaxnmp_d": 0x7E70C8A9, "fminnmp_s": 0x7EB0C8A9,
    "fmaxv_s": 0x6E30F8A9, "fminv_s": 0x6EB0F8A9, "fmaxnmv_s": 0x6E30C8A9,
    "fabs_v2s": 0x0EA0F8A9, "fneg_v2d": 0x6EE0F8A9,
    "fadd_v4s": 0x4E26D4A9, "fsub_v2d": 0x4EE6D4A9, "fmul_v4s": 0x6E26DCA9,
    "fcmeq_v4s": 0x4E26E4A9, "fcmgt_v4s": 0x6EA6E4A9, "fcmge_v4s": 0x6E26E4A9,
    "fcmeq0_v4s": 0x4EA0D8A9, "fcmgt0_v4s": 0x4EA0C8A9,
    "fcmge0_v4s": 0x6EA0C8A9,
    "fmovi_s": 0x1E2E1009, "fmovi_d": 0x1E609009,
    "fmovr_s": 0x1E2040A9, "fmovr_d": 0x1E6040A9,
    "fadd_s": 0x1E2628A9, "fadd_d": 0x1E6628A9, "fsub_s": 0x1E2638A9,
    "fmul_s": 0x1E2608A9, "fdiv_s": 0x1E2618A9, "fsqrt_s": 0x1E21C0A9,
    "fabs_s": 0x1E20C0A9, "fneg_s": 0x1E2140A9,
    "fcvt_sd": 0x1E6240A9, "fcvt_ds": 0x1E22C0A9,
    "scvtf_sw": 0x1E2200A9, "scvtf_dx": 0x9E6200A9,
    "ucvtf_sw": 0x1E2300A9, "ucvtf_dx": 0x9E6300A9,
    "scvtf_r_s": 0x5E21D8A9, "ucvtf_r_d": 0x7E61D8A9,
    "fcvtzs_ws": 0x1E3800A9, "fcvtzs_xd": 0x9E7800A9,
    "fcvtzu_ws": 0x1E3900A9, "fcvtzs_rs": 0x5EA1B8A9,
    "fcvtzu_rd": 0x7EE1B8A9,
    "frintn_s": 0x1E2440A9, "frintp_d": 0x1E64C0A9,
    "frintm_s": 0x1E2540A9, "frintz_d": 0x1E65C0A9,
    "frinta_s": 0x1E2640A9, "frintx_s": 0x1E2740A9,
    "frinti_s": 0x1E27C0A9,
    "fcmp_s": 0x1E2620A0, "fcmpe_s": 0x1E2620B0,
    "fcmp0_s": 0x1E2020A8, "fcmpe0_s": 0x1E2020B8,
    "fccmp_s": 0x1E2604A0, "fccmpe_s": 0x1E2644B0,
    "fmadd_d": 0x1F461CA9, "fmsub_d": 0x1F469CA9,
    "fnmadd_d": 0x1F661CA9, "fnmsub_d": 0x1F669CA9,
    "fcsel_s": 0x1E260CA9, "fcsel_d": 0x1E66BCA9,
    "fmax_s": 0x1E2648A9, "fmin_d": 0x1E6658A9,
}


def enc_selftest():
    """代表性编码与 clang 基准逐字对拍。"""
    rd, rn, rm, ra = 9, 5, 6, 7
    q, sz = 1, 2
    got = {
        "add_b": 0x0E208400 | (1 << 30) | (0 << 22) | (rm << 16) | (rn << 5) | rd,
        "add_s": 0x0E208400 | (1 << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd,
        "sub_s": 0x2E208400 | (1 << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd,
        "mul_s": 0x0E209C00 | (1 << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd,
        "mla_s": 0x0E209400 | (1 << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd,
        "mls_s": 0x2E209400 | (1 << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd,
        "and_b": 0x0E201C00 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "bic_b": 0x0E601C00 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "orr_b": 0x0EA01C00 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "orn_b": 0x0EE01C00 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "eor_b": 0x2E201C00 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "bsl_b": 0x2E601C00 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "bit_b": 0x2EA01C00 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "bif_b": 0x2EE01C00 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "cmeq_b": 0x2E208C00 | (1 << 30) | (0 << 22) | (rm << 16) | (rn << 5) | rd,
        "cmhs_b": 0x2E203C00 | (1 << 30) | (0 << 22) | (rm << 16) | (rn << 5) | rd,
        "cmhi_s": 0x2E203400 | (1 << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd,
        "cmgt_s": 0x0E203400 | (1 << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd,
        "cmge_s": 0x0E203C00 | (1 << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd,
        "cmtst_s": 0x0E208C00 | (1 << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd,
        "addp_s": 0x0E20BC00 | (1 << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd,
        "umaxp_s": 0x2E20A000 | (1 << 30) | (1 << 10) | (sz << 22) | (rm << 16) | (rn << 5) | rd,
        "smaxp_s": 0x0E20A000 | (1 << 30) | (1 << 10) | (sz << 22) | (rm << 16) | (rn << 5) | rd,
        "uminp_s": 0x2E20A000 | (1 << 30) | (3 << 10) | (sz << 22) | (rm << 16) | (rn << 5) | rd,
        "ext_16b": 0x2E000000 | (1 << 30) | (rm << 16) | (3 << 11) | (rn << 5) | rd,
        "zip1_b": 0x0E003800 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "zip2_b": 0x0E007800 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "uzp1_b": 0x0E001800 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "uzp2_b": 0x0E005800 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "trn1_b": 0x0E002800 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "trn2_b": 0x0E006800 | (1 << 30) | (rm << 16) | (rn << 5) | rd,
        "uaddw_s": 0x2E201000 | (0 << 30) | (1 << 22) | (rm << 16) | (rn << 5) | rd,
        "uaddw2_s": 0x2E201000 | (1 << 30) | (1 << 22) | (rm << 16) | (rn << 5) | rd,
        "smull_s": 0x0E20C000 | (0 << 30) | (1 << 22) | (rm << 16) | (rn << 5) | rd,
        "umlal_s": 0x2E208000 | (0 << 30) | (1 << 22) | (rm << 16) | (rn << 5) | rd,
        "umull_d": 0x2E20C000 | (0 << 30) | (2 << 22) | (rm << 16) | (rn << 5) | rd,
        "umlal_d": 0x2E208000 | (0 << 30) | (2 << 22) | (rm << 16) | (rn << 5) | rd,
        "pmull_h": 0x0E20E000 | (0 << 30) | (0 << 22) | (rm << 16) | (rn << 5) | rd,
        "pmull2_h": 0x0E20E000 | (1 << 30) | (0 << 22) | (rm << 16) | (rn << 5) | rd,
        "pmull_q": 0x0EE0E000 | (0 << 30) | (3 << 22) | (rm << 16) | (rn << 5) | rd,
        "ushr_s": 0x0F000400 | (1 << 30) | (1 << 29) | (61 << 16) | (rn << 5) | rd,
        "sshr_s": 0x0F000400 | (1 << 30) | (0 << 29) | (59 << 16) | (rn << 5) | rd,
        "shl_s": 0x0F005400 | (1 << 30) | (35 << 16) | (rn << 5) | rd,
        "shrn_h": 0x0F008400 | (0 << 30) | (28 << 16) | (rn << 5) | rd,
        "shrn2_h": 0x0F008400 | (1 << 30) | (28 << 16) | (rn << 5) | rd,
        "sshll_s": 0x0F00A400 | (0 << 29) | (19 << 16) | (rn << 5) | rd,
        "ushll_s": 0x0F00A400 | (1 << 29) | (21 << 16) | (rn << 5) | rd,
        "cmeq0_b": 0x0E209800 | (1 << 30) | (rn << 5) | rd,
        "cmgt0_b": 0x0E208800 | (0 << 30) | (0x22 << 10) | (rn << 5) | rd,
        "cmge0_b": 0x0E208800 | (1 << 29) | (0x22 << 10) | (rn << 5) | rd,
        "cmlt0_b": 0x0E208800 | (0 << 30) | (0x2A << 10) | (rn << 5) | rd,
        "cmle0_b": 0x0E208800 | (1 << 29) | (0x26 << 10) | (rn << 5) | rd,
        "neg_s": 0x2E20B800 | (1 << 30) | (sz << 22) | (rn << 5) | rd,
        "addv_b": 0x0E31B800 | (1 << 30) | (0 << 22) | (rn << 5) | rd,
        "saddlv_h": 0x0E303800 | (1 << 30) | (0 << 22) | (rn << 5) | rd,
        "smaxv_s": 0x0E30A800 | (1 << 30) | (2 << 22) | (rn << 5) | rd,
        "uminv_h": 0x2E31A800 | (1 << 30) | (1 << 22) | (rn << 5) | rd,
        "saddlp_s": 0x0E202800 | (1 << 30) | (1 << 22) | (rn << 5) | rd,
        "sadalp_s": 0x0E206800 | (1 << 30) | (1 << 22) | (rn << 5) | rd,
        "faddp_d": 0x3E30D800 | (1 << 30) | (1 << 22) | (rn << 5) | rd,
        "faddp_s": 0x3E30D800 | (1 << 30) | (0 << 22) | (rn << 5) | rd,
        "fmaxp_d": 0x3E30F800 | (1 << 30) | (1 << 22) | (rn << 5) | rd,
        "fminp_s": 0x3EB0F800 | (1 << 30) | (0 << 22) | (rn << 5) | rd,
        "fmaxnmp_d": 0x3E30C800 | (1 << 30) | (1 << 22) | (rn << 5) | rd,
        "fminnmp_s": 0x3EB0C800 | (1 << 30) | (0 << 22) | (rn << 5) | rd,
        "fmaxv_s": 0x2E30F800 | (1 << 30) | (0 << 22) | (rn << 5) | rd,
        "fminv_s": 0x2EB0F800 | (1 << 30) | (0 << 22) | (rn << 5) | rd,
        "fmaxnmv_s": 0x2E30C800 | (1 << 30) | (0 << 22) | (rn << 5) | rd,
        "fabs_v2s": 0x0EA0F800 | (0 << 30) | (0 << 22) | (rn << 5) | rd,
        "fneg_v2d": 0x2EA0F800 | (1 << 30) | (1 << 22) | (rn << 5) | rd,
        "fadd_v4s": 0x0E20D400 | (1 << 30) | (0 << 22) | (rm << 16) | (rn << 5) | rd,
        "fsub_v2d": 0x0EA0D400 | (1 << 30) | (1 << 22) | (rm << 16) | (rn << 5) | rd,
        "fmul_v4s": 0x2E20DC00 | (1 << 30) | (0 << 22) | (rm << 16) | (rn << 5) | rd,
        "fcmeq_v4s": 0x0E20E400 | (1 << 30) | (0 << 22) | (rm << 16) | (rn << 5) | rd,
        "fcmgt_v4s": 0x2EA0E400 | (1 << 30) | (0 << 22) | (rm << 16) | (rn << 5) | rd,
        "fcmge_v4s": 0x2E20E400 | (1 << 30) | (0 << 22) | (rm << 16) | (rn << 5) | rd,
        "fcmeq0_v4s": 0x0EA0D800 | (1 << 30) | (0 << 22) | (rn << 5) | rd,
        "fcmgt0_v4s": 0x0EA0C800 | (1 << 30) | (0 << 22) | (rn << 5) | rd,
        "fcmge0_v4s": 0x2EA0C800 | (1 << 30) | (0 << 22) | (rn << 5) | rd,
        "fmovi_s": 0x1E201000 | (0x70 << 13) | rd,
        "fmovi_d": 0x1E201000 | (1 << 22) | (0x04 << 13) | rd,
        "fmovr_s": 0x1E204000 | (rn << 5) | rd,
        "fmovr_d": 0x1E204000 | (1 << 22) | (rn << 5) | rd,
        "fadd_s": 0x1E202800 | (rm << 16) | (rn << 5) | rd,
        "fadd_d": 0x1E202800 | (1 << 22) | (rm << 16) | (rn << 5) | rd,
        "fsub_s": 0x1E203800 | (rm << 16) | (rn << 5) | rd,
        "fmul_s": 0x1E200800 | (rm << 16) | (rn << 5) | rd,
        "fdiv_s": 0x1E201800 | (rm << 16) | (rn << 5) | rd,
        "fsqrt_s": 0x1E21C000 | (rn << 5) | rd,
        "fabs_s": 0x1E20C000 | (rn << 5) | rd,
        "fneg_s": 0x1E214000 | (rn << 5) | rd,
        "fcvt_sd": 0x1E224000 | (1 << 22) | (rn << 5) | rd,
        "fcvt_ds": 0x1E22C000 | (rn << 5) | rd,
        "scvtf_sw": 0x1E220000 | (rn << 5) | rd,
        "scvtf_dx": 0x1E220000 | (1 << 31) | (1 << 22) | (rn << 5) | rd,
        "ucvtf_sw": 0x1E230000 | (rn << 5) | rd,
        "ucvtf_dx": 0x1E230000 | (1 << 31) | (1 << 22) | (rn << 5) | rd,
        "scvtf_r_s": 0x5E21D800 | (rn << 5) | rd,
        "ucvtf_r_d": 0x7E21D800 | (1 << 22) | (rn << 5) | rd,
        "fcvtzs_ws": 0x1E380000 | (rn << 5) | rd,
        "fcvtzs_xd": 0x1E380000 | (1 << 31) | (1 << 22) | (rn << 5) | rd,
        "fcvtzu_ws": 0x1E390000 | (rn << 5) | rd,
        "fcvtzs_rs": 0x5EA1B800 | (rn << 5) | rd,
        "fcvtzu_rd": 0x7EA1B800 | (1 << 22) | (rn << 5) | rd,
        "frintn_s": 0x1E244000 | (rn << 5) | rd,
        "frintp_d": 0x1E24C000 | (1 << 22) | (rn << 5) | rd,
        "frintm_s": 0x1E254000 | (rn << 5) | rd,
        "frintz_d": 0x1E25C000 | (1 << 22) | (rn << 5) | rd,
        "frinta_s": 0x1E264000 | (rn << 5) | rd,
        "frintx_s": 0x1E274000 | (rn << 5) | rd,
        "frinti_s": 0x1E27C000 | (rn << 5) | rd,
        "fcmp_s": 0x1E202000 | (rm << 16) | (rn << 5) | 0,
        "fcmpe_s": 0x1E202000 | (rm << 16) | (rn << 5) | (1 << 4),
        "fcmp0_s": 0x1E202000 | (rn << 5) | (1 << 3),
        "fcmpe0_s": 0x1E202000 | (rn << 5) | (1 << 4) | (1 << 3),
        "fccmp_s": 0x1E200400 | (rm << 16) | (rn << 5),
        "fccmpe_s": 0x1E200400 | (rm << 16) | (4 << 12) | (1 << 4) | (rn << 5),
        "fmadd_d": 0x1F000000 | (1 << 22) | (rm << 16) | (ra << 10) | (rn << 5) | rd,
        "fmsub_d": 0x1F000000 | (1 << 22) | (rm << 16) | (1 << 15) | (ra << 10) | (rn << 5) | rd,
        "fnmadd_d": 0x1F000000 | (1 << 22) | (1 << 21) | (rm << 16) | (ra << 10) | (rn << 5) | rd,
        "fnmsub_d": 0x1F000000 | (1 << 22) | (1 << 21) | (rm << 16) | (1 << 15) | (ra << 10) | (rn << 5) | rd,
        "fcsel_s": 0x1E200C00 | (rm << 16) | (0 << 12) | (rn << 5) | rd,
        "fcsel_d": 0x1E200C00 | (1 << 22) | (rm << 16) | (0xB << 12) | (rn << 5) | rd,
        "fmax_s": 0x1E204800 | (rm << 16) | (rn << 5) | rd,
        "fmin_d": 0x1E205800 | (1 << 22) | (rm << 16) | (rn << 5) | rd,
    }
    bad = [(k, hex(v), hex(got.get(k, 0))) for k, v in REF_ENC.items()
           if got.get(k) != v]
    return bad


# ---------------------------------------------------------------- 数据生成
EDGE8 = [0x00, 0x01, 0x7F, 0x80, 0xFE, 0xFF]
EDGE16 = [0x0000, 0x0001, 0x7FFF, 0x8000, 0xFFFE, 0xFFFF]
EDGE32 = [0x00000000, 0x00000001, 0x7FFFFFFF, 0x80000000,
          0xFFFFFFFE, 0xFFFFFFFF]
EDGE64 = EDGE32 + [0x7FFFFFFFFFFFFFFF, 0x8000000000000000,
                   0xFFFFFFFFFFFFFFFF, 0x123456789ABCDEF0]


def rand_bytes(rng, n):
    return bytes(rng.randrange(256) for _ in range(n))


def vec_data(rng, mode="rnd"):
    """生成 16 字节向量初值：rnd=随机字节；edge=lane 边界混合。"""
    if mode == "zero":
        return bytes(16)
    if mode == "ff":
        return b"\xff" * 16
    if mode == "edge":
        out = bytearray()
        for lb in (1, 2, 4, 8):
            edges = {1: EDGE8, 2: EDGE16, 4: EDGE32, 8: EDGE64}[lb]
            for _ in range(16 // lb):
                if rng.random() < 0.5:
                    v = rng.choice(edges)
                else:
                    v = rng.getrandbits(8 * lb)
                out += v.to_bytes(lb, "little")
        return bytes(out[:16])
    return rand_bytes(rng, 16)


F32_SPECIAL = [0x00000000, 0x80000000, 0x3F800000, 0xBF800000,
               0x7F800000, 0xFF800000, 0x7FC00000, 0x7F800001,
               0x00800000, 0x007FFFFF, 0x7F7FFFFF, 0x00000001,
               0x40490FDB, 0xC0490FDB]
F64_SPECIAL = [0x0000000000000000, 0x8000000000000000, 0x3FF0000000000000,
               0xBFF0000000000000, 0x7FF0000000000000, 0xFFF0000000000000,
               0x7FF8000000000000, 0x7FF0000000000001, 0x0010000000000000,
               0x000FFFFFFFFFFFFF, 0x7FEFFFFFFFFFFFFF, 0x400921FB54442D18]


def vec_fp(rng, wide, mode="mix"):
    """wide=0: .4s  lanes from F32_SPECIAL/random; wide=1: .2d."""
    out = bytearray()
    lb = 8 if wide else 4
    tab = F64_SPECIAL if wide else F32_SPECIAL
    n = 16 // lb
    for _ in range(n):
        if mode == "edge" or rng.random() < 0.55:
            v = rng.choice(tab)
        else:
            v = rng.getrandbits(8 * lb)
        out += v.to_bytes(lb, "little")
    return bytes(out)


# ---------------------------------------------------------------- 运行器
def run_core(prog, xregs, vregs, flags, fpsr):
    pre = [MSR_NZCV] if flags is not None else []
    words = pre + list(prog)
    blob = b"".join(w.to_bytes(4, "little") for w in words)
    e = LIB.emu64_new(MEMSZ)
    if LIB.emu64_load(e, blob, len(blob), BASE) != 0:
        raise RuntimeError("load failed")
    for i, v in xregs.items():
        LIB.emu64_set_reg(e, i, v)
    if flags is not None:
        LIB.emu64_set_reg(e, 0, (flags & 0xF) << 28)
    for i, b in enumerate(vregs):
        LIB.emu64_simd_set(e, i, (ctypes.c_uint8 * 16)(*b))
    LIB.emu64_fpsr_set(e, fpsr)
    rc = LIB.emu64_run(e, BASE, len(words))
    out = {"rc": rc, "pc": LIB.emu64_pc(e),
           "regs": [LIB.emu64_reg(e, i) for i in range(31)],
           "fregs": _dump_fregs(e),
           "nzcv": LIB.emu64_nzcv(e) & 0xF,
           "fpsr": LIB.emu64_fpsr_get(e),
           "err": LIB.emu64_last_error(e)}
    LIB.emu64_free(e)
    return out, words


def run_uc(prog, xregs, vregs, flags, fpsr):
    blob = b"".join(w.to_bytes(4, "little") for w in prog)
    mu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    mu.mem_map(0, MEMSZ)
    mu.mem_write(BASE, blob)
    mu.reg_write(UC_ARM64_REG_PC, BASE)
    mu.reg_write(UC_ARM64_REG_NZCV, ((flags or 0) & 0xF) << 28)
    mu.reg_write(UC_ARM64_REG_FPSR, fpsr)
    for i, v in xregs.items():
        if i == 0:
            continue                    # core 侧 x0 不可注入，双方同为 0
        mu.reg_write(_XREGS[i], v)
    for i, b in enumerate(vregs):
        mu.reg_write(UC_ARM64_REG_V0 + i, int.from_bytes(b, "little"))
    try:
        mu.emu_start(BASE, BASE + len(blob), count=len(prog))
        err = 0
    except Exception as ex:  # noqa: BLE001
        err = str(ex)
    out = {"rc": 0 if err == 0 else -1,
           "pc": mu.reg_read(UC_ARM64_REG_PC),
           "regs": [mu.reg_read(_XREGS[i]) for i in range(31)],
           "fregs": [mu.reg_read(UC_ARM64_REG_V0 + i).to_bytes(16, "little")
                      for i in range(32)],
           "nzcv": mu.reg_read(UC_ARM64_REG_NZCV) >> 28 & 0xF,
           "fpsr": mu.reg_read(UC_ARM64_REG_FPSR),
           "err": err}
    return out


def compare(a, b, cv):
    """返回 None（一致，含双侧同判非法）、both-illegal 或差异描述。"""
    a_ill = a["rc"] == -1 or a["err"] not in (0, None)
    b_ill = b["rc"] == -1 or isinstance(b["err"], str)
    if a_ill and b_ill:
        return "both-illegal"
    if a_ill != b_ill:
        return (f"legality: core(rc={a['rc']},err={a['err']}) "
                f"uc(rc={b['rc']},err={b['err']!r})")
    d = []
    if a["pc"] != b["pc"]:
        d.append(f"pc:{a['pc']:#x}/{b['pc']:#x}")
    if a["nzcv"] != b["nzcv"]:
        d.append(f"nzcv:{a['nzcv']:#x}/{b['nzcv']:#x}")
    if a["fpsr"] != b["fpsr"]:
        d.append(f"fpsr:{a['fpsr']:#x}/{b['fpsr']:#x}")
    for i in range(1, 31):
        if a["regs"][i] != b["regs"][i]:
            d.append(f"x{i}:{a['regs'][i]:#018x}/{b['regs'][i]:#018x}")
    for i in range(32):
        if cv[i] != b["fregs"][i]:
            d.append(f"v{i}:{cv[i].hex()}/{b['fregs'][i].hex()}")
    return ",".join(d) if d else None


def compare_vec(a, b):
    d = []
    for i in range(32):
        if a[i] != b[i]:
            d.append(f"v{i}:{a[i].hex()}/{b[i].hex()}")
    return d


def _dump_fregs(e):
    buf = (ctypes.c_uint8 * 512)()
    LIB.emu64_simd_dump(e, buf)
    return [bytes(buf[i * 16:(i + 1) * 16]) for i in range(32)]


# ---------------------------------------------------------------- 族生成器
def R(rng):
    return rng.randrange(32)


def maybe_alias(rng, regs):
    if rng.random() < 0.2:
        return regs[0], regs[1], regs[0]
    return regs[0], regs[1], regs[2]


def g_ivec(base, u=None, allow_sz=(0, 1, 2, 3), force_no_d=False,
           needs_acc=False):
    def gen(rng, mode):
        q = rng.randint(0, 1)
        sz = rng.choice(allow_sz)
        if force_no_d and sz == 3:
            sz = rng.choice([0, 1, 2])
        uu = rng.randint(0, 1) if u is None else u
        rn, rm, rd = maybe_alias(rng, [R(rng), R(rng), R(rng)])
        if needs_acc:
            rd = R(rng)
        w = base | (q << 30) | (uu << 29) | (sz << 22) | (rm << 16) | (rn << 5) | rd
        return w
    return gen


def g_shift(kind):
    """ushr/sshr/shl/shrn/sshll/ushll 立即数移位。"""
    def gen(rng, mode):
        if kind in ("ushr", "sshr", "shl"):
            k = rng.randint(0, 3)
            esz = 8 << k
            q = 1 if k == 3 else rng.randint(0, 1)
            imm = rng.randint(esz, 2 * esz - 1)
            rn, rd = R(rng), R(rng)
            u = rng.randint(0, 1)
            base = 0x0F000400 if kind in ("ushr", "sshr") else 0x0F005400
            if kind == "shl":
                u = 0
                # SHL 的 shift=esize 编码会撞到下一档 esize（imm 最高位）→
                # clang/架构视其为非法，只生成 1..esize-1。
                imm = rng.randint(esz + 1, 2 * esz - 1)
            return base | (q << 30) | (u << 29) | (imm << 16) | (rn << 5) | rd
        if kind in ("shrn",):
            k = rng.randint(0, 2)       # esz=8/16/32
            esz = 8 << k
            q = rng.randint(0, 1)
            imm = rng.randint(esz, 2 * esz - 1)
            rn, rd = R(rng), R(rng)
            return 0x0F008400 | (q << 30) | (imm << 16) | (rn << 5) | rd
        # sshll / ushll
        k = rng.randint(0, 2)
        esz = 8 << k
        u = rng.randint(0, 1)
        imm = rng.randint(esz, 2 * esz - 1)
        rn, rd = R(rng), R(rng)
        return 0x0F00A400 | (u << 29) | (imm << 16) | (rn << 5) | rd
    return gen


def g_cmxx_zero(kind):
    def gen(rng, mode):
        q = rng.randint(0, 1)
        sz = rng.choice([0, 1, 2, 3])
        if sz == 3:
            q = 1
        rn, rd = R(rng), R(rng)
        if kind == "cmeq0":
            return 0x0E209800 | (q << 30) | (sz << 22) | (rn << 5) | rd
        op6, u = {"cmgt0": (0x22, 0), "cmge0": (0x22, 1),
                  "cmlt0": (0x2A, 0), "cmle0": (0x26, 1)}[kind]
        return 0x0E208800 | (q << 30) | (u << 29) | (op6 << 10) | (sz << 22) | (rn << 5) | rd
    return gen


def g_ext(rng, mode):
    q = rng.randint(0, 1)
    ln = 16 if q else 8
    idx = rng.randint(0, ln - 1)
    rn, rm, rd = R(rng), R(rng), R(rng)
    return 0x2E000000 | (q << 30) | (rm << 16) | (idx << 11) | (rn << 5) | rd


def g_zip(op):
    def gen(rng, mode):
        q = rng.randint(0, 1)
        sz = rng.choice([0, 1, 2, 3])
        if sz == 3:
            q = 1
        rn, rm, rd = R(rng), R(rng), R(rng)
        base = {"zip1": 0x0E003800, "zip2": 0x0E007800,
                "uzp1": 0x0E001800, "uzp2": 0x0E005800,
                "trn1": 0x0E002800, "trn2": 0x0E006800}[op]
        return base | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd
    return gen


def g_widen(rng, mode):
    q = rng.randint(0, 1)
    sz = rng.choice([0, 1, 2])
    rn, rm, rd = R(rng), R(rng), R(rng)
    return 0x2E201000 | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd


def g_long(op):
    def gen(rng, mode):
        q = rng.randint(0, 1)
        sz = rng.choice([0, 1, 2])
        rn, rm, rd = R(rng), R(rng), R(rng)
        base = {"smull": 0x0E20C000, "umlal": 0x2E208000,
                "umull": 0x2E20C000, "umlal2": 0x2E208000}[op]
        return base | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd
    return gen


def g_pmull(kind):
    def gen(rng, mode):
        q = rng.randint(0, 1)
        rn, rm, rd = R(rng), R(rng), R(rng)
        if kind == "byte":
            return 0x0E20E000 | (q << 30) | (rm << 16) | (rn << 5) | rd
        return 0x0EE0E000 | (q << 30) | (rm << 16) | (rn << 5) | rd
    return gen


def g_neg(rng, mode):
    q = rng.randint(0, 1)
    sz = rng.choice([0, 1, 2, 3])
    if sz == 3:
        q = 1
    rn, rd = R(rng), R(rng)
    return 0x2E20B800 | (q << 30) | (sz << 22) | (rn << 5) | rd


def g_cross_int(op):
    def gen(rng, mode):
        sz = rng.choice([0, 1, 2])
        q = 1 if sz == 2 else rng.randint(0, 1)   # .4s 形态需 Q=1
        rn, rd = R(rng), R(rng)
        base = {"addv": 0x0E31B800, "saddlv": 0x0E303800,
                "uaddlv": 0x2E303800, "smaxv": 0x0E30A800,
                "umaxv": 0x2E30A800, "sminv": 0x0E31A800,
                "uminv": 0x2E31A800, "saddlp": 0x0E202800,
                "uaddlp": 0x2E202800, "sadalp": 0x0E206800,
                "uadalp": 0x2E206800}[op]
        return base | (q << 30) | (sz << 22) | (rn << 5) | rd
    return gen


def g_cross_fp(op):
    def gen(rng, mode):
        if op in ("faddp", "fmaxp", "fminp", "fmaxnmp", "fminnmp"):
            # 标量 pairwise：d9,vn.2d / s9,vn.2s（Q=1）
            base = {"faddp": 0x3E30D800, "fmaxp": 0x3E30F800,
                    "fminp": 0x3EB0F800, "fmaxnmp": 0x3E30C800,
                    "fminnmp": 0x3EB0C800}[op]
            size = rng.randint(0, 1)
            return base | (1 << 30) | (size << 22) | (R(rng) << 5) | R(rng)
        size = 0                  # FMAXV/FMINV/FMAXNMV/FMINNMV 仅 .4S（Q=1）
        q = 1
        rn, rd = R(rng), R(rng)
        base = {"fmaxv": 0x2E30F800, "fminv": 0x2EB0F800,
                "fmaxnmv": 0x2E30C800, "fminnmv": 0x2EB0C800}[op]
        return base | (q << 30) | (rn << 5) | rd
    return gen


def g_fvec(base, wide_ok=True, imm0=False, has_rm=True):
    def gen(rng, mode):
        wide = rng.randint(0, 1)
        q = 1 if wide else rng.randint(0, 1)
        rn = R(rng)
        rm = R(rng) if (has_rm and not imm0) else 0
        rd = R(rng)
        return base | (q << 30) | (wide << 22) | (rm << 16) | (rn << 5) | rd
    return gen


def g_fscal(base, fields, rm_free=True):
    """通用标量 FP：fields 给出固定字段值（type/sf/opc 等）。"""
    def gen(rng, mode):
        rn, rm, rd = R(rng), R(rng), R(rng)
        w = base | (rn << 5) | rd
        if rm_free:
            w |= (rm << 16)
        for bit, val in fields.items():
            w |= (val & ((1 << (bit[0] - bit[1] + 1)) - 1)) << bit[1]
        return w
    return gen


def g_misc(name):
    def gen(rng, mode):
        rn, rm, rd, ra = R(rng), R(rng), R(rng), R(rng)
        if name == "fcmp":
            t = rng.randint(0, 1); e = rng.randint(0, 1); z = rng.randint(0, 1)
            return 0x1E202000 | (t << 22) | (rm << 16) | (rn << 5) | (e << 4) | (z << 3)
        if name == "fccmp":
            t = rng.randint(0, 1); e = rng.randint(0, 1)
            cond = rng.randint(0, 15)
            return (0x1E200400 | (t << 22) | (rm << 16) | (cond << 12) |
                    (e << 4) | (rn << 5))
        if name == "fmadd":
            t = rng.randint(0, 1); o1 = rng.randint(0, 1); o0 = rng.randint(0, 1)
            return 0x1F000000 | (t << 22) | (o1 << 21) | (rm << 16) | (o0 << 15) | (ra << 10) | (rn << 5) | rd
        if name == "fcsel":
            t = rng.randint(0, 1); cond = rng.randint(0, 15)
            return 0x1E200C00 | (t << 22) | (rm << 16) | (cond << 12) | (rn << 5) | rd
        if name == "fmaxmin":
            t = rng.randint(0, 1); is_min = rng.randint(0, 1)
            return (0x1E205800 if is_min else 0x1E204800) | (t << 22) | (rm << 16) | (rn << 5) | rd
        if name == "fmov_imm":
            t = rng.randint(0, 1); imm8 = rng.randrange(256)
            return 0x1E201000 | (t << 22) | (imm8 << 13) | rd
        if name == "fmov_reg":
            t = rng.randint(0, 1)
            return 0x1E204000 | (t << 22) | (rn << 5) | rd
        if name == "frint":
            t = rng.randint(0, 1); m = rng.randint(0, 6)
            bases = [0x1E244000, 0x1E24C000, 0x1E254000, 0x1E25C000,
                     0x1E264000, 0x1E274000, 0x1E27C000]
            return bases[m] | (t << 22) | (rn << 5) | rd
        if name == "fconv_bin":
            # FCVT S<->D
            t = rng.randint(0, 1)
            return (0x1E224000 if t else 0x1E22C000) | (t << 22) | (rn << 5) | rd
        if name == "scvtf":
            sf = rng.randint(0, 1); t = rng.randint(0, 1)
            return 0x1E220000 | (sf << 31) | (t << 22) | (rn << 5) | rd
        if name == "ucvtf":
            sf = rng.randint(0, 1); t = rng.randint(0, 1)
            return 0x1E230000 | (sf << 31) | (t << 22) | (rn << 5) | rd
        if name == "scvtf_r":
            t = rng.randint(0, 1)
            return 0x5E21D800 | (t << 22) | (rn << 5) | rd
        if name == "ucvtf_r":
            t = rng.randint(0, 1)
            return 0x7E21D800 | (t << 22) | (rn << 5) | rd
        if name == "fcvtz":
            sf = rng.randint(0, 1); t = rng.randint(0, 1); un = rng.randint(0, 1)
            return (0x1E390000 if un else 0x1E380000) | (sf << 31) | (t << 22) | (rn << 5) | rd
        if name == "fcvtz_r":
            t = rng.randint(0, 1); un = rng.randint(0, 1)
            return (0x7EA1B800 if un else 0x5EA1B800) | (t << 22) | (rn << 5) | rd
        raise ValueError(name)
    return gen


FAMILIES = []


def addfam(name, gen, kinds=("rnd",)):
    FAMILIES.append(dict(name=name, gen=gen, kinds=kinds))


# 三操作数同宽（整数）
addfam("add", g_ivec(0x0E208400, u=0))
addfam("sub", g_ivec(0x0E208400, u=1))
addfam("mul", g_ivec(0x0E209C00, u=0, force_no_d=True))
addfam("mla", g_ivec(0x0E209400, u=0, force_no_d=True, needs_acc=True))
addfam("mls", g_ivec(0x0E209400, u=1, force_no_d=True, needs_acc=True))
for op, b in [("and", 0x0E201C00), ("bic", 0x0E601C00), ("orr", 0x0EA01C00),
              ("orn", 0x0EE01C00), ("eor", 0x2E201C00), ("bsl", 0x2E601C00),
              ("bit3", 0x2EA01C00), ("bif", 0x2EE01C00)]:
    addfam(op, g_ivec(b, u=None, allow_sz=(0,), force_no_d=True))
for op, b in [("cmeq_r", 0x2E208C00), ("cmhs", 0x2E203C00),
              ("cmhi", 0x2E203400), ("cmgt", 0x0E203400),
              ("cmge", 0x0E203C00), ("cmtst", 0x0E208C00)]:
    addfam(op, g_ivec(b, u=None))
for op, op10, uu in [("smaxp", 1, 0), ("sminp", 3, 0),
                     ("umaxp", 1, 1), ("uminp", 3, 1)]:
    def mk(op10=op10, uu=uu):
        def gen(rng, mode):
            q = rng.randint(0, 1)
            sz = rng.choice([0, 1, 2])
            rn, rm, rd = R(rng), R(rng), R(rng)
            return (0x0E20A000 | (uu << 29) | (op10 << 10) | (q << 30) |
                    (sz << 22) | (rm << 16) | (rn << 5) | rd)
        return gen
    addfam(op, mk())
def _g_addp(rng, mode):
    q = rng.randint(0, 1)
    sz = rng.choice([0, 1, 2, 3] if q else [0, 1, 2])   # Q=0 无 .1d
    rn, rm, rd = R(rng), R(rng), R(rng)
    return 0x0E20BC00 | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd


addfam("addp", _g_addp)

# 三操作数同宽（FP）
addfam("fadd_v", g_fvec(0x0E20D400))
addfam("fsub_v", g_fvec(0x0EA0D400))
addfam("fmul_v", g_fvec(0x2E20DC00))
addfam("fcmeq_v", g_fvec(0x0E20E400))
addfam("fcmgt_v", g_fvec(0x2EA0E400))
addfam("fcmge_v", g_fvec(0x2E20E400))
addfam("fcmeq0_v", g_fvec(0x0EA0D800, imm0=True))
addfam("fcmgt0_v", g_fvec(0x0EA0C800, imm0=True))
addfam("fcmge0_v", g_fvec(0x2EA0C800, imm0=True))
addfam("fabs_v", g_fvec(0x0EA0F800, has_rm=False))
addfam("fneg_v", g_fvec(0x2EA0F800, has_rm=False))

# 3-different / widening / long / cross-lane
addfam("ext", g_ext)
for op in ("zip1", "zip2", "uzp1", "uzp2", "trn1", "trn2"):
    addfam(op, g_zip(op))
addfam("uaddw", g_widen)
for op in ("smull", "umlal", "umull", "umlal2"):
    addfam(op, g_long(op))
addfam("pmull_byte", g_pmull("byte"))
addfam("pmull_1q", g_pmull("1q"))

# 移位立即数
for kind in ("ushr", "sshr", "shl", "shrn", "sshll", "ushll"):
    addfam(kind, g_shift(kind))

# 比较/零比较/取反
for kind in ("cmeq0", "cmgt0", "cmge0", "cmlt0", "cmle0"):
    addfam(kind, g_cmxx_zero(kind))
addfam("neg", g_neg)

# 跨 lane
for op in ("addv", "saddlv", "uaddlv", "smaxv", "umaxv", "sminv",
           "uminv", "saddlp", "uaddlp", "sadalp", "uadalp"):
    addfam(op, g_cross_int(op))
for op in ("faddp", "fmaxp", "fminp", "fmaxnmp", "fminnmp",
           "fmaxv", "fminv", "fmaxnmv", "fminnmv"):
    addfam(op, g_cross_fp(op))

# 标量 FP 常用
addfam("fmov_imm", g_misc("fmov_imm"))
addfam("fmov_reg", g_misc("fmov_reg"))
addfam("fadd_s", g_fscal(0x1E202800, {}))
addfam("fsub_s", g_fscal(0x1E203800, {}))
addfam("fmul_s", g_fscal(0x1E200800, {}))
addfam("fdiv_s", g_fscal(0x1E201800, {}))
addfam("fsqrt_s", g_fscal(0x1E21C000, {}, rm_free=False))
addfam("fabs_s", g_fscal(0x1E20C000, {}, rm_free=False))
addfam("fneg_s", g_fscal(0x1E214000, {}, rm_free=False))
addfam("fconv_sd", g_misc("fconv_bin"))
addfam("scvtf", g_misc("scvtf"))
addfam("ucvtf", g_misc("ucvtf"))
addfam("scvtf_r", g_misc("scvtf_r"))
addfam("ucvtf_r", g_misc("ucvtf_r"))
addfam("fcvtz", g_misc("fcvtz"))
addfam("fcvtz_r", g_misc("fcvtz_r"))
addfam("frint", g_misc("frint"))
addfam("fcmp", g_misc("fcmp"))
addfam("fccmp", g_misc("fccmp"))
addfam("fmadd", g_misc("fmadd"))
addfam("fcsel", g_misc("fcsel"))
addfam("fmaxmin", g_misc("fmaxmin"))


# ---------------------------------------------------------------- directed
def directed_cases():
    """确定性边界用例：(family_name, word, vdict, xdict, flags, fpsr, note)。"""
    C = []

    def add(fam, w, v=None, x=None, fl=None, fpsr=0, note=""):
        C.append((fam, w, v or {}, x or {}, fl, fpsr, note))

    z, ff = bytes(16), b"\xff" * 16
    # 移位边界：shift=1、esz、2esz-1（最大合法 shift）
    for k, esz in ((0, 8), (1, 16), (2, 32)):
        for sh in ((1, esz - 1, esz) if esz > 1 else (1,)):
            imm = 2 * esz - sh
            qb = (1 << 30) if esz == 64 else 0
            add("ushr", 0x0F000400 | qb | (1 << 29) | (imm << 16) | (5 << 5) | 9,
                {5: ff}, note=f"ushr esz={esz} sh={sh}")
            add("sshr", 0x0F000400 | qb | (0 << 29) | (imm << 16) | (5 << 5) | 9,
                {5: ff}, note=f"sshr esz={esz} sh={sh}")
            # SHL shift 上界 esize-1：shift=esize 的 imm=2*esize 会撞到
            # 下一档元素宽度，架构/clang 视其为非法（见 g_shift 注释）。
            if sh < esz:
                add("shl", 0x0F005400 | ((esz + sh) << 16) | (5 << 5) | 9,
                    {5: ff}, note=f"shl esz={esz} sh={sh}")
            add("shrn", 0x0F008400 | (imm << 16) | (5 << 5) | 9,
                {5: ff}, note=f"shrn esz={esz} sh={sh}")
            add("sshll", 0x0F00A400 | ((esz + sh) << 16) | (5 << 5) | 9,
                {5: ff}, note=f"sshll esz={esz} sh={sh}")
            add("ushll", 0x0F00A400 | (1 << 29) | ((esz + sh) << 16) | (5 << 5) | 9,
                {5: ff}, note=f"ushll esz={esz} sh={sh}")
    # esz=64（.2d，Q=1）右移边界：shift=1/63/64，验证符号填充而非宿主 UB
    for sh in (1, 63, 64):
        imm = 128 - sh
        add("ushr", 0x0F000400 | (1 << 30) | (1 << 29) | (imm << 16) |
            (5 << 5) | 9, {5: ff}, note=f"ushr esz=64 sh={sh}")
        add("sshr", 0x0F000400 | (1 << 30) | (0 << 29) | (imm << 16) |
            (5 << 5) | 9, {5: ff}, note=f"sshr esz=64 sh={sh}")
    # Q=0 高 64 位脏值清零
    add("add", 0x0E208400 | (0 << 30) | (2 << 22) | (6 << 16) | (5 << 5) | 9,
        {5: ff, 6: ff, 9: bytes(range(8)) + b"\xaa" * 8}, note="add q0 脏上半")
    add("neg", 0x2E20B800 | (0 << 30) | (2 << 22) | (5 << 5) | 9,
        {5: ff, 9: bytes(range(8)) + b"\xaa" * 8}, note="neg q0 脏上半")
    add("cmeq0", 0x0E209800 | (0 << 30) | (5 << 5) | 9,
        {5: z, 9: bytes(range(8)) + b"\xaa" * 8}, note="cmeq0 q0 全零源")
    # FP NaN/Inf/负零边界
    nan64 = 0x7FF8000000000001
    snan = 0x7FF0000000000001
    inf = 0x7FF0000000000000
    ninf = 0xFFF0000000000000
    den = 0x0010000000000000
    fpv = {5: struct.pack("<Q", inf) + struct.pack("<Q", ninf) +
              struct.pack("<Q", snan) + struct.pack("<Q", nan64),
           6: struct.pack("<d", 0.5) * 2 + struct.pack("<d", -0.0) * 2,
           9: b"\x00" * 16}
    add("fadd_v", 0x0EA0D400 | (1 << 30) | (1 << 22) | (6 << 16) | (5 << 5) | 9,
        dict(fpv), note="fadd NaN/Inf/-0")
    add("fsub_v", 0x0EA0D400 | (1 << 30) | (1 << 22) | (6 << 16) | (5 << 5) | 9,
        dict(fpv), note="fsub NaN/Inf/-0")
    add("fmul_v", 0x2E20DC00 | (1 << 30) | (1 << 22) | (6 << 16) | (5 << 5) | 9,
        dict(fpv), note="fmul NaN/Inf/-0")
    add("fdiv_s", 0x1E201800 | (1 << 22) | (6 << 16) | (5 << 5) | 9,
        {5: struct.pack("<Q", inf), 6: struct.pack("<Q", den)}, note="fdiv inf/den")
    # 标量 FP：NaN/Inf/den/-0
    s_fp = {5: struct.pack("<f", float("nan")), 6: struct.pack("<f", float("inf")),
            9: b"\x00" * 16}
    add("fadd_s", 0x1E202800 | (6 << 16) | (5 << 5) | 9, dict(s_fp),
        note="fadd_s nan/inf")
    add("fsqrt_s", 0x1E21C000 | (5 << 5) | 9, {5: struct.pack("<f", -1.0)},
        note="fsqrt(-1) IOC")
    add("fcmp", 0x1E202000 | (6 << 16) | (5 << 5), dict(s_fp),
        note="fcmp nan/inf")
    add("fmaxmin", 0x1E204800 | (6 << 16) | (5 << 5) | 9, dict(s_fp),
        note="fmax nan/inf")
    add("fmov_imm", 0x1E201000 | (0xFF << 13) | 9, {}, note="fmovi imm=ff")
    add("fmov_imm", 0x1E201000 | (0x00 << 13) | 9, {}, note="fmovi imm=00")
    # FCSEL / FCCMP 条件与标志
    add("fcsel", 0x1E200C00 | (6 << 16) | (3 << 12) | (5 << 5) | 9,
        {}, fl=0b0011, note="fcsel cc=3")
    add("fccmp", 0x1E200400 | (6 << 16) | (5 << 5),
        {}, fl=0b0000, note="fccmp eq")
    # FMADD 符号组合
    add("fmadd", 0x1F000000 | (1 << 22) | (6 << 16) | (7 << 10) | (5 << 5) | 9,
        {5: struct.pack("<d", 2.0), 6: struct.pack("<d", 3.0),
         7: struct.pack("<d", 1.0)}, note="fmadd 2*3+1")
    add("fnmsub", 0x1F000000 | (1 << 22) | (1 << 21) | (6 << 16) | (1 << 15) | (7 << 10) | (5 << 5) | 9,
        {5: struct.pack("<d", 2.0), 6: struct.pack("<d", 3.0),
         7: struct.pack("<d", 1.0)}, note="fnmsub -(2*3)-1")
    # FRINT 模式 × NaN/Inf
    for m, nm in enumerate(("n", "p", "m", "z", "a", "x", "i")):
        bases = [0x1E244000, 0x1E24C000, 0x1E254000, 0x1E25C000,
                 0x1E264000, 0x1E274000, 0x1E27C000]
        add("frint", bases[m] | (5 << 5) | 9,
            {5: struct.pack("<f", float("inf"))}, note=f"frint{nm} inf")
    # SCVTF/FCVTZ 边界：0、-1、INT_MAX/MIN
    for a in (0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF):
        add("scvtf", 0x1E220000 | (5 << 5) | 9, {}, {5: a},
            note=f"scvtf w={a:#x}")
        add("ucvtf", 0x1E230000 | (5 << 5) | 9, {}, {5: a},
            note=f"ucvtf w={a:#x}")
    add("fcvtz", 0x1E380000 | (5 << 5) | 9,
        {5: struct.pack("<f", 2.9)}, note="fcvtzs 2.9")
    add("fcvtz", 0x1E380000 | (5 << 5) | 9,
        {5: struct.pack("<f", -2.9)}, note="fcvtzs -2.9")
    add("fcvtz", 0x1E380000 | (5 << 5) | 9,
        {5: struct.pack("<f", float("nan"))}, note="fcvtzs nan")
    # 跨 lane：全相同/全 NaN/单元素极值
    add("fmaxv", 0x2E30F800 | (1 << 30) | (0 << 22) | (5 << 5) | 9,
        {5: struct.pack("<f", 1.0) * 4}, note="fmaxv all 1")
    add("faddp", 0x3E30D800 | (1 << 30) | (1 << 22) | (5 << 5) | 9,
        {5: struct.pack("<d", 1.0) + struct.pack("<d", -2.0)}, note="faddp d 1+(-2)")
    add("addv", 0x0E31B800 | (1 << 30) | (5 << 5) | 9,
        {5: b"\xff" * 16}, note="addv all 0xff")
    # 长乘/加宽：最小/最大
    add("smull", 0x0E20C000 | (0 << 30) | (0 << 22) | (6 << 16) | (5 << 5) | 9,
        {5: b"\xff" * 8, 6: b"\xff" * 8}, note="smull b min*min")
    add("uaddw", 0x2E201000 | (0 << 30) | (2 << 22) | (6 << 16) | (5 << 5) | 9,
        {5: b"\xff" * 16, 6: b"\xff" * 8}, note="uaddw max")
    return C


# ---------------------------------------------------------------- 主流程
def make_case(fam, rng):
    """随机数据 + 可选标志前置；返回 (prog, xregs, vregs, flags, fpsr, tag)。"""
    w = fam["gen"](rng, "rnd")
    xregs = {i: rng.getrandbits(64) for i in range(31)}
    # 标量 FP 常用到 x 作整数源：随机中混入小整数
    if fam["name"] in ("scvtf", "ucvtf"):
        for i in range(1, 8):
            xregs[i] = rng.choice([0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF,
                                   rng.getrandbits(32), rng.getrandbits(64)])
    mode = rng.choice(["rnd", "edge", "zero", "ff"])
    vregs = [vec_data(rng, mode) for _ in range(32)]
    if fam["name"].startswith(("f", "fabs_v", "fneg_v")) and \
            fam["name"] not in ("faddp", "fmaxp", "fminp", "fmaxnmp", "fminnmp"):
        wide = 1 if rng.random() < 0.5 else 0
        vregs = [vec_fp(rng, wide, "mix") for _ in range(32)]
    flags = None
    fpsr = 0
    if fam["name"] in ("fcmp", "fccmp", "fcsel", "fcmpe"):
        flags = rng.randint(0, 15)
    if fam["name"] == "fccmp":
        fpsr = rng.choice([0, 1, 2, 4, 8, 0x10, 0x80])
    return [w], xregs, vregs, flags, fpsr, "rnd"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=150)
    ap.add_argument("--seed", type=int, default=4141)
    ap.add_argument("--filter", default="")
    ap.add_argument("--show", type=int, default=12)
    ap.add_argument("--enc-selftest", action="store_true")
    args = ap.parse_args()

    bad_enc = enc_selftest()
    if bad_enc:
        print("编码器自检失败（与 clang 基准不符）：")
        for n, w, g in bad_enc:
            print(f"  {n}: want {w} got {g}")
        return 2
    print(f"[enc-selftest] {len(REF_ENC)}/{len(REF_ENC)} 编码与 clang 基准一致")
    if args.enc_selftest:
        return 0

    global _XREGS
    _XREGS = _mk_xregs()
    rng = random.Random(args.seed)
    fams = [f for f in FAMILIES if args.filter in f["name"]]
    total = mism = both = 0
    shown = 0
    per_fam = {}
    for fam in fams:
        cases = []
        for (nm, w, v, x, fl, fpsr, note) in directed_cases():
            if nm == fam["name"]:
                cases.append(([w], x, [bytes(16)] * 32, fl, fpsr,
                              "dir:" + note, v))
        for _ in range(args.rounds):
            prog, xregs, vregs, flags, fpsr, tag = make_case(fam, rng)
            cases.append((prog, xregs, vregs, flags, fpsr, tag, {}))
        fbad = 0
        fboth = 0
        for (prog, xregs, vregs, flags, fpsr, tag, vover) in cases:
            vr = [ (vover.get(i) or vregs[i])[:16].ljust(16, b"\x00")
                   for i in range(32)]
            c, words = run_core(prog, xregs, vr, flags, fpsr)
            u = run_uc(words, xregs, vr, flags, fpsr)
            total += 1
            diff = compare(c, u, c["fregs"])
            if diff == "both-illegal":
                both += 1
                fboth += 1
                continue
            if diff:
                mism += 1
                fbad += 1
                if shown < args.show:
                    shown += 1
                    extra = ""
                    if os.environ.get("W41DUMP"):
                        rn = (prog[0] >> 5) & 31
                        rm = (prog[0] >> 16) & 31
                        rd = prog[0] & 31
                        extra = (f" rn={rn}({vr[rn].hex()})"
                                 f" rm={rm}({vr[rm].hex()})"
                                 f" rd={rd}({vr[rd].hex()})")
                        if fam["name"] == "fmadd":
                            ra = (prog[0] >> 10) & 31
                            extra += f" ra={ra}({vr[ra].hex()})"
                    print(f"[FAIL] {fam['name']} {tag} word={prog[0]:#010x} "
                          f"fl={flags if flags is not None else '-'} "
                          f"fpsr={fpsr:#x}{extra} -> {diff}")
        per_fam[fam["name"]] = (len(cases), fbad, fboth)
        if fbad:
            print(f"  {fam['name']}: {fbad}/{len(cases)} 分歧（其中双侧非法 {fboth}）")
    print(f"---- {total - mism - both}/{total} 用例与 Unicorn 一致"
          f"（另有 {both} 双侧同判非法）；{len(fams)} 族")
    worst = sorted(per_fam.items(), key=lambda kv: -kv[1][1])[:10]
    print("分歧最多族：", ", ".join(f"{k}={v[1]}/{v[0]}" for k, v in worst if v[1]) or "无")
    print("双侧非法族：", ", ".join(
        f"{k}={v[2]}" for k, v in per_fam.items() if v[2]) or "无")
    return 1 if mism else 0


if __name__ == "__main__":
    sys.exit(main())
