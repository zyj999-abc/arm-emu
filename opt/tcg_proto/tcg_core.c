/* tcg_core.c — 迷你解释器（对拍基线）与翻译层共享运行时 helpers。
 * 语义逐条对齐 core/arm64.c 的同名逻辑（set_flags/cond_ok/取指访存），
 * 内存为平坦模型（主 core 在 MMU 关闭时的恒等翻译路径）。 */
#include "tcg_proto.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static void set_flags(tcg_cpu *c, uint64_t res, int carry, int overflow, int is64) {
    uint32_t f = 0;
    uint64_t sign = is64 ? (1ull << 63) : (1ull << 31);
    if (res & sign) f |= 8;                              /* N */
    if ((is64 ? res : (res & 0xFFFFFFFFu)) == 0) f |= 4; /* Z */
    if (carry) f |= 2;                                   /* C */
    if (overflow) f |= 1;                                /* V */
    c->nzcv = f;
    /* 翻译层视图同步（对拍/切换一致） */
    c->fN = (f >> 3) & 1; c->fZ = (f >> 2) & 1; c->fC = (f >> 1) & 1;
}

int cond_ok(uint32_t nzcv, uint32_t cond) {
    int n = (nzcv >> 3) & 1, z = (nzcv >> 2) & 1, cc = (nzcv >> 1) & 1, v = nzcv & 1;
    int r;
    switch (cond & 0xE) {
    case 0:  r = z; break;
    case 2:  r = cc; break;
    case 4:  r = n; break;
    case 6:  r = v; break;
    case 8:  r = cc && !z; break;
    case 10: r = !(n ^ v); break;
    case 12: r = !(n ^ v) && !z; break;
    default: r = 1; break;
    }
    return (cond & 1) ? !r : r;
}

/* 翻译层：把物化的 N/Z/C + 懒存的操作数重算为完整 nzcv */
uint32_t tcg_nzcv(const tcg_cpu *c) {
    int V = 0;
    uint64_t sign = c->cc_wide ? (1ull << 63) : (1ull << 31);
    uint64_t a = c->cc_a, b = c->cc_b, r = 0;
    switch (c->cc_op) {
    case CC_ADD: r = a + b; V = (int)(((a ^ r) & (b ^ r)) & sign) != 0; break;
    case CC_SUB: r = a - b; V = (int)(((a ^ b) & (a ^ r)) & sign) != 0; break;
    default: V = 0; break;
    }
    return ((uint32_t)(c->fN ? 1 : 0) << 3) | ((uint32_t)(c->fZ ? 1 : 0) << 2) |
           ((uint32_t)(c->fC ? 1 : 0) << 1) | (uint32_t)(V ? 1 : 0);
}

static int mem_read(tcg_cpu *c, uint64_t addr, int bytes, uint64_t *out) {
    if (addr + (uint64_t)bytes > c->memsz) { c->halted = 1; c->last_err = 1; return -1; }
    uint64_t v = 0;
    for (int i = 0; i < bytes; i++) v |= (uint64_t)c->mem[addr + i] << (8 * i);
    *out = v;
    return 0;
}
static int mem_write(tcg_cpu *c, uint64_t addr, int bytes, uint64_t val) {
    if (addr + (uint64_t)bytes > c->memsz) { c->halted = 1; c->last_err = 1; return -1; }
    for (int i = 0; i < bytes; i++) c->mem[addr + i] = (uint8_t)(val >> (8 * i));
    return 0;
}

/* —— 翻译层 host 代码调用的 helpers（标准 C ABI，不触碰调用者保存寄存器） —— */
uint64_t tcg_ld(tcg_cpu *c, uint64_t addr, int bytes) {
    uint64_t v = 0;
    mem_read(c, addr, bytes, &v);
    return v;
}
void tcg_st(tcg_cpu *c, uint64_t addr, uint64_t val, int bytes) {
    mem_write(c, addr, bytes, val);
}
void tcg_svc(tcg_cpu *c, int num) {
    /* asm.py 将 svc 恒编码为 svc #0：任何 svc 均视为半托管停机 */
    c->halted = 1;
    (void)num;
}
int tcg_cond(tcg_cpu *c, int cond) { return cond_ok(tcg_nzcv(c), (uint32_t)cond); }
void tcg_movz(tcg_cpu *c, int rt, int imm, int hw) { c->x[rt] = (uint64_t)imm << (16 * hw); }
void tcg_movk(tcg_cpu *c, int rt, int imm, int hw) {
    int sh = 16 * hw;
    c->x[rt] &= ~((uint64_t)0xFFFF << sh);
    c->x[rt] |= (uint64_t)imm << sh;
}

static void fld(const uint32_t insn, int hi, int lo, uint32_t *dst) {
    *dst = (insn >> lo) & ((1u << (hi - lo + 1)) - 1);
}

/* 解释器单步：返回 0 正常，-1 非法/不支持（fatal） */
int mini_step(tcg_cpu *c) {
    if (c->pc + 4 > c->memsz) { c->halted = 1; return -1; }
    uint32_t insn;
    uint64_t insn_v;
    if (mem_read(c, c->pc, 4, &insn_v) != 0) return -1;
    insn = (uint32_t)insn_v;
    uint64_t next = c->pc + 4;
    uint32_t sf, rd, rn, rm, imm, sh, cond;
    fld(insn, 31, 31, &sf);
    int is64 = sf != 0;

    /* movz/movk（sf=1: 0xD2800000/0xF2800000；w 形式 0x52800000/0x72800000） */
    if ((insn & 0x1F800000) == 0x12800000 || (insn & 0x1F800000) == 0x14800000) {
        fld(insn, 20, 5, &imm); fld(insn, 22, 21, &sh); fld(insn, 4, 0, &rd);
        if ((insn >> 26) & 1) tcg_movk(c, rd, imm, sh);
        else                  tcg_movz(c, rd, imm, sh);
        c->pc = next; return 0;
    }
    /* add/sub(imm)：adds/subs 置标志 */
    if ((insn & 0x1F000000) == 0x11000000) {
        int set = (insn >> 29) & 1, sub = (insn >> 30) & 1;
        fld(insn, 21, 10, &imm); fld(insn, 4, 0, &rd); fld(insn, 9, 5, &rn);
        uint64_t a = (rn == 31) ? 0 : c->x[rn];
        uint64_t r = sub ? a - imm : a + imm;
        if (set) {
            int carry = sub ? (a >= imm) : (a + imm < a);
            set_flags(c, r, carry, 0, is64);
            c->cc_a = a; c->cc_b = imm; c->cc_op = sub ? CC_SUB : CC_ADD; c->cc_wide = is64;
        }
        if (!(set && rd == 31)) {
            if (is64) c->x[rd] = r; else c->x[rd] = r & 0xFFFFFFFF;
        }
        c->pc = next; return 0;
    }
    /* add/sub(reg)：opc=00 add, 01 adds, 10 sub, 11 subs */
    if ((insn & 0x1F000000) == 0x0B000000) {
        uint32_t opc = (insn >> 29) & 3;
        if (((insn >> 27) & 1) == 0 || ((insn >> 21) & 1)) { /* 非寄存器形式/扩展形式 */
            c->halted = 1; c->last_err = 1; return -1;
        }
        fld(insn, 20, 16, &rm); fld(insn, 15, 10, &sh);
        fld(insn, 9, 5, &rn); fld(insn, 4, 0, &rd);
        uint64_t a = (rn == 31) ? 0 : c->x[rn];
        uint64_t b = ((rm == 31) ? 0 : c->x[rm]) << sh;
        uint64_t r = (opc & 2) ? a - b : a + b;
        int set = opc & 1;
        if (set) {
            int carry = (opc & 2) ? (a >= b) : (a + b < a);
            set_flags(c, r, carry, 0, is64);
            c->cc_a = a; c->cc_b = b; c->cc_op = (opc & 2) ? CC_SUB : CC_ADD; c->cc_wide = is64;
        }
        if (!(set && rd == 31)) c->x[rd] = is64 ? r : r & 0xFFFFFFFF;
        c->pc = next; return 0;
    }
    /* 逻辑(reg)：opc=00 and, 01 orr, 10 eor（ands→不支持） */
    if ((insn & 0x1F000000) == 0x0A000000) {
        uint32_t opc = (insn >> 29) & 3;
        if (opc == 3) { c->halted = 1; c->last_err = 1; return -1; }
        fld(insn, 20, 16, &rm); fld(insn, 15, 10, &sh);
        fld(insn, 9, 5, &rn); fld(insn, 4, 0, &rd);
        uint64_t a = (rn == 31) ? 0 : c->x[rn];
        uint64_t b = ((rm == 31) ? 0 : c->x[rm]) << sh;
        uint64_t r = (opc == 0) ? (a & b) : (opc == 1) ? (a | b) : (a ^ b);
        if (rd != 31) c->x[rd] = is64 ? r : r & 0xFFFFFFFF;
        c->pc = next; return 0;
    }
    /* mul = madd zr */
    if ((insn & 0xFFE08000) == 0x9B000000) {
        fld(insn, 20, 16, &rm); fld(insn, 9, 5, &rn); fld(insn, 4, 0, &rd);
        c->x[rd] = c->x[rn] * c->x[rm];
        c->pc = next; return 0;
    }
    /* b / bl（分支目标以分支指令自身 PC 为基） */
    if ((insn & 0x7C000000) == 0x14000000) {
        int bl = (insn >> 31) & 1;
        int64_t off = (int32_t)((insn & 0x03FFFFFF) << 6) >> 6;
        if (bl) c->x[30] = next;
        c->pc = (uint64_t)((int64_t)c->pc + (off << 2)); return 0;
    }
    /* b.cond */
    if ((insn & 0xFF000010) == 0x54000000) {
        fld(insn, 3, 0, &cond);
        int64_t off = ((int32_t)((insn & 0x00FFFFE0) << 8) >> 13) << 2;
        int taken = cond_ok(c->nzcv, cond);
        c->pc = taken ? (uint64_t)((int64_t)c->pc + off) : next;
        return 0;
    }
    /* cbz/cbnz */
    if ((insn & 0x7E000000) == 0x34000000) {
        fld(insn, 4, 0, &rd);
        int64_t off = ((int32_t)((insn & 0x00FFFFE0) << 8) >> 13) << 2;
        uint64_t v = (rd == 31) ? 0 : c->x[rd];
        int taken = ((insn >> 24) & 1) ? (v != 0) : (v == 0);
        c->pc = taken ? (uint64_t)((int64_t)c->pc + off) : next;
        return 0;
    }
    /* ret/br */
    if ((insn & 0xFFFFFC00) == 0xD65F0000 || (insn & 0xFFFFFC00) == 0xD61F0000) {
        fld(insn, 9, 5, &rn);
        c->pc = (rn == 31) ? 0 : c->x[rn];
        return 0;
    }
    /* ldr/str uimm（64/32），ldrb/strb：bit22=ld，须排除在掩码外 */
    if ((insn & 0x3F000000) == 0x39000000) {
        uint32_t size = (insn >> 30) & 3, ld = (insn >> 22) & 1;
        if (size == 3 || size == 2) { /* 64/32 与 8 位之外的（向量等）不支持 */
            if (size != 2 && size != 3) { c->halted = 1; return -1; }
        }
        int bytes = size == 3 ? 8 : (size == 2 ? 4 : 1);
        /* 注意：size 编码 00=8bit 01=16bit 10=32bit 11=64bit */
        if (size == 0) bytes = 1;
        else if (size == 2) bytes = 4;
        else if (size == 3) bytes = 8;
        else { c->halted = 1; c->last_err = 1; return -1; }
        fld(insn, 21, 10, &imm); fld(insn, 9, 5, &rn); fld(insn, 4, 0, &rd);
        uint64_t addr = (rn == 31) ? c->sp : c->x[rn];
        /* uimm12 按访存宽度缩放：64 位 ×8、32 位 ×4、8 位 ×1 */
        addr += imm << (bytes == 8 ? 3 : bytes == 4 ? 2 : 0);
        if (ld) {
            uint64_t v = 0;
            if (mem_read(c, addr, bytes, &v) != 0) return -1;
            if (rd != 31) c->x[rd] = v;
        } else {
            if (mem_write(c, addr, bytes, (rd == 31) ? 0 : c->x[rd]) != 0) return -1;
        }
        c->pc = next; return 0;
    }
    /* svc（半托管：asm.py 恒编码为 svc #0，任何 svc 均停机） */
    if ((insn & 0xFFE00000) == 0xD4000000) {
        c->halted = 1;
        c->pc = next; return 0;
    }
    /* nop */
    if (insn == 0xD503201F) { c->pc = next; return 0; }

    c->last_err = 1; c->halted = 1;
    return -1;
}

int mini_run(tcg_cpu *c, uint64_t entry, uint64_t max_insns) {
    c->pc = entry; c->halted = 0; c->last_err = 0; c->insns = 0;
    while (!c->halted && c->insns < max_insns) {
        if (mini_step(c) != 0) return -1;
        c->insns++;
    }
    return c->halted ? 0 : 1;
}

tcg_cpu *tcg_cpu_new(void) {
    tcg_cpu *c = calloc(1, sizeof(tcg_cpu));
    if (!c) return NULL;
    c->mem = calloc(1, TCG_MEMSZ);
    if (!c->mem) { free(c); return NULL; }
    c->memsz = TCG_MEMSZ;
    return c;
}
void tcg_cpu_free(tcg_cpu *c) { if (c) { tcg_jit_free(c); free(c->mem); free(c); } }
void tcg_load_bin(tcg_cpu *c, const uint8_t *bin, size_t len, uint64_t addr) {
    memcpy(c->mem + addr, bin, len);
}
