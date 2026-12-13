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


_FAMILY = [
    _fmov, _cnt, _addv, _ldst_ld1_no_wb, _ldst_ld1_post,
    _cmeq_imm0, _shrn, _cmeq_reg, _bit, _ext, _cmhs,
    _cmgt_zero_family, _maxminp, _ushr_sshr, _bic,
    _simd_ldr_str_imm12, _simd_ldur_stur,
]


def exec_insn(m, w):
    """True=已消费；False=不属于本模块。族内非法编码抛 RefError。"""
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
    if op is None:
        return False
    q = (w >> 30) & 1
    lb = 1 << ((w >> 22) & 3)
    if lb == 8 and (op == "mul" or not q):
        raise RefError(".1d 无 ADD/SUB/MUL 形式（.2d 仅 Q=1）")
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
        else:
            r = a * b
        _set_lane(dst, i, lb, r & mask)
    m.fregs[rd][:] = dst
    return True


_FAMILY += [_dup, _tbl, _sshl_ushl, _zip, _rev, _addsubmul]
