#!/usr/bin/env python3
"""simd_ref.py — AdvSIMD/FP 标量-向量参考执行器（TD-03）

按 ARMv8-A 架构语义独立实现 r34-r50 内核新增的 AdvSIMD 编码族，供
tools/refmodel.py 逐步差分调用。与 core/arm64.c 的实现相互独立：
本文件只依赖架构语义（已用 Unicorn/QEMU 与 clang 编码基准交叉验证），
不复用内核代码路径。

设计约束：
  * exec_insn(m, w) 返回 True 表示该字已被本模块消费（含非法编码异常）；
    返回 False 表示不属于本模块覆盖的编码族，调用方继续原有译码链。
  * 识别掩码刻意与内核的门一致（同一编码空间才能比较），但语义独立重写：
    重点纠正内核 Q=0 时「保留 Vd 高 64 位」的假设——AArch64 向量写≤64 位
    必须将高 64 位置零（已用 Unicorn 逐族验证）。
  * 非法/未建模形式抛 RefError，由 difftest 与「预期非法」用例对齐。
"""
from refmodel import RefError
import ctypes as _ct

_libm = _ct.CDLL("libm.so.6")
_libm.fma.restype = _ct.c_double
_libm.fma.argtypes = [_ct.c_double, _ct.c_double, _ct.c_double]
_libm.fmaf.restype = _ct.c_float
_libm.fmaf.argtypes = [_ct.c_float, _ct.c_float, _ct.c_float]

M64 = (1 << 64) - 1
Z16 = b"\x00" * 16


def _sext(v, bits):
    return v - (1 << bits) if (v >> (bits - 1)) & 1 else v


def _lane(buf, i, lb):
    return int.from_bytes(buf[i * lb:(i + 1) * lb], "little")


def _set_lane(buf, i, lb, val):
    buf[i * lb:(i + 1) * lb] = (val & ((1 << (8 * lb)) - 1)).to_bytes(lb, "little")


def _zeroed():
    return bytearray(Z16)


def _gpr(m, r):
    return m.x[r] if r != 31 else 0


def _base(m, r):
    return m.sp if r == 31 else m.x[r]


def _base_w(m, r, v):
    if r == 31:
        m.sp = v & M64
    else:
        m.x[r] = v & M64


# ---------------------------------------------------------------- 家族实现
def _fmov(m, w):
    rd = w & 31
    rn = (w >> 5) & 31
    sf = (w >> 31) & 1
    if (w & 0xFF3FFC00) == 0x9E270000 or (w & 0xFF3FFC00) == 0x1E270000:
        n = 8 if sf else 4
        buf = _zeroed()
        buf[:n] = (_gpr(m, rn) & ((1 << (8 * n)) - 1)).to_bytes(8, "little")[:n]
        m.fregs[rd][:] = buf
        return True
    if (w & 0xFF3FFC00) == 0x9E260000:          # D -> X
        m.x[rd] = _lane(m.fregs[(w >> 5) & 31], 0, 8)
        return True
    if (w & 0xFF3FFC00) == 0x1E260000:          # S -> W
        v = _lane(m.fregs[(w >> 5) & 31], 0, 4)
        m.x[rd] = v & 0xFFFFFFFF
        return True
    return False


def _cnt(m, w):
    if (w & 0xBFFFFC00) != 0x0E205800:
        return False
    q = (w >> 30) & 1
    rn = (w >> 5) & 31
    rd = w & 31
    src = m.fregs[rn]
    dst = _zeroed()
    n = 16 if q else 8
    for i in range(n):
        b = src[i]
        dst[i] = bin(b).count("1")
    m.fregs[rd][:] = dst
    return True


def _addv(m, w):
    if (w & 0xBF3FFC00) != 0x0E31B800:
        return False
    q = (w >> 30) & 1
    lb = 1 << ((w >> 22) & 3)
    if lb == 8:
        raise RefError("ADDV size=11 无 .2d 形式")
    rn = (w >> 5) & 31
    rd = w & 31
    nlanes = (16 if q else 8) // lb
    total = sum(_lane(m.fregs[rn], i, lb) for i in range(nlanes))
    dst = _zeroed()
    _set_lane(dst, 0, lb, total)
    m.fregs[rd][:] = dst
    return True


def _ldst_ld1_no_wb(m, w):
    """LD1/ST1 多结构（无写回）：每寄存器一个 64/128 位结构。"""
    if (w & 0xBFBF0000) != 0x0C000000:
        return False
    q = (w >> 30) & 1
    L = (w >> 22) & 1
    nib = (w >> 12) & 0xF
    nregs = {7: 1, 0xA: 2, 6: 3, 2: 4}.get(nib)
    if nregs is None:
        return False                 # 非多结构族形式，交回调用链
    rt = w & 31
    rn = (w >> 5) & 31
    per = 16 if q else 8
    base = _base(m, rn)
    for i in range(nregs):
        reg = (rt + i) & 31
        addr = (base + i * per) & M64
        if L:
            buf = _zeroed()
            data = m._rd(addr, per)
            buf[:per] = data.to_bytes(per, "little")
            m.fregs[reg][:] = buf
        else:
            m._wr(addr, per, int.from_bytes(m.fregs[reg][:per], "little"))
    return True


def _ldst_ld1_post(m, w):
    """LD1/ST1 多结构（后变址写回）。Rm=31 为立即增量，否则寄存器值。"""
    if (w & 0xBF800000) != 0x0C800000:
        return False
    q = (w >> 30) & 1
    L = (w >> 22) & 1
    nib = (w >> 12) & 0xF
    nregs = {7: 1, 0xA: 2, 6: 3, 2: 4}.get(nib)
    if nregs is None:
        return False
    rt = w & 31
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    per = 16 if q else 8
    total = nregs * per
    base = _base(m, rn)
    for i in range(nregs):
        reg = (rt + i) & 31
        addr = (base + i * per) & M64
        if L:
            buf = _zeroed()
            data = m._rd(addr, per)
            buf[:per] = data.to_bytes(per, "little")
            m.fregs[reg][:] = buf
        else:
            m._wr(addr, per, int.from_bytes(m.fregs[reg][:per], "little"))
    inc = total if rm == 31 else _gpr(m, rm)
    _base_w(m, rn, (_base(m, rn) + inc) & M64)
    return True


def _cmeq_imm0(m, w):
    if (w & 0xBF3FFC00) != 0x0E209800:
        return False
    q = (w >> 30) & 1
    lb = 1 << ((w >> 22) & 3)
    if lb == 8 and not q:            # .2d 形式仅 Q=1 合法
        raise RefError("CMEQ#0 .2d 需 Q=1")
    rn = (w >> 5) & 31
    rd = w & 31
    nlanes = (16 if q else 8) // lb
    dst = _zeroed()
    for i in range(nlanes):
        if _lane(m.fregs[rn], i, lb) == 0:
            dst[i * lb:(i + 1) * lb] = b"\xff" * lb
    m.fregs[rd][:] = dst
    return True


def _shrn(m, w):
    base = w & 0xFFC0FC00
    if base != 0x0F008400 and base != 0x4F008400:   # q=0 SHRN / q=1 SHRN2
        return False
    q = (w >> 30) & 1
    imm = (w >> 16) & 0x7F                        # immh:immb，最高置位定 esize
    if imm == 0:
        raise RefError("SHRN immh=0 非法")
    k = max(0, imm.bit_length() - 1 - 3)
    esz = 1 << (3 + k)                            # 目的 lane：8/16/32 位
    shift = 2 * esz - imm
    if esz > 32 or not (1 <= shift <= esz):
        raise RefError(f"SHRN imm={imm} esz={esz} shift={shift} 非法")
    rn = (w >> 5) & 31
    rd = w & 31
    mask = (1 << esz) - 1
    lb = esz // 8
    nlanes = 8 // lb                              # 目的 64 位内的 lane 数
    # q=0：整寄存器先清零（高 64 位置零）；q=1（SHRN2）：仅写高 64 位，
    # 低 64 位保持 Vd 原值（Unicorn/QEMU 实证，非清零）。
    dst = bytearray(m.fregs[rd]) if q else _zeroed()
    off = 8 if q else 0
    for i in range(nlanes):                       # 源为完整 16B Vn 的前 nlanes 个双宽 lane
        v = _lane(m.fregs[rn], i, 2 * lb)
        _set_lane(dst, off // lb + i, lb, (v >> shift) & mask)
    m.fregs[rd][:] = dst
    return True


def _cmeq_reg(m, w):
    if (w & 0xBF20FC00) != 0x2E208C00:
        return False
    q = (w >> 30) & 1
    lb = 1 << ((w >> 22) & 3)
    if lb == 8 and not q:            # .2d 形式仅 Q=1 合法
        raise RefError("CMEQ 寄存器版 .2d 需 Q=1")
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    rd = w & 31
    nlanes = (16 if q else 8) // lb
    dst = _zeroed()
    for i in range(nlanes):
        if _lane(m.fregs[rn], i, lb) == _lane(m.fregs[rm], i, lb):
            dst[i * lb:(i + 1) * lb] = b"\xff" * lb
    m.fregs[rd][:] = dst
    return True


def _bit(m, w):
    if (w & 0xBFE0FC00) != 0x2EA01C00:
        return False
    q = (w >> 30) & 1
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    rd = w & 31
    n = 16 if q else 8
    vn, vm, vd = m.fregs[rn], m.fregs[rm], m.fregs[rd]
    dst = _zeroed()
    for i in range(n):
        dst[i] = (vn[i] & vm[i]) | (vd[i] & (~vm[i] & 0xFF))
    m.fregs[rd][:] = dst
    return True


def _ext(m, w):
    if (w & 0xBFE08400) != 0x2E000000:
        return False
    q = (w >> 30) & 1
    index = (w >> 11) & 0xF
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    rd = w & 31
    ln = 16 if q else 8
    if index >= ln:
        raise RefError(f"EXT index={index} 对 Q={q} 未分配")
    vn, vm = m.fregs[rn], m.fregs[rm]
    concat = bytes(vn[:ln]) + bytes(vm[:ln])
    dst = _zeroed()
    for i in range(ln):
        j = i + index
        if j >= 2 * ln:
            raise RefError(f"EXT index={index} 越界")
        dst[i] = concat[j]
    m.fregs[rd][:] = dst
    return True


def _cmhs(m, w):
    if (w & 0xBF20FC00) != 0x2E203C00:
        return False
    q = (w >> 30) & 1
    lb = 1 << ((w >> 22) & 3)
    if lb == 8 and not q:            # .2d 形式仅 Q=1 合法
        raise RefError("CMHS .2d 需 Q=1")
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    rd = w & 31
    nlanes = (16 if q else 8) // lb
    dst = _zeroed()
    for i in range(nlanes):
        if _lane(m.fregs[rn], i, lb) >= _lane(m.fregs[rm], i, lb):
            dst[i * lb:(i + 1) * lb] = b"\xff" * lb
    m.fregs[rd][:] = dst
    return True


def _cmgt_zero_family(m, w):
    """CMGT/CMGE/CMLT/CMLE #0；非本族形式返回 None 交回调用链。"""
    if (w & 0x9F3FCC00) != 0x0E208800:
        return False
    u = (w >> 29) & 1
    op6 = (w >> 10) & 0x3F
    kind = -1
    if op6 == 0x22:
        kind = 1 if u else 0
    elif op6 == 0x2A and not u:
        kind = 2
    elif op6 == 0x26 and u:
        kind = 3
    if kind < 0:
        return None
    lb = 1 << ((w >> 22) & 3)
    q = (w >> 30) & 1
    if lb == 8 and not q:            # .2d 形式仅 Q=1 合法
        raise RefError("CMxx#0 .2d 需 Q=1")
    rn = (w >> 5) & 31
    rd = w & 31
    nlanes = (16 if q else 8) // lb
    dst = _zeroed()
    for i in range(nlanes):
        se = _sext(_lane(m.fregs[rn], i, lb), 8 * lb)
        hit = (se > 0) if kind == 0 else (se >= 0) if kind == 1 \
            else (se < 0) if kind == 2 else (se <= 0)
        if hit:
            dst[i * lb:(i + 1) * lb] = b"\xff" * lb
    m.fregs[rd][:] = dst
    return True


def _maxminp(m, w):
    if (w & 0x9F20F400) != 0x0E20A400:
        return False
    u = (w >> 29) & 1
    q = (w >> 30) & 1
    lb = 1 << ((w >> 22) & 3)
    op10 = (w >> 10) & 3
    if lb == 8:
        raise RefError("MAXP/MINP size=11 无 .2d 形式")
    if op10 not in (1, 3):
        raise RefError(f"MAXP/MINP op10={op10} 未分配")
    is_min = op10 == 3
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    rd = w & 31
    npairs = (16 if q else 8) // (2 * lb)
    vn, vm = m.fregs[rn], m.fregs[rm]
    dst = _zeroed()

    def val(buf, lane):
        x = _lane(buf, lane, lb)
        return x if u else _sext(x, 8 * lb)

    for i in range(npairs):
        a, b = val(vn, 2 * i), val(vn, 2 * i + 1)
        c, d = val(vm, 2 * i), val(vm, 2 * i + 1)
        if is_min:
            r1 = _lane(vn, 2 * i, lb) if a <= b else _lane(vn, 2 * i + 1, lb)
            r2 = _lane(vm, 2 * i, lb) if c <= d else _lane(vm, 2 * i + 1, lb)
        else:
            r1 = _lane(vn, 2 * i, lb) if a >= b else _lane(vn, 2 * i + 1, lb)
            r2 = _lane(vm, 2 * i, lb) if c >= d else _lane(vm, 2 * i + 1, lb)
        # 目的布局：前半 = Vn 成对结果，后半 = Vm 成对结果（非交错）
        _set_lane(dst, i, lb, r1)
        _set_lane(dst, npairs + i, lb, r2)
    m.fregs[rd][:] = dst
    return True


def _ushr_sshr(m, w):
    if (w & 0x9F80FC00) != 0x0F000400:
        return False
    q = (w >> 30) & 1
    u = (w >> 29) & 1
    imm = (w >> 16) & 0xFF                     # immh:immb
    if imm == 0:
        raise RefError("USHR/SSHR immh=0 非法")
    k = max(0, imm.bit_length() - 1 - 3)
    esz = 8 << k                               # 8/16/32/64 位
    shift = 2 * esz - imm
    if esz == 64 and not q:
        raise RefError("USHR/SSHR .1d 无此形式")
    if not (1 <= shift <= esz):
        raise RefError(f"USHR/SSHR imm={imm} shift={shift} 非法")
    rn = (w >> 5) & 31
    rd = w & 31
    lb = esz // 8
    nlanes = (16 if q else 8) // lb
    dst = _zeroed()
    for i in range(nlanes):
        a = _lane(m.fregs[rn], i, lb)
        if u:
            r = a >> shift
        else:
            r = (_sext(a, 8 * lb) >> shift) & ((1 << (8 * lb)) - 1)
        _set_lane(dst, i, lb, r)
    m.fregs[rd][:] = dst
    return True


def _bic(m, w):
    if (w & 0x9FE0FC00) != 0x0E601C00:
        return False
    q = (w >> 30) & 1
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    rd = w & 31
    n = 16 if q else 8
    dst = _zeroed()
    for i in range(n):
        dst[i] = m.fregs[rn][i] & (~m.fregs[rm][i] & 0xFF)
    m.fregs[rd][:] = dst
    return True


def _simd_ldr_str_imm12(m, w):
    if ((w >> 24) & 0x3F) != 0x3D or ((w >> 26) & 1) != 1:
        return False
    size = (w >> 30) & 3
    opc = (w >> 22) & 3
    q = (size == 0 and opc >= 2)
    per = 16 if q else (1 << size)
    rn = (w >> 5) & 31
    rt = w & 31
    off = ((w >> 10) & 0xFFF) * per
    addr = (_base(m, rn) + off) & M64
    if opc & 1:                                   # LDR
        buf = _zeroed()
        data = m._rd(addr, per)
        buf[:per] = data.to_bytes(per, "little")
        m.fregs[rt][:] = buf
    else:                                          # STR
        m._wr(addr, per, int.from_bytes(m.fregs[rt][:per], "little"))
    return True


def _simd_ldur_stur(m, w):
    if ((w >> 24) & 0x3F) != 0x3C or ((w >> 26) & 1) != 1:
        return False
    size = (w >> 30) & 3
    opc = (w >> 22) & 3
    q = (size == 0 and opc >= 2)
    per = 16 if q else (1 << size)
    rn = (w >> 5) & 31
    rt = w & 31
    mode = (w >> 10) & 3
    base = _base(m, rn)
    wb = None
    if (w >> 21) & 1:
        rm = (w >> 16) & 31
        opt = (w >> 13) & 7
        sh = (w >> 12) & 1
        # Q 形式（size=0、opc>=2）访问宽度 16B → 缩放指数 4；其余即 size
        amt = (4 if q else size) if sh else 0
        rv = _gpr(m, rm)
        if opt == 3:            # LSL / UXTX（64 位左移）
            off = (rv << amt) & M64
        elif opt == 2:          # UXTW
            off = ((rv & 0xFFFFFFFF) << amt) & M64
        elif opt == 6:          # SXTW
            off = ((_sext(rv & 0xFFFFFFFF, 32) & M64) << amt) & M64
        elif opt == 7:          # SXTX
            off = (rv << amt) & M64
        else:
            raise RefError(f"SIMD regoff opt={opt} 非法")
        addr = (base + off) & M64
    else:
        imm9 = _sext((w >> 12) & 0x1FF, 9)
        if mode in (0, 3):      # unscaled / pre-index
            addr = (base + imm9) & M64
            if mode == 3:
                wb = addr
        elif mode == 1:         # post-index
            addr = base
            wb = (base + imm9) & M64
        else:
            raise RefError("SIMD imm9 mode=2 非法")
    if opc & 1:
        buf = _zeroed()
        data = m._rd(addr, per)
        buf[:per] = data.to_bytes(per, "little")
        m.fregs[rt][:] = buf
    else:
        m._wr(addr, per, int.from_bytes(m.fregs[rt][:per], "little"))
    if wb is not None:
        _base_w(m, rn, wb)
    return True


def _clmul64(a, b):
    """GF(2) 进位无关乘（bit i = x^i 系数），返回 128 位。"""
    lo = hi = 0
    while a:
        i = (a & -a).bit_length() - 1
        a &= a - 1
        lo ^= b << i
        hi ^= 0 if i == 0 else b >> (64 - i)
    return lo | (hi << 64)


def _poly8(x, y):
    p = 0
    for b in range(8):
        if (y >> b) & 1:
            p ^= x << b
    return p & 0xFFFF


# ---------------- 波27：ARMv8 加密扩展（AES/SHA1/SHA256） ----------------
# 语义基准：QEMU target/arm/tcg/crypto_helper.c（CRYPTO_STATE.words[] 小端
# lane 序；ARCH 语义经 FIPS-197 / FIPS-180 组合 KAT 复核）。编码基准：
# clang -march=armv8-a+crypto（build/w27/enc*.S，掩码由寄存器全组合扫描拟合）。

AES_SBOX = bytes([
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
])
AES_INV_SBOX = bytearray(256)
for _i, _v in enumerate(AES_SBOX):
    AES_INV_SBOX[_v] = _i


def _aes_xtime(a):
    return ((a << 1) ^ 0x1B) & 0xFF if a & 0x80 else (a << 1)


def _aes_mul(a, b):
    p = 0
    while b:
        if b & 1:
            p ^= a
        a = _aes_xtime(a)
        b >>= 1
    return p


def _aes_shift_rows(s):
    """in-place：out[4c+r]=in[4*((c+r)&3)+r]（FIPS-197 状态字节序）。"""
    t = bytes(s)
    for r in range(4):
        for c in range(4):
            s[4 * c + r] = t[4 * ((c + r) & 3) + r]


def _aes_inv_shift_rows(s):
    t = bytes(s)
    for r in range(4):
        for c in range(4):
            s[4 * c + r] = t[4 * ((c - r) & 3) + r]


def _aes_mix_columns(s):
    for c in range(4):
        a = s[4 * c:4 * c + 4]
        x = [a[0] ^ a[1] ^ a[2] ^ a[3]]
        s[4*c+0] = a[0] ^ x[0] ^ _aes_xtime(a[0] ^ a[1])
        s[4*c+1] = a[1] ^ x[0] ^ _aes_xtime(a[1] ^ a[2])
        s[4*c+2] = a[2] ^ x[0] ^ _aes_xtime(a[2] ^ a[3])
        s[4*c+3] = a[3] ^ x[0] ^ _aes_xtime(a[3] ^ a[0])


def _aes_inv_mix_columns(s):
    for c in range(4):
        a = list(s[4 * c:4 * c + 4])
        s[4*c+0] = _aes_mul(a[0],14) ^ _aes_mul(a[1],11) ^ _aes_mul(a[2],13) ^ _aes_mul(a[3],9)
        s[4*c+1] = _aes_mul(a[0],9)  ^ _aes_mul(a[1],14) ^ _aes_mul(a[2],11) ^ _aes_mul(a[3],13)
        s[4*c+2] = _aes_mul(a[0],13) ^ _aes_mul(a[1],9)  ^ _aes_mul(a[2],14) ^ _aes_mul(a[3],11)
        s[4*c+3] = _aes_mul(a[0],11) ^ _aes_mul(a[1],13) ^ _aes_mul(a[2],9)  ^ _aes_mul(a[3],14)


def _rol32(v, n):
    v &= 0xFFFFFFFF
    return ((v << n) | (v >> (32 - n))) & 0xFFFFFFFF


def _ror32(v, n):
    v &= 0xFFFFFFFF
    return ((v >> n) | (v << (32 - n))) & 0xFFFFFFFF


def _cho(x, y, z):
    return (x & (y ^ z)) ^ z


def _par(x, y, z):
    return x ^ y ^ z


def _maj(x, y, z):
    return (x & y) | ((x | y) & z)


def _words(buf):
    return [int.from_bytes(buf[i * 4:i * 4 + 4], "little") for i in range(4)]


def _pack_words(ws):
    out = bytearray(16)
    for i, w in enumerate(ws):
        out[i * 4:i * 4 + 4] = (w & 0xFFFFFFFF).to_bytes(4, "little")
    return out


def _sha1_3reg(m, dwords, nword, mwords, fn):
    """SHA1C/P/M 共用四轮；Vn.S[0] 为读改写副作用（QEMU crypto_sha1_3reg）。"""
    d = list(dwords)
    n0 = nword
    for i in range(4):
        t = fn(d[1], d[2], d[3])
        t = (t + _rol32(d[0], 5) + n0 + mwords[i]) & 0xFFFFFFFF
        n0 = d[3]
        d[3] = d[2]
        d[2] = _ror32(d[1], 2)
        d[1] = d[0]
        d[0] = t
    return _pack_words(d), n0


def _crypto(m, w):
    """波27：AES/SHA1/SHA256 三族。掩码与 core/neon_decode 一致。"""
    name = None
    if (w & 0xFFFFFC00) == 0x4E284800:
        name = "aese"
    elif (w & 0xFFFFFC00) == 0x4E285800:
        name = "aesd"
    elif (w & 0xFFFFFC00) == 0x4E286800:
        name = "aesmc"
    elif (w & 0xFFFFFC00) == 0x4E287800:
        name = "aesimc"
    elif (w & 0xFFE0FC00) == 0x5E000000:
        name = "sha1c"
    elif (w & 0xFFE0FC00) == 0x5E001000:
        name = "sha1p"
    elif (w & 0xFFE0FC00) == 0x5E002000:
        name = "sha1m"
    elif (w & 0xFFE0FC00) == 0x5E003000:
        name = "sha1su0"
    elif (w & 0xFFE0FC00) == 0x5E004000:
        name = "sha256h"
    elif (w & 0xFFE0FC00) == 0x5E005000:
        name = "sha256h2"
    elif (w & 0xFFE0FC00) == 0x5E006000:
        name = "sha256su1"
    elif (w & 0xFFFFFC00) == 0x5E280800:
        name = "sha1h"
    elif (w & 0xFFFFFC00) == 0x5E281800:
        name = "sha1su1"
    elif (w & 0xFFFFFC00) == 0x5E282800:
        name = "sha256su0"
    if name is None:
        return False
    rd = w & 31
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    d = m.fregs[rd]
    if name == "aese" or name == "aesd":
        n = m.fregs[rn]
        for i in range(16):
            d[i] ^= n[i]
        box = AES_INV_SBOX if name == "aesd" else AES_SBOX
        for i in range(16):
            d[i] = box[d[i]]
        if name == "aesd":
            _aes_inv_shift_rows(d)
        else:
            _aes_shift_rows(d)
    elif name == "aesmc":
        tmp = bytearray(m.fregs[rn])
        _aes_mix_columns(tmp)
        d[:] = tmp
    elif name == "aesimc":
        tmp = bytearray(m.fregs[rn])
        _aes_inv_mix_columns(tmp)
        d[:] = tmp
    elif name in ("sha1c", "sha1p", "sha1m"):
        fn = {"sha1c": _cho, "sha1p": _par, "sha1m": _maj}[name]
        dw, n0 = _sha1_3reg(m, _words(d), _words(m.fregs[rn])[0],
                             _words(m.fregs[rm]), fn)
        d[:] = dw
    elif name == "sha1h":
        mw = _words(m.fregs[rn])
        d[:] = _pack_words([_ror32(mw[0], 2), 0, 0, 0])
    elif name == "sha1su0":
        dw = _words(d)
        nw = _words(m.fregs[rn])
        mw = _words(m.fregs[rm])
        o0 = dw[0] ^ dw[2] ^ mw[0]
        o1 = dw[1] ^ dw[3] ^ mw[1]
        o2 = dw[2] ^ nw[0] ^ mw[2]
        o3 = dw[3] ^ nw[1] ^ mw[3]
        d[:] = _pack_words([o0, o1, o2, o3])
    elif name == "sha1su1":
        dw = _words(d)
        mw = _words(m.fregs[rn])
        dw[0] = _rol32(dw[0] ^ mw[1], 1)
        dw[1] = _rol32(dw[1] ^ mw[2], 1)
        dw[2] = _rol32(dw[2] ^ mw[3], 1)
        dw[3] = _rol32(dw[3] ^ dw[0], 1)
        d[:] = _pack_words(dw)
    elif name == "sha256h":
        dw = _words(d)
        nw = _words(m.fregs[rn])
        mw = _words(m.fregs[rm])
        S1 = lambda x: _ror32(x,6) ^ _ror32(x,11) ^ _ror32(x,25)
        S0 = lambda x: _ror32(x,2) ^ _ror32(x,13) ^ _ror32(x,22)
        for i in range(4):
            t = (_cho(nw[0], nw[1], nw[2]) + nw[3] + S1(nw[0]) + mw[i]) & 0xFFFFFFFF
            nw[3] = nw[2]; nw[2] = nw[1]; nw[1] = nw[0]; nw[0] = (dw[3] + t) & 0xFFFFFFFF
            t = (t + _maj(dw[0], dw[1], dw[2]) + S0(dw[0])) & 0xFFFFFFFF
            dw[3] = dw[2]; dw[2] = dw[1]; dw[1] = dw[0]; dw[0] = t
        d[:] = _pack_words(dw)
    elif name == "sha256h2":
        dw = _words(d)
        nw = _words(m.fregs[rn])
        mw = _words(m.fregs[rm])
        S1 = lambda x: _ror32(x,6) ^ _ror32(x,11) ^ _ror32(x,25)
        for i in range(4):
            t = (_cho(dw[0], dw[1], dw[2]) + dw[3] + S1(dw[0]) + mw[i]) & 0xFFFFFFFF
            dw[3] = dw[2]; dw[2] = dw[1]; dw[1] = dw[0]
            dw[0] = (nw[3 - i] + t) & 0xFFFFFFFF
        d[:] = _pack_words(dw)
    elif name == "sha256su0":
        dw = _words(d)
        mw = _words(m.fregs[rn])
        s0 = lambda x: _ror32(x,7) ^ _ror32(x,18) ^ (x >> 3)
        dw[0] = (dw[0] + s0(dw[1])) & 0xFFFFFFFF
        dw[1] = (dw[1] + s0(dw[2])) & 0xFFFFFFFF
        dw[2] = (dw[2] + s0(dw[3])) & 0xFFFFFFFF
        dw[3] = (dw[3] + s0(mw[0])) & 0xFFFFFFFF
        d[:] = _pack_words(dw)
    elif name == "sha256su1":
        dw = _words(d)
        nw = _words(m.fregs[rn])
        mw = _words(m.fregs[rm])
        s1 = lambda x: _ror32(x,17) ^ _ror32(x,19) ^ (x >> 10)
        dw[0] = (dw[0] + s1(mw[2]) + nw[1]) & 0xFFFFFFFF
        dw[1] = (dw[1] + s1(mw[3]) + nw[2]) & 0xFFFFFFFF
        dw[2] = (dw[2] + s1(dw[0]) + nw[3]) & 0xFFFFFFFF
        dw[3] = (dw[3] + s1(dw[1]) + mw[0]) & 0xFFFFFFFF
        d[:] = _pack_words(dw)
    return True


def _movg(m, w):
    """波27 推进：MOV/FMOV（general）向量 lane ↔ GPR。掩码与 core/neon_decode 一致。"""
    kind = None
    if (w & 0xFFE0FC00) == 0x4E001C00:
        kind = 0                       # W/Xn -> Vd.lane
    elif (w & 0xFFE0FC00) == 0x0E003C00:
        kind = 1                       # Vn.lane -> Wd
    elif (w & 0xFFFFFC00) == 0x9EAF0000:
        kind = 2                       # Xn -> Vd.D[1]
    elif (w & 0xFFFFFC00) == 0x9EAE0000:
        kind = 3                       # Vn.D[1] -> Xd
    elif (w & 0xFFE0FC00) == 0x5E000400:
        kind = 4                       # Vn.lane -> 标量 FP 寄存器
    if kind is None:
        return False
    rn = (w >> 5) & 31
    rd = w & 31
    if kind >= 2:
        if kind == 2:
            v = m.x[rn] if rn != 31 else 0
            m.fregs[rd][8:16] = v.to_bytes(8, "little")
        else:
            v = int.from_bytes(m.fregs[rn][8:16], "little")
            if rd != 31:
                m.x[rd] = v
        return True
    imm5 = (w >> 16) & 31
    if imm5 in (0, 16):
        raise RefError("保留 imm5")
    k = (imm5 & -imm5).bit_length() - 1
    if k > 3:
        raise RefError("保留 imm5（sz>8）")
    sz = 1 << k
    di = (imm5 >> (k + 1)) & (16 // sz - 1)
    if kind == 0:
        v = m.x[rn] if rn != 31 else 0
        m.fregs[rd][di * sz:di * sz + sz] = (v & ((1 << (8 * sz)) - 1)).to_bytes(sz, "little")
    elif kind == 1:
        v = int.from_bytes(m.fregs[rn][di * sz:di * sz + sz], "little")
        if rd != 31:
            m.x[rd] = v
    else:
        m.fregs[rd][0:sz] = m.fregs[rn][di * sz:di * sz + sz]
    return True


def _pmull(m, w):
    """波21：PMULL/PMULL2（vector）两族。掩码与 core/neon_decode 一致：
    A) size=00 .8H <-.8B：逐字节 GF(2) 多项式乘（VMULL.P8 语义）；
    B) size=11 .1Q <-.1D：64×64 长乘（clmul64）。奇数 Q 取源高 8B/64b。"""
    kind = None
    if (w & 0xFFE0FC00) == 0x0E20E000:
        kind = 0
    elif (w & 0xFFE0FC00) == 0x4E20E000:
        kind = 1
    elif (w & 0xFFE0FC00) == 0x0EE0E000:
        kind = 2
    elif (w & 0xFFE0FC00) == 0x4EE0E000:
        kind = 3
    if kind is None:
        return False
    hi = kind & 1
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    rd = w & 31
    out = bytearray(16)
    if kind < 2:
        for k in range(8):
            x = m.fregs[rn][hi * 8 + k]
            y = m.fregs[rm][hi * 8 + k]
            out[2 * k:2 * k + 2] = _poly8(x, y).to_bytes(2, "little")
    else:
        a = int.from_bytes(m.fregs[rn][hi * 8:hi * 8 + 8], "little")
        b = int.from_bytes(m.fregs[rm][hi * 8:hi * 8 + 8], "little")
        out[:] = _clmul64(a, b).to_bytes(16, "little")
    m.fregs[rd][:] = out
    return True


_FAMILY = [
    _fmov, _cnt, _addv, _ldst_ld1_no_wb, _ldst_ld1_post,
    _cmeq_imm0, _shrn, _cmeq_reg, _bit, _ext, _cmhs,
    _cmgt_zero_family, _maxminp, _ushr_sshr, _bic,
    _simd_ldr_str_imm12, _simd_ldur_stur, _pmull, _crypto, _movg,
]


def exec_insn(m, w):
    """True=已消费；False=不属于本模块。族内非法编码抛 RefError。

    波7a 三族优先：core 的 wave7a_exec 在既有分派之前接管同编码空间，
    参考模型需保持同一优先级（否则 MOVI 会被 SHRN/USHR 门误吞）。"""
    for fn in (_scalar_fp, _movi, _fvec):
        r = fn(m, w)
        if r:
            return True
        if r is None:
            continue
    for fn in _FAMILY:
        r = fn(m, w)
        if r:
            return True
        if r is None:            # 族匹配但形式落入其它门：继续后续族
            continue
    return False


# ---------------------------------------------------------------- 第二步扩展
def _dup(m, w):
    if ((w >> 21) & 0x7FF) not in (0x270, 0x070) or ((w >> 26) & 1) != 1:
        return False
    q = (w >> 30) & 1
    imm5 = (w >> 16) & 0x1F
    opc = (w >> 10) & 0x3F
    if opc not in (1, 3):
        return False
    p = -1
    for i in range(5):
        if imm5 & (1 << i):
            p = i
            break
    if p < 0:
        raise RefError("DUP imm5=0 非法")
    esize = 1 << (p + 3)                    # 8/16/32/64
    idx = imm5 >> (p + 1)
    rn = (w >> 5) & 31
    rd = w & 31
    nlanes = (16 if q else 8) // (esize // 8)
    tmp = bytearray(esize // 8)
    if opc == 3:                            # scalar：通用寄存器低位
        tmp[:] = (_gpr(m, rn) & ((1 << esize) - 1)).to_bytes(8, "little")[:esize // 8]
    else:                                   # element：Vn 第 idx 通道
        off = idx * (esize // 8)
        tmp[:] = m.fregs[rn][off:off + esize // 8]
    dst = _zeroed()
    for i in range(nlanes):
        dst[i * (esize // 8):(i + 1) * (esize // 8)] = tmp
    m.fregs[rd][:] = dst
    return True


def _tbl(m, w):
    if (w & 0xBFE08C00) != 0x0E000000:
        return False
    q = (w >> 30) & 1
    n = (w >> 13) & 3                           # 表长 = n+1
    tbx = (w >> 12) & 1
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    rd = w & 31
    nbytes = 16 if q else 8
    tab = b"".join(bytes(m.fregs[(rn + i) & 31]) for i in range(n + 1))
    vd = m.fregs[rd]
    dst = _zeroed()
    for i in range(nbytes):
        ix = m.fregs[rm][i]
        if ix < len(tab):
            dst[i] = tab[ix]
        elif tbx:
            dst[i] = vd[i]
    m.fregs[rd][:] = dst
    return True


def _sshl_ushl(m, w):
    if (w & 0x9F20FC00) != 0x0E204400:
        return False
    q = (w >> 30) & 1
    u = (w >> 29) & 1
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    rd = w & 31
    lb = 1 << ((w >> 22) & 3)
    if lb == 8 and not q:                         # .2d 形式仅 Q=1 合法
        raise RefError("SSHL/USHL .1d 需 Q=1")
    n = (16 if q else 8) // lb
    mask = (1 << (8 * lb)) - 1
    dst = _zeroed()
    for i in range(n):
        # 移位量取 Vm 对应元素的最低有效字节（ARM 变量移位约定），有符号解释
        s = _sext(m.fregs[rm][i * lb], 8)
        a = _lane(m.fregs[rn], i, lb)
        if s >= 0:
            r = (a << s) & mask if s < 8 * lb else 0
        elif -s < 8 * lb:
            r = ((a >> -s) if u else (_sext(a, 8 * lb) >> -s)) & mask
        else:
            r = mask if (not u and (a >> (8 * lb - 1)) & 1) else 0
        _set_lane(dst, i, lb, r)
    m.fregs[rd][:] = dst
    return True


def _sshll_ushll(m, w):
    """波19：SSHLL/SSHLL2/USHLL/USHLL2（long shift left）。

    编码 0 Q U 01111 00 immh:immb 010001 Rn Rd（gate 同 core/neon_decode）。
    esz 由 immh=bits[22:19] 最高置位定，shift = UInt(immh:immb) - esz；
    Q=b30 取 Vn 高 64 位（“2” 后缀），U=b29 选无符号/有符号。目的元素宽度
    2*esz，共 8/esz 个 lane，整 128 位写回（Q 仅选源半区）。
    immh=0 的编码归 MOVI/MVNI（优先族），此处明确让路。"""
    if (w & 0x9FC0FC00) != 0x0F00A400:
        return False
    if ((w >> 19) & 0xF) == 0:
        return False
    q = (w >> 30) & 1
    u = (w >> 29) & 1
    rn = (w >> 5) & 31
    rd = w & 31
    imm = (w >> 16) & 0x7F
    hb = imm.bit_length() - 1
    k = hb - 3 if hb >= 3 else 0
    eszb = 8 << k                       # 源元素位宽 8 / 16 / 32 bit
    esz = eszb // 8                     # 源元素字节数 1 / 2 / 4
    shift = imm - eszb
    if shift < 0 or shift >= eszb:
        raise RefError(f"SSHLL/USHLL imm={imm} 非法")
    dlb = esz * 2                       # 目的元素字节数 2/4/8
    nlanes = 16 // dlb                  # 8 / 4 / 2
    dst = bytearray(Z16)
    mask = (1 << (dlb * 8)) - 1
    for i in range(nlanes):
        off = (8 if q else 0) + i * esz
        src = int.from_bytes(m.fregs[rn][off:off + esz], "little")
        if u:
            r = src << shift
        else:
            r = _sext(src, eszb) << shift
        dst[i * dlb:(i + 1) * dlb] = (r & mask).to_bytes(dlb, "little")
    m.fregs[rd][:] = dst
    return True


def _ld1r(m, w):
    """波19：LD1R/LD2R/LD3R/LD4R（load and replicate）。

    编码 0 Q 0 01101 wb 1 nstruct(2) Rm/31 size 11 0 Rn Rt；nstruct=1+bit21
    +2*bit13，esz=1<<size。bit23=1 后变址：Rm=31 用 nstruct*esz 立即数，
    否则加 X[Rm]；无写回时 Rm 域必须为 0。Q=0 只填低 8B 且高 64 位清零。"""
    if (w & 0xBF40D000) != 0x0D40C000:
        return False
    q = (w >> 30) & 1
    wb = (w >> 23) & 1
    rm = (w >> 16) & 0x1F
    nstruct = 1 + ((w >> 21) & 1) + 2 * ((w >> 13) & 1)
    esz = 1 << ((w >> 10) & 3)
    if not wb and rm != 0:
        raise RefError(f"LD*R 无写回但 Rm={rm}")
    rn = (w >> 5) & 31
    rt = w & 31
    base = _base(m, rn)
    nbytes = 16 if q else 8
    nlanes = nbytes // esz
    for s in range(nstruct):
        addr = (base + s * esz) & M64
        val = m._rd(addr, esz)
        vec = bytearray(Z16)
        raw = val.to_bytes(esz, "little")
        for l in range(nlanes):
            vec[l * esz:(l + 1) * esz] = raw
        reg = (rt + s) & 31
        m.fregs[reg][:] = vec[:nbytes] + Z16[nbytes:]
    if wb:
        inc = nstruct * esz if rm == 31 else _gpr(m, rm)
        _base_w(m, rn, (base + inc) & M64)
    return True


def _zip(m, w):
    is2 = None
    if (w & 0xBF20FC00) == 0x0E003800:
        is2 = False
    elif (w & 0xBF20FC00) == 0x0E007800:
        is2 = True
    if is2 is None:
        return False
    q = (w >> 30) & 1
    lb = 1 << ((w >> 22) & 3)
    if lb == 8 and not q:                         # .2d 形式仅 Q=1 合法
        raise RefError("ZIP .1d 需 Q=1")
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    rd = w & 31
    elems = (16 if q else 8) // lb
    half = elems // 2
    vn, vm = m.fregs[rn], m.fregs[rm]
    dst = _zeroed()
    for e in range(half):
        src = e + (half if is2 else 0)
        _set_lane(dst, 2 * e, lb, _lane(vn, src, lb))
        _set_lane(dst, 2 * e + 1, lb, _lane(vm, src, lb))
    m.fregs[rd][:] = dst
    return True


def _rev(m, w):
    """REV16/REV32/REV64（vector）。

    编码组：bit31=0、bits28:24=01110、bit21=1、bits20:16=00000、
    bits15:10=000110（REV16）或 000010（REV32/64）；bit29(U) 与 size(b23:22)
    决定具体形式：REV16 仅 U=0/size=00；REV32 U=1、size<=01；
    REV64 U=0、size<=10。语义：在 block=kind/8 字节内反转 nelem=block/esz
    个 esz 位元素（size 即源元素宽度）：REV16 恒 2 字节块内交换；REV32
    size=00 逐字节反转 4 字节、size=01 交换半字；REV64 size=00/01/10
    分别在 8 字节内反转 8B/4H/2S 元素。
    """
    if (w >> 31) & 1 or ((w >> 24) & 0x1F) != 0x0E:
        return False
    if ((w >> 21) & 1) != 1 or ((w >> 16) & 0x1F) != 0:
        return False
    q = (w >> 30) & 1
    u = (w >> 29) & 1
    op = (w >> 10) & 0x3F
    size = (w >> 22) & 3
    if op == 0x06:                              # REV16
        if u or size != 0:
            raise RefError("REV16 仅 U=0/size=00（.8b/.16b）")
        block, esz = 2, 1
    elif op == 0x02 and u:                      # REV32
        if size > 1:
            raise RefError("REV32 无 size>=10 形式")
        block, esz = 4, (1 if size == 0 else 2)
    elif op == 0x02:                            # REV64
        if size > 2:
            raise RefError("REV64 无 size=11 形式")
        block, esz = 8, 1 << size
    else:
        return False
    rn = (w >> 5) & 31
    rd = w & 31
    n = 16 if q else 8
    src = m.fregs[rn]
    dst = _zeroed()
    nelem = block // esz
    for blk in range(0, n, block):
        chunk = src[blk:blk + block]
        tmp = bytearray(block)
        for e in range(nelem):
            tmp[(nelem - 1 - e) * esz:(nelem - e) * esz] = \
                chunk[e * esz:(e + 1) * esz]
        dst[blk:blk + block] = tmp
    m.fregs[rd][:] = dst
    return True


def _addsubmul(m, w):
    op = None
    if (w & 0x9F20FC00) == 0x0E208400:
        op = "sub" if (w >> 29) & 1 else "add"
    elif (w & 0x9F20FC00) == 0x0E209C00:
        op = "mul"
    elif (w & 0x9F20FC00) == 0x0E209400:
        op = "mls" if (w >> 29) & 1 else "mla"
    if op is None:
        return False
    q = (w >> 30) & 1
    lb = 1 << ((w >> 22) & 3)
    if lb == 8 and (op in ("mul", "mla", "mls") or not q):
        raise RefError(".1d 无 ADD/SUB/MUL/MLA/MLS 形式（.2d 仅 Q=1）")
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    rd = w & 31
    nlanes = (16 if q else 8) // lb
    mask = (1 << (8 * lb)) - 1
    dst = _zeroed()
    for i in range(nlanes):
        a = _lane(m.fregs[rn], i, lb)
        b = _lane(m.fregs[rm], i, lb)
        if op == "add":
            r = a + b
        elif op == "sub":
            r = a - b
        elif op == "mul":
            r = a * b
        else:
            acc = _lane(m.fregs[rd], i, lb)
            p = a * b
            r = acc + p if op == "mla" else acc - p
        _set_lane(dst, i, lb, r & mask)
    m.fregs[rd][:] = dst
    return True


_FAMILY += [_dup, _tbl, _sshl_ushl, _sshll_ushll, _zip, _rev, _addsubmul]
_FAMILY += [_ld1r]

# ================================================================ 波26：加宽/比较族
# 与 core/arm64.c 的 neon_widen_add_one/neon_cmhi_one/neon_uqsub_one/
# neon_cmtst_one/neon_vneg_one/neon_ldst_multi_one 独立重写；编码门一致，
# 语义经 tools/fpvec_diff.py（Unicorn 2.x 金标准）逐例对拍。


def _widen_add(m, w):
    """UADDW/UADDW2：Vd.<2T> = Vn.<2T> + Vm.<T>（零扩展）。"""
    if (w & 0xBF20FC00) != 0x2E201000:
        return False
    q = (w >> 30) & 1
    size = (w >> 22) & 3
    if size == 3:
        raise RefError("UADDW size=11 无形式")
    rd = w & 31
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    wb = 2 << size
    nb = wb // 2
    dlanes = 16 // wb                 # 目的 lane 数 8/4/2，占满 128 位
    off = 8 if q else 0               # Q=“2”：Vm 取高 8 字节
    dst = _zeroed()
    for i in range(dlanes):
        a = int.from_bytes(m.fregs[rn][i * wb:i * wb + wb], "little")
        b = int.from_bytes(m.fregs[rm][off + i * nb:off + i * nb + nb], "little")
        r = (a + b) & ((1 << (8 * wb)) - 1)
        dst[i * wb:(i + 1) * wb] = r.to_bytes(wb, "little")
    m.fregs[rd][:] = dst
    return True


def _cmhi(m, w):
    """CMHI：逐 lane 无符号大于比较。"""
    if (w & 0xBF20FC00) != 0x2E203400:
        return False
    q = (w >> 30) & 1
    lb = 1 << ((w >> 22) & 3)
    if lb == 8 and not q:
        raise RefError("CMHI .1d 需 Q=1")
    rd = w & 31
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    nlanes = (16 if q else 8) // lb
    dst = _zeroed()
    for i in range(nlanes):
        if _lane(m.fregs[rn], i, lb) > _lane(m.fregs[rm], i, lb):
            dst[i * lb:(i + 1) * lb] = b"\xff" * lb
    m.fregs[rd][:] = dst
    return True


def _uqsub(m, w):
    """UQSUB：逐 lane 无符号饱和减（下溢钳 0）。"""
    if (w & 0xBF20FC00) != 0x2E202C00:
        return False
    q = (w >> 30) & 1
    lb = 1 << ((w >> 22) & 3)
    if lb == 8 and not q:
        raise RefError("UQSUB .1d 需 Q=1")
    rd = w & 31
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    nlanes = (16 if q else 8) // lb
    dst = _zeroed()
    qc = False
    for i in range(nlanes):
        d = _lane(m.fregs[rn], i, lb) - _lane(m.fregs[rm], i, lb)
        if d < 0:
            qc = True
            d = 0
        _set_lane(dst, i, lb, d)
    m.fregs[rd][:] = dst
    if qc:
        _fpsr(m, FP_QC)
    return True


def _cmtst(m, w):
    """CMTST：逐 lane (Vn & Vm) != 0 则全 1。"""
    if (w & 0xBF20FC00) != 0x0E208C00:
        return False
    q = (w >> 30) & 1
    lb = 1 << ((w >> 22) & 3)
    if lb == 8 and not q:
        raise RefError("CMTST .1d 需 Q=1")
    rd = w & 31
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    nlanes = (16 if q else 8) // lb
    dst = _zeroed()
    for i in range(nlanes):
        if _lane(m.fregs[rn], i, lb) & _lane(m.fregs[rm], i, lb):
            dst[i * lb:(i + 1) * lb] = b"\xff" * lb
    m.fregs[rd][:] = dst
    return True


def _vneg(m, w):
    """NEG（向量整数）：逐 lane 二进制补码取负。"""
    if (w & 0xBF20FC00) != 0x2E20B800:
        return False
    q = (w >> 30) & 1
    lb = 1 << ((w >> 22) & 3)
    if lb == 8 and not q:
        raise RefError("NEG .1d 需 Q=1")
    rd = w & 31
    rn = (w >> 5) & 31
    nlanes = (16 if q else 8) // lb
    dst = _zeroed()
    for i in range(nlanes):
        _set_lane(dst, i, lb, (-_lane(m.fregs[rn], i, lb)) & ((1 << (8 * lb)) - 1))
    m.fregs[rd][:] = dst
    return True


def _ldst_multi(m, w):
    """LD2/LD3/LD4/ST2/ST3/ST4 多结构交错（nib 8/4/0）。"""
    if (w & 0xBFBF0000) != 0x0C000000 and (w & 0xBF800000) != 0x0C800000:
        return False
    nib = (w >> 12) & 0xF
    if nib not in (0, 4, 8):
        return False
    q = (w >> 30) & 1
    L = (w >> 22) & 1
    nstruct = {8: 2, 4: 3, 0: 4}[nib]
    esz = 1 << ((w >> 10) & 3)
    nlanes = (16 if q else 8) // esz
    rt = w & 31
    rn = (w >> 5) & 31
    base = _base(m, rn)
    rm = (w >> 16) & 31
    wb = (w >> 23) & 1
    # 波34：无后变址形式要求 Rm=0；后变址 bit23=1，Rm=31 为立即数增量。
    if not wb and rm != 0:
        raise RefError("LD234 无后变址时 Rm 必须为 0")
    if L:
        for s in range(nstruct):
            m.fregs[(rt + s) & 31][:] = _zeroed()
    for i in range(nlanes):
        for s in range(nstruct):
            reg = (rt + s) & 31
            addr = (base + (i * nstruct + s) * esz) & M64
            if L:
                v = m._rd(addr, esz)
                m.fregs[reg][i * esz:(i + 1) * esz] = v.to_bytes(esz, "little")
            else:
                v = int.from_bytes(m.fregs[reg][i * esz:(i + 1) * esz], "little")
                m._wr(addr, esz, v)
    if wb:
        inc = nstruct * (16 if q else 8) if rm == 31 else _gpr(m, rm)
        _base_w(m, rn, base + inc)
    return True


_FAMILY += [_widen_add, _cmhi, _uqsub, _cmtst, _vneg, _ldst_multi]


def _ldadd(m, w):
    """LDADD/LDADDA/LDADDL/LDADDAL（LSE 原子加，opc=0）。

    与 core/arm64.c 的 DISP_62 新增块同门：size 111000 A L 1 opc Rn Rt。
    单核语义：旧值回写 Rt，内存加上 Rs（模 2^size）。"""
    if ((w >> 24) & 0x3F) != 0x38 or not (w & 0x00200000) or (w >> 10) & 0x3F:
        return False
    sz = (w >> 30) & 3
    if sz < 2:
        raise RefError("LDADD 仅 32/64 位形式")
    nbytes = 1 << sz
    rs = (w >> 16) & 31
    rt = w & 31
    rn = (w >> 5) & 31
    addr = (_base(m, rn)) & M64
    old = m._rd(addr, nbytes)
    m._wr(addr, nbytes, (old + _gpr(m, rs)) & ((1 << (8 * nbytes)) - 1))
    if rt != 31:
        m.x[rt] = old & M64
    return True


_FAMILY += [_ldadd]

# ================================================================ 波7a：标量 FP / 关键 NEON
# 与 core/arm64.c 的共享语义层独立重写，用于 difftest oracle；编码门与内核
# wave7a_decode/neon_decode 对齐。已用 tools/fpvec_diff.py（Unicorn 金标准）
# 对同编码逐例交叉验证。限制：FPCR 非默认舍入模式下的舍入差异不保证，
# 随机用例只使用默认 RMODE。
import math
import struct

FP_IOC = 0x01
FP_DZC = 0x02
FP_OFC = 0x04
FP_UFC = 0x08
FP_IXC = 0x10
FP_IDC = 0x80
FP_QC = 0x08000000          # 饱和进位（UQSUB 等，波26）
FP_FTZ = 0x01000000

NAN32 = 0x7FC00000
NAN64 = 0x7FF8000000000000
MAX32 = 0x7F7FFFFF          # 正规最大
MIN_SUB32 = 0x00000001       # 最小次正规
MAX64_HI = 0x7FEFFFFFFFFFFFFF


from fractions import Fraction as _Frac


def _frac_of_bits(u, wide):
    """FP 位型 → 精确有理数。"""
    if wide:
        sign = -1 if (u >> 63) & 1 else 1
        exp = (u >> 52) & 0x7FF
        man = u & ((1 << 52) - 1)
        if exp == 0:
            return _Frac(sign * man, 1 << 1074)
        sh = exp - 1023 - 52
        m = (1 << 52) | man
    else:
        sign = -1 if (u >> 31) & 1 else 1
        exp = (u >> 23) & 0xFF
        man = u & 0x7FFFFF
        if exp == 0:
            return _Frac(sign * man, 1 << 149)
        sh = exp - 127 - 23
        m = (1 << 23) | man
    if sh >= 0:
        return _Frac(sign * (m << sh))
    return _Frac(sign * m, 1 << (-sh))


def _floor_log2(a):
    n, d = a.numerator, a.denominator
    e = n.bit_length() - d.bit_length()
    if e >= 0:
        if n < (d << e):
            e -= 1
    else:
        if (n << (-e)) < d:
            e -= 1
    return e


def _round_frac(a, p, emin, emax, mode):
    """把非负有理数 a 舍入到 p 位尾数的 binary FP；返回 (无符号位型, 标志)。"""
    if a == 0:
        return 0, 0
    e = _floor_log2(a)
    if e > emax:
        return None, FP_OFC | FP_IXC
    unit_exp = e - (p - 1) if e >= emin else emin - (p - 1)
    unit = _Frac(1 << unit_exp) if unit_exp >= 0 else _Frac(1, 1 << (-unit_exp))
    q = a / unit
    ni = q.numerator // q.denominator
    rem = q - ni
    if mode == 0:
        if rem > _Frac(1, 2) or (rem == _Frac(1, 2) and ni % 2):
            ni += 1
    elif mode == 1:
        if rem > 0:
            ni += 1
    # mode 2/3：向零/向负，幅度取整不变
    if ni >= (1 << p):
        ni >>= 1
        unit_exp += 1
    if unit_exp > emax:
        return None, FP_OFC | FP_IXC
    inexact = (a != ni * unit)
    if ni == 0:
        # a > 0，量化到零必为 inexact
        return 0, FP_UFC | FP_IXC
    if unit_exp < emin:
        # 次正规结果：仅 inexact 才置 UFC
        fl = 0
        if inexact:
            fl |= FP_UFC | FP_IXC
        return ni, fl
    fl = FP_IXC if inexact else 0
    field = unit_exp + p - emin
    return (field << (p - 1)) | (ni - (1 << (p - 1))), fl


def _pack_rounded(sign, r, wide):
    return (sign | r) if wide else (sign | r)


def _f32u(f):
    return struct.unpack("<I", struct.pack("<f", f))[0]


def _u32f(u):
    return struct.unpack("<f", struct.pack("<I", u & 0xFFFFFFFF))[0]


def _f64u(d):
    return struct.unpack("<Q", struct.pack("<d", d))[0]


def _u64f(u):
    return struct.unpack("<d", struct.pack("<Q", u & 0xFFFFFFFFFFFFFFFF))[0]


def _isnan32(u):
    return ((u >> 23) & 0xFF) == 0xFF and (u & 0x7FFFFF) != 0


def _snan32(u):
    return _isnan32(u) and not (u & 0x00400000)


def _isnan64(u):
    return (u & 0x7FF0000000000000) == 0x7FF0000000000000 and \
        (u & 0x000FFFFFFFFFFFFF) != 0


def _snan64(u):
    return _isnan64(u) and not (u & 0x0008000000000000)


def _denorm32(u):
    return ((u >> 23) & 0xFF) == 0 and (u & 0x7FFFFF) != 0


def _denorm64(u):
    return (u & 0x7FF0000000000000) == 0 and (u & 0x000FFFFFFFFFFFFF) != 0


def _nan_result32(a, b):
    if _snan32(a):
        return a | 0x00400000
    if _snan32(b):
        return b | 0x00400000
    if _isnan32(b):
        return b
    return a


def _nan_result64(a, b):
    if _snan64(a):
        return a | 0x0008000000000000
    if _snan64(b):
        return b | 0x0008000000000000
    if _isnan64(b):
        return b
    return a


def _fpsr(m, fl):
    m.fpsr |= fl


def _round_mode(m):
    return (m.fpcr >> 23) & 3        # 0=N 1=+inf 2=-inf 3=Z


def _rint(x, mode):
    """按 ARM 舍入模式取整；mode 0=N 1=P 2=M 3=Z。"""
    if x != x or x in (float("inf"), float("-inf")):
        return x
    if mode == 1:
        return float(math.ceil(x))
    if mode == 2:
        return float(math.floor(x))
    if mode == 3:
        return float(math.trunc(x))
    return float(round(x))           # Python round：就近偶数


def _away(x):
    ad = -x if x < 0 else x
    t = math.floor(ad + 0.5)
    return float(-t if x < 0 else t)


def _fp_bin(op, ab, bb, wide, m):
    """op: 0=add 1=sub 2=mul 3=div。返回 (结果位型, FPSR 标志)。"""
    fl = 0
    a, b = ab, bb
    if wide:
        an, bn = _isnan64(a), _isnan64(b)
    else:
        an, bn = _isnan32(a), _isnan32(b)
    if an or bn:
        if wide:
            if _snan64(a) or _snan64(b):
                fl |= FP_IOC
            return _nan_result64(a, b), fl
        if _snan32(a) or _snan32(b):
            fl |= FP_IOC
        return _nan_result32(a, b), fl
    ftz = bool(m.fpcr & FP_FTZ)
    if ftz:
        da = _denorm64(a) if wide else _denorm32(a)
        db = _denorm64(b) if wide else _denorm32(b)
        if da or db:
            fl |= FP_IDC
            if da:
                a &= (0x8000000000000000 if wide else 0x80000000)
            if db:
                b &= (0x8000000000000000 if wide else 0x80000000)
    nan = NAN64 if wide else NAN32
    sgnmask = 0x8000000000000000 if wide else 0x80000000
    infb = 0x7FF0000000000000 if wide else 0x7F800000
    expmask = 0x7FF0000000000000 if wide else 0x7F800000
    manmask = 0x000FFFFFFFFFFFFF if wide else 0x007FFFFF
    ia = (a & expmask) == expmask and (a & manmask) == 0
    ib = (b & expmask) == expmask and (b & manmask) == 0
    sa = -1 if (a & sgnmask) else 1
    sb = -1 if (b & sgnmask) else 1
    # 0/0、inf/inf、inf-inf 等无效操作在精确域外单独判定
    if op == 3 and b == 0:
        if a == 0 or ia:
            return nan, fl | FP_IOC
        fl |= FP_DZC
        return (sgnmask | infb) if sa != sb else infb, fl
    if ia or ib:
        qr = None
        invalid = False
        res_neg = False
        if op == 0:
            invalid = ia and ib and sa != sb
            res_neg = sa < 0 if ia else sb < 0
        elif op == 1:
            invalid = ia and ib and sa == sb
            res_neg = sa < 0 if ia else sb >= 0
        elif op == 2:
            invalid = (a == 0 and ib) or (ia and b == 0)
            res_neg = (sa * sb) < 0
        else:
            invalid = ia and ib
            res_neg = (sa * sb) < 0 if ia else (sa * sb) < 0
        if invalid:
            return nan, fl | FP_IOC
        return (sgnmask | infb) if res_neg else infb, fl
    qa = _frac_of_bits(a, wide)
    qb = _frac_of_bits(b, wide)
    if op == 0:
        qr = qa + qb
    elif op == 1:
        qr = qa - qb
    elif op == 2:
        qr = qa * qb
    else:
        qr = qa / qb
    p = 53 if wide else 24
    emin = -1022 if wide else -126
    emax = 1023 if wide else 127
    if qr < 0:
        neg = True
    elif qr > 0:
        neg = False
    else:
        # 精确零结果的符号：RN 下反向抵消为 +0；乘除按符号位异或。
        if op in (2, 3):
            neg = bool(a & sgnmask) ^ bool(b & sgnmask)
        elif op == 0:
            neg = bool(a & sgnmask) and bool(b & sgnmask)
        else:
            neg = bool(a & sgnmask) and not bool(b & sgnmask)
        if _round_mode(m) == 2:
            neg = True                   # 向 -inf 舍入时零取负号
    rb, rfl = _round_frac(abs(qr), p, emin, emax, _round_mode(m))
    fl |= rfl
    if rb is None:
        return (sgnmask if neg else 0) | infb, fl
    if ftz:
        d = _denorm64(rb) if wide else _denorm32(rb)
        if d:
            fl |= FP_IDC
            rb &= sgnmask
    return (sgnmask if neg else 0) | rb, fl


def _fp_sqrt(ab, wide, m):
    fl = 0
    a = ab
    if (wide and _isnan64(a)) or (not wide and _isnan32(a)):
        if wide:
            if _snan64(a):
                fl |= FP_IOC
            return a | 0x0008000000000000 if _snan64(a) else a, fl
        if _snan32(a):
            fl |= FP_IOC
        return (a | 0x00400000) if _snan32(a) else a, fl
    ftz = bool(m.fpcr & FP_FTZ)
    if ftz:
        d = _denorm64(a) if wide else _denorm32(a)
        if d:
            fl |= FP_IDC
            a &= 0x8000000000000000 if wide else 0x80000000
    expmask = 0x7FF0000000000000 if wide else 0x7F800000
    manmask = 0x000FFFFFFFFFFFFF if wide else 0x007FFFFF
    if (a & expmask) == expmask and (a & manmask) == 0:
        if a & (0x8000000000000000 if wide else 0x80000000):
            return (NAN64 if wide else NAN32), fl | FP_IOC
        return a, fl
    fa = _u64f(a) if wide else _u32f(a)
    if fa < 0:
        return (NAN64 if wide else NAN32), fl | FP_IOC
    r = math.sqrt(fa)
    rbits = _f64u(r) if wide else _f32u(r)
    rf = _u64f(rbits) if wide else _u32f(rbits)
    q = _frac_of_bits(a, wide)
    if _Frac(rf) * _Frac(rf) != q:
        fl |= FP_IXC
    if rf != 0 and abs(rf) < (2.0 ** -1074 if wide else 2.0 ** -149):
        fl |= FP_UFC
        if rf != r:
            fl |= FP_IXC
        if ftz:
            fl |= FP_IDC
            rbits &= 0x8000000000000000 if wide else 0x80000000
    elif ftz:
        d = _denorm64(rbits) if wide else _denorm32(rbits)
        if d:
            fl |= FP_IDC
            rbits &= 0x8000000000000000 if wide else 0x80000000
    return rbits, fl


def _set_reg(m, rd, buf, n=16):
    out = _zeroed()
    k = min(n, len(buf), 16)
    out[:k] = buf[:k]
    m.fregs[rd][:] = out


def _scalar_lane(m, rn, wide):
    return int.from_bytes(m.fregs[rn][:8 if wide else 4], "little")


def _fp_cmp_nib(fa, fb, a_nan, b_nan):
    if a_nan or b_nan:
        return 3
    if fa > fb:
        return 2
    if fa < fb:
        return 8
    return 6


def _scalar_fp(m, w):
    """标量 FP/CVT/FRINT/FCMP/FCCMP/FCSEL/FMAX。返回 True=消费；False=不属于本族。

    波26：顶字节 0x7E 仅接纳 UCVTF <Sd>,<Sn>（源为 FP lane 的整数位型）；
    波34：顶字节 0x5E 为同构有符号 SCVTF <Sd>,<Sn>。其余 0x7E/0x5E 词交回后续族。"""
    if w & 0xFF800000 == 0x1F000000:                # 波34：标量 FMADD 族
        pass
    elif (w & 0x7F000000) != 0x1E000000 and \
            (w & 0xFF000000) not in (0x7E000000, 0x5E000000):
        return False
    sf = (w >> 31) & 1
    typ = (w >> 22) & 3
    rm = (w >> 16) & 31
    rn = (w >> 5) & 31
    rd = w & 31
    op = (w >> 10) & 0x3F
    wide = typ == 1

    if (w & 0x7F201FE0) == 0x1E201000:               # FMOV imm
        imm8 = (w >> 13) & 0xFF
        sign = (imm8 >> 7) & 1
        expf = (imm8 >> 4) & 7
        frac = imm8 & 0xF
        e = ((expf + 4) & 7) - 3
        if wide:
            bits = (sign << 63) | (((e + 1023) & 0x7FF) << 52) | (frac << 48)
            _set_reg(m, rd, bits.to_bytes(8, "little") + Z16[8:], 16)
        else:
            bits = (sign << 31) | (((e + 127) & 0xFF) << 23) | (frac << 19)
            _set_reg(m, rd, bits.to_bytes(4, "little") + Z16[4:], 16)
        return True

    if (w & 0x7F20FC00) == 0x1E202800 or (w & 0x7F20FC00) == 0x1E203800 or \
       (w & 0x7F20FC00) == 0x1E200800 or (w & 0x7F20FC00) == 0x1E201800:
        o = 0 if (w & 0x7F20FC00) == 0x1E202800 else \
            1 if (w & 0x7F20FC00) == 0x1E203800 else \
            2 if (w & 0x7F20FC00) == 0x1E200800 else 3
        a = _scalar_lane(m, rn, wide)
        b = _scalar_lane(m, rm, wide)
        r, fl = _fp_bin(o, a, b, wide, m)
        _fpsr(m, fl)
        _set_reg(m, rd, (r.to_bytes(8, "little") if wide else
                         r.to_bytes(4, "little")), 16)
        return True

    if (w & 0x7F3FFC00) == 0x1E204000:               # FMOV reg（同宽复制）
        src = m.fregs[rn]
        m.fregs[rd][:] = _zeroed()
        m.fregs[rd][:8 if wide else 4] = src[:8 if wide else 4]
        return True
    if (w & 0x7F3FFC00) == 0x1E20C000 or (w & 0x7F3FFC00) == 0x1E214000:
        fabs_ = (w & 0x7F3FFC00) == 0x1E20C000
        b = _scalar_lane(m, rn, wide)
        if wide:
            b = (b & 0x7FFFFFFFFFFFFFFF) if fabs_ else (b ^ 0x8000000000000000)
        else:
            b = (b & 0x7FFFFFFF) if fabs_ else (b ^ 0x80000000)
        _set_reg(m, rd, b.to_bytes(8 if wide else 4, "little"), 16)
        return True
    if (w & 0x7F3FFC00) == 0x1E21C000:               # FSQRT
        a = _scalar_lane(m, rn, wide)
        r, fl = _fp_sqrt(a, wide, m)
        _fpsr(m, fl)
        _set_reg(m, rd, r.to_bytes(8 if wide else 4, "little"), 16)
        return True
    if (w & 0x7F3FFC00) == 0x1E22C000 or (w & 0x7F3FFC00) == 0x1E224000:
        fl = 0
        if (w & 0x7F3FFC00) == 0x1E22C000:           # Sd = Dn
            b = _scalar_lane(m, rn, True)
            if m.fpcr & FP_FTZ and _denorm64(b):
                fl |= FP_IDC
                b &= 0x8000000000000000
            if _snan64(b):
                fl |= FP_IOC
                b |= 0x0008000000000000
            vd = _u64f(b)
            rf = struct.unpack("<f", struct.pack("<f", vd))[0]
            r = _f32u(rf)
            if not math.isinf(rf) and vd != 0 and abs(rf) == 0:
                fl |= FP_UFC
            elif rf != vd:
                fl |= FP_IXC
            if math.isinf(rf) and not math.isinf(vd):
                fl |= FP_OFC | FP_IXC
            if m.fpcr & FP_FTZ and _denorm32(r):
                fl |= FP_IDC
                r &= 0x80000000
        else:                                        # Dd = Sn
            b = _scalar_lane(m, rn, False)
            if m.fpcr & FP_FTZ and _denorm32(b):
                fl |= FP_IDC
                b &= 0x80000000
            if _snan32(b):
                fl |= FP_IOC
                b |= 0x00400000
            r = _f64u(float(_u32f(b)))
        _fpsr(m, fl)
        _set_reg(m, rd, r.to_bytes(4 if not wide else 8, "little"), 16)
        return True
    if (w & 0x7F3FFC00) in (0x1E220000, 0x1E230000):
        uns = (w & 0x7F3FFC00) == 0x1E230000
        src = m.x[rn]
        if sf:
            src = _sext(src, 64) if not uns else src
        else:
            src = _sext(src & 0xFFFFFFFF, 32) if not uns else src & 0xFFFFFFFF
        f = float(src)                               # 正确舍入到 double
        if wide:
            r = _f64u(f)
            ixc = int(f) != src if math.isfinite(f) else True
            _set_reg(m, rd, r.to_bytes(8, "little"), 16)
        else:
            rf = struct.unpack("<f", struct.pack("<f", f))[0]
            r = _f32u(rf)
            if math.isinf(rf):
                ixc = True
            else:
                ixc = int(rf) != src
            _set_reg(m, rd, r.to_bytes(4, "little"), 16)
        _fpsr(m, FP_IXC if ixc else 0)
        return True
    if (w & 0x7F3FFC00) in (0x1E380000, 0x1E390000):
        uns = (w & 0x7F3FFC00) == 0x1E390000
        if m.fpcr & FP_FTZ:
            b = _scalar_lane(m, rn, wide)
            if _denorm64(b) if wide else _denorm32(b):
                pass
        v = _u64f(_scalar_lane(m, rn, True)) if wide else \
            float(_u32f(_scalar_lane(m, rn, False)))
        res, fl = _fcvtz(v, sf != 0, uns)
        _fpsr(m, fl)
        m.x[rd] = res & M64 if sf else res & 0xFFFFFFFF
        return True
    rc = (w & 0x7F3FFC00)
    if rc in (0x1E244000, 0x1E24C000, 0x1E254000, 0x1E25C000,
              0x1E264000, 0x1E274000, 0x1E27C000):
        if rm == 4:
            mode = 0 if op == 0x10 else 1
        elif rm == 5:
            mode = 2 if op == 0x10 else 3
        elif rm == 6:
            mode = 4
        else:
            mode = 5 if op == 0x10 else 6
        b = _scalar_lane(m, rn, wide)
        r, fl = _frint(b, mode, wide, m)
        _fpsr(m, fl)
        _set_reg(m, rd, r.to_bytes(8 if wide else 4, "little"), 16)
        return True
    if (w & 0x7FE0FC00) == (0x1E202000 | (typ << 22)):
        if rd & 7:
            raise RefError("FCMP Rd 低位非 0")
        fcpe = (rd >> 4) & 1
        use_zero = (rd >> 3) & 1
        a = _scalar_lane(m, rn, wide)
        b = 0 if use_zero else _scalar_lane(m, rm, wide)
        an = _isnan64(a) if wide else _isnan32(a)
        bn = _isnan64(b) if wide else _isnan32(b)
        fl = 0
        if an or bn:
            if fcpe or (_snan64(a) or _snan64(b)) if wide else \
               fcpe or _snan32(a) or _snan32(b):
                fl |= FP_IOC
            nib = 3
        else:
            fa = _u64f(a) if wide else _u32f(a)
            fb = _u64f(b) if wide else _u32f(b)
            nib = _fp_cmp_nib(fa, fb, False, False)
        _fpsr(m, fl)
        m.nzcv = nib
        return True
    # 波26：UCVTF（标量，FP lane 位型按无符号整数解释）
    if (w & 0xFF3FFC00) == 0x7E21D800 and typ < 2:
        u = _scalar_lane(m, rn, wide)
        fl = 0
        if wide:
            f = float(u)
            r = _f64u(f)
            ixc = int(f) != u if math.isfinite(f) else True
        else:
            rf = struct.unpack("<f", struct.pack("<f", float(u)))[0]
            r = _f32u(rf)
            ixc = int(rf) != u if math.isfinite(rf) else True
        _fpsr(m, FP_IXC if ixc else 0)
        _set_reg(m, rd, r.to_bytes(8 if wide else 4, "little"), 16)
        return True
    # 波34：SCVTF（标量，FP lane 位型按有符号整数解释；netd/libnetdutils 实测）
    if (w & 0xFF3FFC00) == 0x5E21D800 and typ < 2:
        u = _scalar_lane(m, rn, wide)
        fl = 0
        if wide:
            s = u - (1 << 64) if u >> 63 else u
            f = float(s)
            r = _f64u(f)
            ixc = int(f) != s if math.isfinite(f) else True
        else:
            s = (u & 0xFFFFFFFF) - (1 << 32) if (u >> 31) & 1 else (u & 0xFFFFFFFF)
            rf = struct.unpack("<f", struct.pack("<f", float(s)))[0]
            r = _f32u(rf)
            ixc = int(rf) != s if math.isfinite(rf) else True
        _fpsr(m, FP_IXC if ixc else 0)
        _set_reg(m, rd, r.to_bytes(8 if wide else 4, "little"), 16)
        return True
    # 波34：标量 FMADD/FMSUB/FNMADD/FNMSUB（与内核同用宿主 libm fma，
    # 保证单次舍入语义一致；NaN 载荷/符号未建模，测试用例避让）。
    if (w & 0xFF800000) == 0x1F000000 and ((w >> 23) & 1) == 0 and typ < 2:
        o1 = (w >> 21) & 1
        o0 = (w >> 15) & 1
        ra = (w >> 10) & 31
        a = _scalar_lane(m, rn, wide)
        b = _scalar_lane(m, rm, wide)
        c = _scalar_lane(m, ra, wide)
        if wide:
            fa, fb, fc = _u64f(a), _u64f(b), _u64f(c)
            if not o1 and not o0:      r = _libm.fma(fa, fb, fc)
            elif not o1 and o0:        r = _libm.fma(-fa, fb, fc)
            elif o1 and not o0:        r = -_libm.fma(fa, fb, fc)
            else:                      r = _libm.fma(fa, fb, -fc)
            rr = _f64u(r)
            if not o1 and not o0:      t = fa * fb + fc       # FMADD
            elif not o1:               t = fc - fa * fb       # FMSUB
            elif not o0:               t = -(fa * fb + fc)    # FNMADD
            else:                      t = fa * fb - fc       # FNMSUB
            ixc = bool(r == r) and int(r) != int(t) if math.isfinite(r) else False
            _fpsr(m, FP_IXC if ixc else 0)
            _set_reg(m, rd, rr.to_bytes(8, "little"), 16)
        else:
            fa, fb, fc = _u32f(a), _u32f(b), _u32f(c)
            if not o1 and not o0:      r = _libm.fmaf(fa, fb, fc)
            elif not o1 and o0:        r = _libm.fmaf(-fa, fb, fc)
            elif o1 and not o0:        r = -_libm.fmaf(fa, fb, fc)
            else:                      r = _libm.fmaf(fa, fb, -fc)
            rr = _f32u(r)
            if not o1 and not o0:      t = fa * fb + fc       # FMADD
            elif not o1:               t = fc - fa * fb       # FMSUB
            elif not o0:               t = -(fa * fb + fc)    # FNMADD
            else:                      t = fa * fb - fc       # FNMSUB
            ixc = bool(r == r) and int(r) != int(t) if math.isfinite(r) else False
            _fpsr(m, FP_IXC if ixc else 0)
            _set_reg(m, rd, rr.to_bytes(4, "little"), 16)
        return True
    # 波26：FCSEL（FP 条件选择）
    if (w & 0xFF200C00) == 0x1E200C00 and typ < 2:
        cond = (w >> 12) & 0xF
        a = _scalar_lane(m, rn, wide)
        b = _scalar_lane(m, rm, wide)
        r = a if m._cond(cond) else b
        _set_reg(m, rd, r.to_bytes(8 if wide else 4, "little"), 16)
        return True
    # 波26：FMAX/FMIN（标量）。NaN 传播与零符号经 Unicorn 对拍。
    if (w & 0xFF20FC00) in (0x1E204800, 0x1E205800) and typ < 2:
        mx = (w & 0xFF20FC00) == 0x1E204800
        a = _scalar_lane(m, rn, wide)
        b = _scalar_lane(m, rm, wide)
        an = _isnan64(a) if wide else _isnan32(a)
        bn = _isnan64(b) if wide else _isnan32(b)
        fl = 0
        if an or bn:
            sn = (_snan64(a) or _snan64(b)) if wide else \
                (_snan32(a) or _snan32(b))
            if sn:
                fl |= FP_IOC
            r = _nan_result64(a, b) if wide else _nan_result32(a, b)
        else:
            fa = _u64f(a) if wide else _u32f(a)
            fb = _u64f(b) if wide else _u32f(b)
            pick_a = (fa > fb) if mx else (fa < fb)
            pick_b = (fb > fa) if mx else (fb < fa)
            if pick_a:
                r = a
            elif pick_b:
                r = b
            elif fa == 0.0 and fb == 0.0:
                na = (a >> 63) & 1 if wide else (a >> 31) & 1
                nb = (b >> 63) & 1 if wide else (b >> 31) & 1
                neg = (na and nb) if mx else (na or nb)
                r = (0x8000000000000000 if wide else 0x80000000) if neg else 0
            else:
                r = a
        _fpsr(m, fl)
        _set_reg(m, rd, r.to_bytes(8 if wide else 4, "little"), 16)
        return True
    if (w & 0x7F000C00) == 0x1E000400:              # FCCMP/FCCMPE
        cond = (w >> 12) & 0xF
        a = _scalar_lane(m, rn, wide)
        b = _scalar_lane(m, rm, wide)
        an = _isnan64(a) if wide else _isnan32(a)
        bn = _isnan64(b) if wide else _isnan32(b)
        fl = 0
        if an or bn:
            sn = (_snan64(a) or _snan64(b)) if wide else \
                (_snan32(a) or _snan32(b))
            if sn:
                fl |= FP_IOC
            nib = 3
        else:
            fa = _u64f(a) if wide else _u32f(a)
            fb = _u64f(b) if wide else _u32f(b)
            nib = _fp_cmp_nib(fa, fb, False, False)
        _fpsr(m, fl)
        if m._cond(cond):
            m.nzcv = nib
        else:
            m.nzcv = rd & 0xF
        return True
    return False


def _fcvtz(v, dest_wide, uns):
    fl = 0
    if isinstance(v, float) and math.isnan(v):
        return 0, fl | FP_IOC
    if math.isinf(v):
        fl |= FP_IOC
        if uns:
            return ((((1 << 64) - 1) if dest_wide else 0xFFFFFFFF)
                    if v > 0 else 0), fl
        if v < 0:
            return (0x8000000000000000 if dest_wide else 0x80000000), fl
        return (0x7FFFFFFFFFFFFFFF if dest_wide else 0x7FFFFFFF), fl
    tv = float(math.trunc(v))
    if tv != v:
        fl |= FP_IXC
    if uns:
        if v < 0:
            return 0, fl | FP_IOC
        if v >= (18446744073709551616.0 if dest_wide else 4294967296.0):
            return ((1 << 64) - 1 if dest_wide else 0xFFFFFFFF), fl | FP_IOC
        return int(tv), fl
    shi = 9223372036854775808.0 if dest_wide else 2147483648.0
    if tv < -shi:
        return (0x8000000000000000 if dest_wide else 0x80000000), fl | FP_IOC
    if tv >= shi:
        return (0x7FFFFFFFFFFFFFFF if dest_wide else 0x7FFFFFFF), fl | FP_IOC
    return int(tv) & 0xFFFFFFFFFFFFFFFF, fl


def _frint(b, mode, wide, m):
    fl = 0
    nan = NAN64 if wide else NAN32
    if (wide and _isnan64(b)) or (not wide and _isnan32(b)):
        sn = _snan64(b) if wide else _snan32(b)
        if sn:
            fl |= FP_IOC
        return (b | (0x0008000000000000 if wide else 0x00400000)) if sn else b, fl
    vb = _u64f(b) if wide else _u32f(b)
    if m.fpcr & FP_FTZ:
        d = _denorm64(b) if wide else _denorm32(b)
        if d:
            fl |= FP_IDC
            b &= 0x8000000000000000 if wide else 0x80000000
            vb = _u64f(b) if wide else _u32f(b)
    gm = _round_mode(m)
    eff = gm if mode in (0, 5, 6) else mode
    if eff == 4:
        r = _away(vb)
    else:
        r = _rint(vb, eff)
    rb = _f64u(r) if wide else _f32u(r)
    if mode == 5 and r != vb:
        fl |= FP_IXC
    if m.fpcr & FP_FTZ:
        d = _denorm64(rb) if wide else _denorm32(rb)
        if d:
            fl |= FP_IDC
            rb &= 0x8000000000000000 if wide else 0x80000000
    return rb, fl


def _movi(m, w):
    """MOVI/MVNI/ORR/BIC 立即数（cmode != 0xF）。"""
    if ((w >> 24) & 0xFF) not in (0x0F, 0x4F, 0x6F):
        return False
    if ((w >> 10) & 1) != 1 or ((w >> 19) & 7) != 0:
        return False
    q = (w >> 30) & 1
    op = (w >> 29) & 1
    rd = w & 31
    cmode = (w >> 12) & 0xF
    if cmode == 0xF:
        # 波34：FMOV（向量立即数）。imm8[7]=符号，E=((imm8[6:4]+4)&7)-3，
        # 尾数=imm8[3:0]/16。clang/Unicorn 基准：0x0F03F600=1.0(2s)、
        # 0x4F03F601=1.0(4s)、0x6F03F600=1.0(2d)。
        top = (w >> 24) & 0xFF
        imm8v = ((w >> 5) & 0x1F) | (((w >> 16) & 7) << 5)
        e3 = (imm8v >> 4) & 7
        E = ((e3 + 4) & 7) - 3
        out = bytearray(16)
        if top in (0x0F, 0x4F):
            bits = (((imm8v >> 7) & 1) << 31) | (((E + 127) & 0xFF) << 23) | \
                   ((imm8v & 0xF) << 19)
            for i in range(4 if q else 2):
                out[i * 4:i * 4 + 4] = bits.to_bytes(4, "little")
        elif top == 0x6F:
            bits = (((imm8v >> 7) & 1) << 63) | \
                   (((E + 1023) & 0x7FF) << 52) | ((imm8v & 0xF) << 48)
            out[0:8] = bits.to_bytes(8, "little")
            out[8:16] = bits.to_bytes(8, "little")
        else:
            return False
        m.fregs[rd][:] = bytes(out)
        return True
    q = (w >> 30) & 1
    op = (w >> 29) & 1
    rd = w & 31
    nbytes = 16 if q else 8
    imm8 = ((w >> 5) & 0x1F) | (((w >> 16) & 7) << 5)
    if cmode == 0xE:
        out = bytearray(nbytes)
        if not op:
            out[:] = bytes([imm8]) * nbytes
        else:
            for i in range(nbytes):
                out[i] = 0xFF if (imm8 & (1 << (i & 7))) else 0
        m.fregs[rd][:] = out[:nbytes] + Z16[nbytes:]
        return True
    if cmode in (0x0, 0x2, 0x4, 0x6):
        lane = (imm8 << (((cmode >> 1) & 3) * 8)) & 0xFFFFFFFF
        nb = 4
    elif cmode in (0x8, 0xA):
        lane = (imm8 << (((cmode >> 1) & 1) * 8)) & 0xFFFF
        nb = 2
    elif cmode == 0xC:
        lane = ((imm8 << 8) | 0x000000FF) & 0xFFFFFFFF
        nb = 4
    else:                                               # cmode == 0xD
        lane = ((imm8 << 16) | 0x0000FFFF) & 0xFFFFFFFF
        nb = 4
    pat = bytearray(16)
    for off in range(0, nbytes, nb):
        pat[off:off + nb] = lane.to_bytes(nb, "little")
    src = m.fregs[rd]
    kind = 3 if (cmode & 1) else 0
    if op:
        kind ^= 1                                        # 0<->1, 2<->3
    out = bytearray(16)
    for i in range(nbytes):
        if kind == 0:
            out[i] = pat[i]
        elif kind == 1:
            out[i] = (~pat[i]) & 0xFF
        elif kind == 2:
            out[i] = src[i] | pat[i]
        else:
            out[i] = src[i] & (~pat[i] & 0xFF)
    m.fregs[rd][:] = out[:nbytes] + Z16[nbytes:]
    return True


def _fvec(m, w):
    """NEON FP 向量：FADD/FSUB/FMUL/FABS/FNEG/FCMEQ/GE/GT（含 #0）。"""
    gate = None
    if (w & 0xBFA0FC00) == 0x0E20D400:
        gate = (0, 0)
    elif (w & 0xBFA0FC00) == 0x0EA0D400:
        gate = (1, 0)
    elif (w & 0xBFA0FC00) == 0x2E20DC00:
        gate = (2, 0)
    elif (w & 0xBFA0FC00) == 0x0EA0F800:
        gate = (3, 0)
    elif (w & 0xBFA0FC00) == 0x2EA0F800:
        gate = (4, 0)
    elif (w & 0xBFA0FC00) == 0x0E20E400:
        gate = (5, 0)
    elif (w & 0xBFA0FC00) == 0x2EA0E400:
        gate = (6, 0)
    elif (w & 0xBFA0FC00) == 0x2E20E400:
        gate = (7, 0)
    elif (w & 0xBFA0FC00) == 0x0EA0D800:
        gate = (5, 1)
    elif (w & 0xBFA0FC00) == 0x0EA0C800:
        gate = (6, 1)
    elif (w & 0xBFA0FC00) == 0x2EA0C800:
        gate = (7, 1)
    if gate is None:
        return False
    kind, imm0 = gate
    q = (w >> 30) & 1
    wide = ((w >> 22) & 1) != 0
    if wide and not q:
        raise RefError(".1d 无 FP 向量形式")
    rd = w & 31
    rn = (w >> 5) & 31
    rm = (w >> 16) & 31
    lb = 8 if wide else 4
    nlanes = (16 if q else 8) // lb
    fl = 0
    dst = _zeroed()
    if kind <= 2:
        o = kind
        for i in range(nlanes):
            a = _lane(m.fregs[rn], i, lb)
            b = _lane(m.fregs[rm], i, lb)
            r, l = _fp_bin(o, a, b, wide, m)
            fl |= l
            _set_lane(dst, i, lb, r)
    elif kind <= 4:
        for i in range(nlanes):
            b = _lane(m.fregs[rn], i, lb)
            if kind == 3:
                b &= 0x7FFFFFFFFFFFFFFF if wide else 0x7FFFFFFF
            else:
                b ^= 0x8000000000000000 if wide else 0x80000000
            _set_lane(dst, i, lb, b)
    else:
        for i in range(nlanes):
            a = _lane(m.fregs[rn], i, lb)
            b = 0 if imm0 else _lane(m.fregs[rm], i, lb)
            if wide:
                an, bn = _isnan64(a), _isnan64(b)
            else:
                an, bn = _isnan32(a), _isnan32(b)
            if an or bn:
                sn = (_snan64(a) or _snan64(b)) if wide else \
                    (_snan32(a) or _snan32(b))
                if sn:
                    fl |= FP_IOC
                hit = False
            else:
                fa = _u64f(a) if wide else _u32f(a)
                fb = _u64f(b) if wide else _u32f(b)
                if kind == 5:
                    hit = fa == fb
                elif kind == 6:
                    hit = fa > fb
                else:
                    hit = fa >= fb
            if hit:
                _set_lane(dst, i, lb, (1 << (8 * lb)) - 1)
    _fpsr(m, fl)
    m.fregs[rd][:] = dst
    return True

