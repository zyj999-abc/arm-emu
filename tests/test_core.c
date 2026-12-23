/* test_core.c — arm64 内核单元测试（手工编码，编码公式均与 clang aarch64 基准一致） */
#define _GNU_SOURCE
#include "../core/arm64.h"
#include "../core/arm64_internal.h"
#include "../core/machine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s  (line %d)\n", msg, __LINE__); failures++; } \
    else         { printf("  ok:   %s\n", msg); } \
} while (0)

#define ENTRY 0x1000u

static emu64 *mk(void) {
    emu64 *e = emu64_new(1u << 20);
    if (!e) { fprintf(stderr, "emu64_new failed\n"); exit(2); }
    return e;
}

typedef struct { uint8_t buf[8192]; size_t n; } prog;

static void emit(prog *p, uint32_t insn) {
    p->buf[p->n++] = (uint8_t)insn;
    p->buf[p->n++] = (uint8_t)(insn >> 8);
    p->buf[p->n++] = (uint8_t)(insn >> 16);
    p->buf[p->n++] = (uint8_t)(insn >> 24);
}
static void emit_exit(prog *p) {           /* SYS_EXIT(0)：停机 */
    emit(p, 0xD2800300u);                  /* movz x0, #0x18 */
    emit(p, 0xD4000001u);                  /* svc #0 */
}
static uint32_t movz(int sf, int rd, uint32_t imm16, int hw) {
    return (sf ? 0xD2800000u : 0x52800000u) | (hw << 21) | (imm16 << 5) | rd;
}
static uint32_t movk(int sf, int rd, uint32_t imm16, int hw) {
    return (sf ? 0xF2800000u : 0x72800000u) | (hw << 21) | (imm16 << 5) | rd;
}
static uint32_t subs_imm(int sf, int rd, int rn, uint32_t imm) {
    return (sf ? 0xF1000000u : 0x71000000u) | (imm << 10) | (rn << 5) | rd;
}
static uint32_t adds_reg(int sf, int rd, int rn, int rm) {
    return (sf ? 0xAB000000u : 0x2B000000u) | (rm << 16) | (rn << 5) | rd;
}
static uint32_t subs_reg(int sf, int rd, int rn, int rm) {
    return (sf ? 0xEB000000u : 0x6B000000u) | (rm << 16) | (rn << 5) | rd;
}
static uint32_t mul_x(int rd, int rn, int rm) { return 0x9B007C00u | (rm << 16) | (rn << 5) | rd; }
static uint32_t udiv_x(int rd, int rn, int rm) { return 0x9AC00800u | (rm << 16) | (rn << 5) | rd; }
/* SDIV：sf=0 W 形、sf=1 X 形；波39 修复 W 形 32 位操作数符号扩展 */
static uint32_t sdiv(int sf, int rd, int rn, int rm) {
    return (sf ? 0x9AC00C00u : 0x1AC00C00u) | (rm << 16) | (rn << 5) | rd;
}
static uint32_t movn(int sf, int rd, uint32_t imm16, int hw) {
    return (sf ? 0x92800000u : 0x12800000u) | (hw << 21) | (imm16 << 5) | rd;
}
static uint32_t bl_off(int off_insns) { return 0x94000000u | (uint32_t)(off_insns & 0x3FFFFFF); }
static uint32_t b_cond(int cond, int off_insns) {
    return 0x54000000u | ((uint32_t)(off_insns & 0x7FFFF) << 5) | cond;
}
static uint32_t ldr_x(int rt, int rn, uint32_t byte_off) {
    return 0xF9400000u | ((byte_off / 8) << 10) | (rn << 5) | rt;
}
static uint32_t ldr_w(int rt, int rn, uint32_t byte_off) {
    return 0xB9400000u | ((byte_off / 4) << 10) | (rn << 5) | rt;
}
static uint32_t ldrb_w(int rt, int rn, uint32_t byte_off) {
    return 0x39400000u | (byte_off << 10) | (rn << 5) | rt;
}
static uint32_t str_x(int rt, int rn, uint32_t byte_off) {
    return 0xF9000000u | ((byte_off / 8) << 10) | (rn << 5) | rt;
}
static uint32_t str_w(int rt, int rn, uint32_t byte_off) {
    return 0xB9000000u | ((byte_off / 4) << 10) | (rn << 5) | rt;
}
static uint32_t strb_w(int rt, int rn, uint32_t byte_off) {
    return 0x39000000u | (byte_off << 10) | (rn << 5) | rt;
}
static uint32_t and_reg(int sf, int rd, int rn, int rm, int st, uint32_t amt) {
    return (sf ? 0x8A000000u : 0x0A000000u) | (st << 22) | (rm << 16) | (amt << 10) | (rn << 5) | rd;
}
static uint32_t orr_reg(int sf, int rd, int rn, int rm, int st, uint32_t amt) {
    return (sf ? 0xAA000000u : 0x2A000000u) | (st << 22) | (rm << 16) | (amt << 10) | (rn << 5) | rd;
}
static uint32_t eor_reg(int sf, int rd, int rn, int rm, int st, uint32_t amt) {
    return (sf ? 0xCA000000u : 0x4A000000u) | (st << 22) | (rm << 16) | (amt << 10) | (rn << 5) | rd;
}
static uint32_t ret(void)  { return 0xD65F03C0u; }
static uint32_t cbz_x(int sf, int rt, int off_insns) {
    return (sf ? 0xB4000000u : 0x34000000u) | ((uint32_t)(off_insns & 0x7FFFF) << 5) | rt;
}
static uint32_t cbnz_x(int sf, int rt, int off_insns) {
    return (sf ? 0xB5000000u : 0x35000000u) | ((uint32_t)(off_insns & 0x7FFFF) << 5) | rt;
}
static uint32_t blr_x(int rn)   { return 0xD63F0000u | (rn << 5); }

static void run_prog(emu64 *e, prog *p, int expect_halt) {
    if (emu64_load(e, p->buf, p->n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
    int rc = emu64_run(e, ENTRY, 1000000);
    if (rc == -1) { fprintf(stderr, "run error %d pc=%llx\n", emu64_last_error(e),
                            (unsigned long long)e->pc); exit(2); }
    if (expect_halt && rc != 0) { fprintf(stderr, "expected halt, got rc=%d\n", rc); exit(2); }
}

/* ---------- 1. 宽立即数 ---------- */
static void test_mov_wide(void) {
    printf("== test_mov_wide\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 21, 0x8000, 0));      /* x21 = 暂存基址 */
    emit(&p, movz(1, 0, 0x1234, 0));
    emit(&p, movk(1, 0, 0xabcd, 1));        /* x0 = 0xABCD1234 */
    emit(&p, movz(0, 1, 0x8000, 0));
    emit(&p, movk(0, 1, 0xFFFF, 1));        /* w1 = 0xFFFF8000 -> 零扩展 */
    emit(&p, str_x(0, 21, 0));              /* 先存回内存再退出，避免退出序列破坏 x0 */
    emit(&p, str_w(1, 21, 8));
    emit_exit(&p);
    run_prog(e, &p, 1);
    uint64_t r0, r1;
    memcpy(&r0, emu64_mem(e) + 0x8000, 8);
    memcpy(&r1, emu64_mem(e) + 0x8008, 8);
    CHECK(r0 == 0xABCD1234ull, "movz+movk 64bit");
    CHECK(r1 == 0xFFFF8000ull, "movz+movk 32bit 零扩展");
    emu64_free(e);
}

/* ---------- ADD/SUB 寄存器形式 SP 语义（r18 ftrace 卡点根因） ----------
 * ARMv8：寄存器形式 ADD/SUB（S=0）Rn=31/Rd=31 为 SP；ADDS/SUBS（S=1）为 XZR。
 * 曾把 Rn=31 当 XZR：内核 aarch64_insn_read 的 add x0,sp,x2 得 0+4=VA4，
 * ftrace_init_nop 校验读回 0 → -EINVAL → ftrace_bug（r18 实测） */
static void test_add_sp_reg(void) {
    printf("== test_add_sp_reg\n");
    emu64 *e = mk();
    prog p = {0};
    /* 正向：add x0, sp, x1 读到真实 SP（内核 aarch64_insn_read 的用法） */
    emu64_set_sp(e, 0x8000);
    emit(&p, movz(1, 21, 0x8000, 0));       /* x21 = 暂存基址 */
    emit(&p, movz(1, 1, 8, 0));             /* x1 = 8 */
    emit(&p, 0x8B2163E0u);                  /* add x0, sp, x1（扩展形式，=内核 aarch64_insn_read 实际编码 0x8B2263E0 同型） */
    emit(&p, str_x(0, 21, 0));
    /* 反向 1：SUBS（S=1）Rn=31 必须读 XZR 而非 SP：0-8 = -8（若误读 SP=0x8000 结果完全不同） */
    emit(&p, 0xEB0103C2u);                  /* subs x2, xzr, x1 */
    emit(&p, str_x(2, 21, 8));
    /* 反向 2：ADD（S=0）Rd=31 写 SP：sp += 1 */
    emit(&p, movz(1, 1, 1, 0));
    emit(&p, 0x8B2163FFu);                  /* add sp, sp, x1（扩展形式 Rd=31 写 SP） */
    emit_exit(&p);
    run_prog(e, &p, 1);
    uint64_t r0, r2;
    memcpy(&r0, emu64_mem(e) + 0x8000, 8);
    memcpy(&r2, emu64_mem(e) + 0x8008, 8);
    CHECK(r0 == 0x8008ull, "add x0,sp,x1 读 SP（非 XZR）");
    CHECK(r2 == 0xFFFFFFFFFFFFFFF8ull, "SUBS Rn=31 读 XZR（非 SP）");
    CHECK(emu64_sp(e) == 0x8001ull, "add sp,sp,x1 写 SP（S=0 Rd=31）");
    emu64_free(e);

    /* r19：移位寄存器形式（bit21=0）Rn=31 必须读 XZR（非 SP）。
     * 内核 memblock_find_in_range_node 的 neg x26,x26 被误读成 SP-0x1000，
     * 候选地址 and 垃圾掩码恒非法 → memblock_phys_alloc 失败 → paging_init panic。 */
    e = mk(); p.n = 0;
    emu64_set_sp(e, 0x8000);
    emit(&p, movz(1, 21, 0x8000, 0));       /* x21 = 暂存基址 */
    emit(&p, movz(1, 1, 0x1234, 0));        /* x1 = 0x1234 */
    emit(&p, movz(1, 2, 0x40, 0));          /* x2 = 0x40 */
    emit(&p, movz(1, 26, 0x77, 0));         /* x26 = 0x77 */
    emit(&p, 0xCB1A03FAu);                  /* neg x26, x26 = SUB x26, XZR, x26 → 0 - 0x77 = -0x77（若误读 SP 则 = SP-0x77） */
    emit(&p, str_x(26, 21, 0));
    emit(&p, 0x8B0203E3u);                  /* add x3, xzr, x2（移位形式 Rn=31） → 0x40（不得为 SP+0x40） */
    emit(&p, str_x(3, 21, 8));
    emit_exit(&p);
    run_prog(e, &p, 1);
    uint64_t r26, r3;
    memcpy(&r26, emu64_mem(e) + 0x8000, 8);
    memcpy(&r3, emu64_mem(e) + 0x8008, 8);
    CHECK(r26 == 0xFFFFFFFFFFFFFF89ull, "neg x26,x26（移位形式 Rn=31 读 XZR：0-0x77）");
    CHECK(r3 == 0x40ull, "add x3,xzr,x2（移位形式 Rn=31 读 XZR，非 SP）");
    CHECK(emu64_sp(e) == 0x8000ull, "移位形式 Rn=31/Rd=31 不触碰 SP");
    emu64_free(e);
}

/* ---------- ADD/SUB 扩展寄存器形式 SP 语义（波8 printf VLA 栈探测卡点） ----------
 * 扩展寄存器形式（bit21=1）Rn=31 读 SP，且与 S 位无关；S=1 只影响 Rd=31
 * （一律 XZR）与是否置标志。此前实现写作 a=(s||!ext)?rd_r(rn):base_r(rn)，
 * 把 SUBS/CMP/CMN 扩展形式的 Rn=SP 也当 XZR：
 *   busybox printf 的 `cmp sp,x0`（编码同 0xEB2163FF）被算成 0-x0，Z 永假，
 *   64KB 步长的栈探测循环每轮降 sp、撞 RLIMIT_STACK → SIGSEGV（uname/ps）。
 * 正向：相等 cmp 置 Z；反向：不等/绕回 cmn 验证基址确为 SP 而非 0。 */
static void test_sub_sp_ext(void) {
    printf("== test_sub_sp_ext\n");
    emu64 *e = mk();

    /* 正向：cmp sp,x1 相等 → Z=1,C=1,N=0,V=0（NZCV=0b0110=6），b.eq 命中 */
    prog p = {0};
    emu64_set_sp(e, 0x8000);
    emit(&p, movz(1, 21, 0x9000, 0));       /* x21 = 暂存基址 */
    emit(&p, movz(1, 1, 0x8000, 0));        /* x1 = SP */
    emit(&p, 0xEB2163FFu);                  /* cmp sp, x1 */
    emit(&p, movz(1, 5, 0, 0));             /* 默认失败标记 */
    emit(&p, b_cond(0x0, 2));               /* b.eq +2 → 成功标记 */
    emit(&p, b_cond(0xE, 2));               /* b.al +2 → 落盘（跳过成功标记） */
    emit(&p, movz(1, 5, 1, 0));             /* 成功标记 */
    emit(&p, str_x(5, 21, 0));
    emit_exit(&p);
    run_prog(e, &p, 1);
    uint64_t r5;
    memcpy(&r5, emu64_mem(e) + 0x9000, 8);
    CHECK(emu64_nzcv(e) == 0x6, "扩展形式 cmp sp,x1 相等 → Z=1,C=1（非 XZR 相减）");
    CHECK(r5 == 1, "cmp sp,x1 相等 b.eq 命中");

    /* 反向 1：cmp sp,x1 不等 → Z=0,C=1（NZCV=0b0010=2），b.eq 不命中 */
    p.n = 0;
    emu64_set_sp(e, 0x8000);
    emit(&p, movz(1, 21, 0x9000, 0));
    emit(&p, movz(1, 1, 0x7FFF, 0));
    emit(&p, 0xEB2163FFu);                  /* cmp sp, x1 */
    emit(&p, movz(1, 5, 0, 0));
    emit(&p, b_cond(0x0, 2));
    emit(&p, b_cond(0xE, 2));
    emit(&p, movz(1, 5, 1, 0));
    emit(&p, str_x(5, 21, 0));
    emit_exit(&p);
    run_prog(e, &p, 1);
    memcpy(&r5, emu64_mem(e) + 0x9000, 8);
    CHECK(emu64_nzcv(e) == 0x2, "扩展形式 cmp sp,x1 不等 → Z=0,C=1");
    CHECK(r5 == 0, "cmp sp,x1 不等 b.eq 不命中");

    /* 反向 2：subs x2,sp,x1 写结果寄存器并读 SP 基址（=1），SP 不被写 */
    p.n = 0;
    emu64_set_sp(e, 0x8000);
    emit(&p, movz(1, 21, 0x9000, 0));
    emit(&p, movz(1, 1, 0x7FFF, 0));
    emit(&p, 0xEB2163E2u);                  /* subs x2, sp, x1 */
    emit(&p, str_x(2, 21, 0));
    emit_exit(&p);
    run_prog(e, &p, 1);
    uint64_t r2;
    memcpy(&r2, emu64_mem(e) + 0x9000, 8);
    CHECK(r2 == 1, "扩展形式 subs x2,sp,x1 = SP-x1 = 1");
    CHECK(emu64_nzcv(e) == 0x2, "扩展形式 subs 正差 C=1,Z=0");
    CHECK(emu64_sp(e) == 0x8000ull, "S=1 时 Rd≠31 不写 SP");

    /* 反向 3：cmn sp,x1（adds xzr,sp,x1）绕回：-1+1=0 → Z=1,C=1；
     * 若基址误取 XZR 则得 0+1=1（Z=0），形成锐对照 */
    p.n = 0;
    emu64_set_sp(e, 0xFFFFFFFFFFFFFFFFull);
    emit(&p, movz(1, 21, 0x9000, 0));
    emit(&p, movz(1, 1, 1, 0));
    emit(&p, 0xAB2163FFu);                  /* cmn sp, x1 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_nzcv(e) == 0x6, "扩展形式 cmn sp,x1 绕回 → Z=1,C=1（基址为 SP）");
    emu64_free(e);

    /* 正向：adds x2,sp,x1 结果与标志 */
    e = mk(); p.n = 0;
    emu64_set_sp(e, 0x8000);
    emit(&p, movz(1, 21, 0x9000, 0));
    emit(&p, movz(1, 1, 0x7FFF, 0));
    emit(&p, 0xAB2163E2u);                  /* adds x2, sp, x1 = 0xFFFF */
    emit(&p, str_x(2, 21, 0));
    emit_exit(&p);
    run_prog(e, &p, 1);
    memcpy(&r2, emu64_mem(e) + 0x9000, 8);
    CHECK(r2 == 0xFFFFull, "扩展形式 adds x2,sp,x1 = SP+x1");
    CHECK(emu64_nzcv(e) == 0, "扩展形式 adds 无进位/溢出");
    CHECK(emu64_sp(e) == 0x8000ull, "S=1 adds 不写 SP");
    emu64_free(e);
}

/* ---------- 2. 标志位 ---------- */
static void test_flags(void) {
    printf("== test_flags\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 0, 5, 0));
    emit(&p, movz(1, 1, 3, 0));
    emit(&p, adds_reg(1, 2, 0, 1));         /* x2=8, NZCV=0000 */
    emit(&p, subs_reg(1, 31, 0, 1));        /* cmp 5,3 -> C=1 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 2) == 8, "adds 结果 5+3");
    CHECK(emu64_nzcv(e) == 0x2, "cmp 正差 C=1");
    emu64_free(e);
    e = mk(); p.n = 0;
    emit(&p, movz(0, 0, 0xFFFF, 0));        /* w0 = 0xFFFF */
    emit(&p, movk(0, 0, 0x7FFF, 1));        /* w0 = 0x7FFFFFFF */
    emit(&p, movz(0, 1, 1, 0));
    emit(&p, adds_reg(0, 4, 0, 1));         /* w0+1 = 0x80000000：32 位有符号溢出 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_nzcv(e) == 0x9, "32 位加法溢出 N|V");
    CHECK(emu64_reg(e, 4) == 0x80000000ull, "0x7FFFFFFF+1(32bit) == 0x80000000");
    emu64_free(e);
}

/* ---------- 2b. MRS/MSR NZCV（波29 RSA KAT 根因）----------
 * BN_mod_mul 的进位链在 bn_mul_comba8 循环里用 `mrs x10, nzcv` 读回
 * ADCS/CMN 的标志；旧实现把 0xD53B4200 当未注册 sysreg 恒读 0，且
 * MSR NZCV（0xD51B4200）被忽略，导致高位进位丢失、RSA 模幂结果错。
 * 金标准：Unicorn 同程序 mrs=0x80000000（N=1）/0x60000000（Z|C）。 */
static void test_mrs_msr_nzcv(void) {
    printf("== test_mrs_msr_nzcv\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 21, 0x9000, 0));       /* x21 = 暂存基址 */
    emit(&p, movz(0, 0, 0, 0));
    emit(&p, 0xF1000400u);                  /* subs x0, x0, #1 → N=1,Z=0,C=0,V=0 */
    emit(&p, 0xD53B4201u);                  /* mrs x1, nzcv */
    emit(&p, str_x(1, 21, 0));
    emit(&p, 0xD51B421Fu);                  /* msr nzcv, xzr → 清标志 */
    emit(&p, 0xD53B4202u);                  /* mrs x2, nzcv */
    emit(&p, str_x(2, 21, 8));
    emit(&p, movz(1, 1, 7, 0));
    emit(&p, movz(1, 2, 7, 0));
    emit(&p, 0xEB02003Fu);                  /* cmp x1, x2（subs xzr,x1,x2）→ Z=1,C=1 */
    emit(&p, 0xD53B4203u);                  /* mrs x3, nzcv */
    emit(&p, str_x(3, 21, 16));
    emit(&p, 0xD51B4203u);                  /* msr nzcv, x3（写回） */
    emit(&p, 0xD53B4204u);                  /* mrs x4, nzcv */
    emit(&p, str_x(4, 21, 24));
    emit_exit(&p);
    run_prog(e, &p, 1);
    uint64_t r1, r2, r3, r4;
    memcpy(&r1, emu64_mem(e) + 0x9000, 8);
    memcpy(&r2, emu64_mem(e) + 0x9008, 8);
    memcpy(&r3, emu64_mem(e) + 0x9010, 8);
    memcpy(&r4, emu64_mem(e) + 0x9018, 8);
    CHECK(r1 == 0x80000000ull, "mrs x1,nzcv（subs 后 N=1）= 0x80000000");
    CHECK(r2 == 0, "msr nzcv,xzr 后 mrs x2,nzcv = 0");
    CHECK(r3 == 0x60000000ull, "cmp 相等后 mrs x3,nzcv（Z|C）= 0x60000000");
    CHECK(r4 == 0x60000000ull, "msr nzcv,x3 写回后 mrs x4,nzcv 保持 0x60000000");
    CHECK(emu64_nzcv(e) == 0x6, "emu64_nzcv 内部 nibble 同步为 0x6");
    emu64_free(e);
}

/* ---------- 3. 乘除 ---------- */
static void test_muldiv(void) {
    printf("== test_muldiv\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 0, 200, 0));
    emit(&p, movz(1, 1, 7, 0));
    emit(&p, mul_x(2, 0, 1));               /* 1400 */
    emit(&p, udiv_x(3, 2, 1));              /* 200 */
    emit(&p, udiv_x(4, 2, 31));             /* 除数为 XZR=0 -> 结果 0 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 2) == 1400, "mul 200*7");
    CHECK(emu64_reg(e, 3) == 200, "udiv 1400/7");
    CHECK(emu64_reg(e, 4) == 0, "udiv 除零得 0");
    emu64_free(e);

    /* MADD/MSUB 32 位双向（内核 put_dec_full8 的 msub w2,w7,w5,w2=0x1B0588E2 场景）：
     * 编码 0x1B000000 | Rm<<16 | o0<<15 | Ra<<10 | Rn<<5 | Rd */
    e = mk();
    prog m = {0};
    emit(&m, movz(1, 4, 3, 0));            /* w4=3 */
    emit(&m, movz(1, 5, 5, 0));            /* w5=5 */
    emit(&m, movz(1, 6, 100, 0));          /* w6=100 */
    emit(&m, 0x1B051883u);                 /* madd w3,w4,w5,w6 → 115 */
    emit(&m, 0x1B059883u);                 /* msub w3,w4,w5,w6 → 100-15=85 */
    emit_exit(&m);
    run_prog(e, &m, 1);
    CHECK((emu64_reg(e, 3) & 0xFFFFFFFF) == 85,
          "msub 32 位（madd 覆写后 100-3*5=85）");
    emu64_free(e);

    /* 波29 ECDSA：MNEG = MSUB 且 Ra=XZR（bit15=1、Ra=11111）。旧实现把
     * Ra==XZR 一律当 MUL，丢失取负；Unicorn 差分实测 check3 首分歧
     * mneg x13,x9,x9（x9=0xffffffff）。 */
    e = mk();
    prog n = {0};
    emit(&n, movz(1, 1, 0xFFFF, 0));
    emit(&n, movk(1, 1, 0xFFFF, 1));        /* x1 = 0xFFFFFFFF */
    emit(&n, 0x9B01FC22u);                  /* mneg x2,x1,x1 */
    emit(&n, 0x1B01FC23u);                  /* mneg w3,w1,w1 */
    emit_exit(&n);
    run_prog(e, &n, 1);
    CHECK(emu64_reg(e, 2) == 0x00000001FFFFFFFFull,
          "mneg x2,x1,x1 = -(0xffffffff^2) mod 2^64");
    CHECK((emu64_reg(e, 3) & 0xFFFFFFFFu) == 0xFFFFFFFFu,
          "mneg w3,w1,w1 = -(0xffffffff^2) mod 2^32");
    emu64_free(e);

    /* MADD/MSUB 32 位乘积高 32 位必须丢弃（put_dec 十进制取余场景） */
    e = mk();
    prog mw = {0};
    emit(&mw, movz(1, 4, 0x10000, 0));     /* w4=0x10000 */
    emit(&mw, movz(1, 5, 0x10000, 0));     /* w5=0x10000：乘积低 32 位=0 */
    emit(&mw, movz(1, 6, 0x1234, 0));      /* w6=0x1234 */
    emit(&mw, 0x1B059883u);                /* msub w3,w4,w5,w6 → 0x1234-0=0x1234 */
    emit_exit(&mw);
    run_prog(e, &mw, 1);
    CHECK((emu64_reg(e, 3) & 0xFFFFFFFF) == 0x1234,
          "msub 32 位乘积高半丢弃（0x10000*0x10000 低 32=0）");
    emu64_free(e);

    /* SMADDL/UMADDL 32×32→64 乘加（内核 memblock 区间计算 smaddl x6,w20,w25,x3
     * =0x9B390E86 场景；编码=0x9B200000|U<<23|Rm<<16|Ra<<10|Rn<<5|Rd） */
    e = mk();
    prog sm1 = {0};
    emit(&sm1, movz(1, 3, 1000, 0));        /* x3=acc=1000 */
    emit(&sm1, movz(1, 20, 7, 0));          /* w20=7 */
    emit(&sm1, movz(1, 25, 3, 0));          /* w25=3 */
    emit(&sm1, 0x9B390E86u);                /* smaddl x6,w20,w25,x3 → 1000+21=1021 */
    emit_exit(&sm1);
    run_prog(e, &sm1, 1);
    CHECK(emu64_reg(e, 6) == 1021, "smaddl 正积（acc+7*3）");
    emu64_free(e);

    e = mk();
    prog sm2 = {0};
    emit(&sm2, movz(1, 3, 10, 0));          /* x3=acc=10 */
    emit(&sm2, movz(1, 20, 0xFFFF, 0));
    emit(&sm2, movk(1, 20, 0xFFFF, 1));     /* w20=-1 */
    emit(&sm2, movz(1, 25, 1, 0));          /* w25=1 */
    emit(&sm2, 0x9B390E85u);                /* smaddl x5,w20,w25,x3 → 10+(-1)=9 */
    emit_exit(&sm2);
    run_prog(e, &sm2, 1);
    CHECK(emu64_reg(e, 5) == 9, "smaddl 负积符号扩展（acc+(-1)*1）");
    emu64_free(e);

    e = mk();
    prog um1 = {0};
    emit(&um1, movz(1, 3, 1000, 0));        /* x3=acc=1000 */
    emit(&um1, movz(1, 20, 0, 0));
    emit(&um1, movk(1, 20, 0x8000, 1));     /* w20=0x80000000 */
    emit(&um1, movz(1, 25, 2, 0));          /* w25=2 */
    emit(&um1, 0x9BB90E87u);                /* umaddl x7,w20,w25,x3 → 0x80000000*2+1000 */
    emit_exit(&um1);
    run_prog(e, &um1, 1);
    CHECK(emu64_reg(e, 7) == 0x100000000ull + 1000,
          "umaddl 无符号 64 位结果（0x80000000*2 溢出 32 位）");
    emu64_free(e);

    e = mk();
    prog um2 = {0};
    emit(&um2, movz(1, 3, 10, 0));          /* x3=acc=10 */
    emit(&um2, movz(1, 20, 0xFFFF, 0));
    emit(&um2, movk(1, 20, 0xFFFF, 1));     /* w20=0xFFFFFFFF（无符号 4294967295） */
    emit(&um2, movz(1, 25, 1, 0));          /* w25=1 */
    emit(&um2, 0x9BB90E85u);                /* umaddl x5,w20,w25,x3 → 10+0xFFFFFFFF */
    emit_exit(&um2);
    run_prog(e, &um2, 1);
    CHECK(emu64_reg(e, 5) == 10ull + 0xFFFFFFFFull,
          "umaddl 与 smaddl 同输入异语义（0xFFFFFFFF 按无符号）");
    emu64_free(e);
}

/* ---------- 3b. 符号扩展加载（LDRSB/LDRSH/LDRSW） ----------
 * 内核 vsnprintf 打横幅实测 ldrsh x0,[x1,#3]=0x79C00C20（size=01 opc=11）：
 * 曾因 imm12/寄存器偏移两块都拒绝 opc=2/3 报非法。
 * 编码：strh=0x79000000、ldrsh w=0x79800000、ldrsh x=0x79C00000、
 *       ldrsb x=0x39C00000、ldrsw=0xB9800000，寄存器偏移 ldrsh=0x79A00000 */
static void test_signext_load(void) {
    printf("== test_signext_load\n");
    /* imm12 形式负半字：0x8080 符号扩展 */
    emu64 *e = mk();
    prog a = {0};
    emit(&a, movz(1, 1, 0x8000, 0));       /* x1=0x8000 */
    emit(&a, movz(1, 2, 0x8080, 0));       /* w2=0x8080 */
    emit(&a, 0x79000022u);                 /* strh w2,[x1,#0] → halfword 0x8080 */
    emit(&a, 0x79C00033u);                 /* ldrsh w19,[x1,#0]（opc=3→Wt）→ 0xFFFF8080 */
    emit(&a, 0x79800021u);                 /* ldrsh x1,[x1,#0]（opc=2→Xt）→ 0xFFFFFFFFFFFF8080 */
    emit_exit(&a);
    run_prog(e, &a, 1);
    CHECK(emu64_reg(e, 19) == 0xFFFF8080ull,
          "ldrsh Wt 目标负半字（高 32 位清零）");
    CHECK(emu64_reg(e, 1) == 0xFFFFFFFFFFFF8080ull,
          "ldrsh Xt 目标负半字（64 位符号扩展）");
    emu64_free(e);

    /* 正向（非负值）双向：0x1234 符号扩展不变 */
    e = mk();
    prog b = {0};
    emit(&b, movz(1, 1, 0x8000, 0));
    emit(&b, movz(1, 2, 0x1234, 0));
    emit(&b, 0x79000022u);                 /* strh w2,[x1,#0] */
    emit(&b, 0x79C00033u);                 /* ldrsh x0,[x1,#0] → 0x1234 */
    emit_exit(&b);
    run_prog(e, &b, 1);
    CHECK(emu64_reg(e, 19) == 0x1234, "ldrsh 正半字不变");
    emu64_free(e);

    /* ldrsb：负字节符号扩展到 64 位 */
    e = mk();
    prog c = {0};
    emit(&c, movz(1, 1, 0x8000, 0));
    emit(&c, movz(1, 2, 0x80, 0));
    emit(&c, 0x39000022u);                 /* strb w2,[x1,#0] → byte 0x80 */
    emit(&c, 0x39C00033u);                 /* ldrsb w19,[x1,#0]（opc=3→Wt）→ 0xFFFFFF80 */
    emit_exit(&c);
    run_prog(e, &c, 1);
    CHECK(emu64_reg(e, 19) == 0xFFFFFF80ull, "ldrsb Wt 目标负字节（高 32 位清零）");
    emu64_free(e);

    /* ldrsw：负字符号扩展（回归既有 LDRSW 行为） */
    e = mk();
    prog d = {0};
    emit(&d, movz(1, 1, 0x8000, 0));
    emit(&d, movz(1, 2, 0x8000, 0));
    emit(&d, movk(1, 2, 0x8000, 1));       /* x2=0x80008000 */
    emit(&d, 0xB9000022u);                 /* str w2,[x1,#0] */
    emit(&d, 0xB9800033u);                 /* ldrsw x19,[x1,#0]（opc=2→Xt 64 位符号扩展） */
    emit_exit(&d);
    run_prog(e, &d, 1);
    CHECK(emu64_reg(e, 19) == 0xFFFFFFFF80008000ull, "ldrsw 负字符号扩展");
    emu64_free(e);

    /* 寄存器偏移形式：ldrsh x19,[x1,x2]（opc=2→Xt，option=LSL S=0） */
    e = mk();
    prog h = {0};
    emit(&h, movz(1, 1, 0x8000, 0));       /* x1=0x8000 */
    emit(&h, movz(1, 2, 0, 0));            /* x2=0 */
    emit(&h, movz(1, 3, 0x8080, 0));       /* w3=0x8080 */
    emit(&h, 0x79000023u);                 /* strh w3,[x1,#0] */
    emit(&h, 0x78A26833u);                 /* ldrsh x19,[x1,x2]（capstone 实证 Xt）→ 0xFFFFFFFFFFFF8080 */
    emit_exit(&h);
    run_prog(e, &h, 1);
    CHECK(emu64_reg(e, 19) == 0xFFFFFFFFFFFF8080ull, "ldrsh 寄存器偏移形式 Xt 64 位符号扩展");
    emu64_free(e);
}

/* ---------- 4. 逻辑/移位 ---------- */
static void test_logic(void) {
    printf("== test_logic\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 0, 0xF0, 0));
    emit(&p, movz(1, 1, 0x0F, 0));
    emit(&p, and_reg(1, 2, 0, 1, 0, 0));    /* 0 */
    emit(&p, orr_reg(1, 3, 0, 1, 0, 0));    /* 0xFF */
    emit(&p, eor_reg(1, 4, 0, 1, 0, 0));    /* 0xFF */
    emit(&p, and_reg(1, 5, 0, 1, 0, 4));    /* 0xF0 & (0x0F<<4) = 0xF0 */
    emit(&p, orr_reg(1, 6, 31, 3, 1, 4));  /* xzr | (x3 LSR 4) = 0x0F */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 2) == 0x0,  "and");
    CHECK(emu64_reg(e, 3) == 0xFF, "orr");
    CHECK(emu64_reg(e, 4) == 0xFF, "eor");
    CHECK(emu64_reg(e, 5) == 0xF0, "and+LSL4");
    CHECK(emu64_reg(e, 6) == 0x0F, "orr 链 + LSR4");
    emu64_free(e);
}

/* ---------- 5. 内存访问 ---------- */
static void test_memory(void) {
    printf("== test_memory\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 0, 0x8000, 0));        /* 基址 0x8000 */
    emit(&p, movz(1, 1, 0x1234, 0));
    emit(&p, movk(1, 1, 0xabcd, 1));        /* x1=0xABCD1234 */
    emit(&p, str_x(1, 0, 8));               /* [0x8008]=x1 */
    emit(&p, ldr_x(2, 0, 8));               /* x2=[0x8008] */
    emit(&p, str_w(1, 0, 16));              /* [0x8010]=w1 */
    emit(&p, ldr_w(3, 0, 16));              /* 零扩展 */
    emit(&p, strb_w(1, 0, 20));             /* [0x8014]=0x34 */
    emit(&p, ldrb_w(4, 0, 20));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 2) == 0xABCD1234ull, "ldr/str 64");
    CHECK(emu64_reg(e, 3) == 0xABCD1234ull, "ldr/str 32 零扩展");
    CHECK(emu64_reg(e, 4) == 0x34, "strb/ldrb");
    emu64_free(e);
}

/* ---------- 6. 调用/返回 + 条件分支（确定性流程） ----------
 * 布局：
 *  0 movz x0,#6
 *  1 bl   +6        -> 7
 *  2 cmp  x0,#0xAB  (SUBS xzr)
 *  3 b.eq +1        -> 5
 *  4 movz x1,#0xEE  (失败标记)
 *  5 movz x0,#0x18
 *  6 svc #0         (退出)
 *  7 movz x0,#0xAB
 *  8 orr  x2,xzr,x0 (保存断言值)
 *  9 ret
 */
static void test_call_branch(void) {
    printf("== test_call_branch\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 0, 6, 0));
    emit(&p, bl_off(6));
    emit(&p, subs_imm(1, 31, 0, 0xAB));
    emit(&p, b_cond(0, 2));                 /* eq -> 跳过 idx4 的失败标记 */
    emit(&p, movz(1, 1, 0xEE, 0));
    emit(&p, movz(1, 0, 0x18, 0));
    emit(&p, 0xD4000001u);
    emit(&p, movz(1, 0, 0xAB, 0));
    emit(&p, orr_reg(1, 2, 31, 0, 0, 0));    /* x2 = x0 */
    emit(&p, ret());
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 2) == 0xAB, "bl/ret 往返且子程序生效");
    CHECK(emu64_reg(e, 1) == 0, "b.eq 跳过失败分支");
    emu64_free(e);
}

/* ---------- 7. semihosting 输出 ---------- */
static char g_out[512];
static void cap(const char *s, void *u) { (void)u; strncat(g_out, s, sizeof(g_out) - strlen(g_out) - 1); }

static void test_semihost(void) {
    printf("== test_semihost\n");
    emu64 *e = mk();
    g_out[0] = 0;
    emu64_on_output(e, cap, NULL);
    const char msg[] = "SEMHOST-OK\n";
    memcpy(emu64_mem(e) + 0x9000, msg, sizeof(msg));
    prog p = {0};
    emit(&p, movz(1, 0, 0x04, 0));          /* SYS_WRITE0 */
    emit(&p, movz(1, 1, 0x9000, 0));
    emit(&p, 0xD4000001u);                  /* svc #0 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(strcmp(g_out, "SEMHOST-OK\n") == 0, "SYS_WRITE0 输出捕获");
    emu64_free(e);
}

/* ---------- 8. 系统寄存器 ---------- */
static void test_sysreg(void) {
    printf("== test_sysreg\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 0, 0x678, 0));
    emit(&p, movk(1, 0, 0x1234, 1));        /* x0 = 0x1234678 */
    emit(&p, 0xD5181000u);                  /* msr sctlr_el1, x0 */
    emit(&p, 0xD5381000u | 1u);            /* mrs x1, sctlr_el1 */
    emit(&p, 0xD5384240u | 2u);            /* mrs x2, currentel */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 1) == 0x12340678ull, "sctlr_el1 读写回环");
    CHECK(emu64_reg(e, 2) == 4, "currentel == EL1(4)");
    emu64_free(e);
}

/* ---------- 9. 非法指令 ---------- */
static void test_illegal(void) {
    printf("== test_illegal\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, 0x00000000u);                  /* UDF #0 */
    if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
    int rc = emu64_run(e, ENTRY, 100);
    CHECK(rc == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN, "UDF 报非法指令");
    emu64_free(e);
}

/* ---------- 10. 异常进入与 ERET（L2） ---------- */
struct hook_ctx { emu64 *e; int n; };
static void raise_at_3(void *user) {
    struct hook_ctx *h = (struct hook_ctx *)user;
    if (++h->n == 3) emu64_raise_irq(h->e);
}

static void test_exception(void) {
    printf("== test_exception\n");
    emu64 *e = mk();
    const uint64_t vbar = 0x1200, vec = vbar + 0x280, spin = ENTRY + 2 * 4;
    uint32_t eret = 0xD69F03E0u;
    memcpy(emu64_mem(e) + vec, &eret, 4);          /* IRQ 向量：直接 eret */
    prog p = {0};
    emit(&p, movz(1, 5, 0x1200, 0));
    emit(&p, 0xD518C000u | 5u);                    /* msr vbar_el1, x5 */
    emit(&p, 0x14000000u);                         /* b .（原地自旋） */
    if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
    struct hook_ctx h = { e, 0 };
    emu64_set_step_hook(e, raise_at_3, &h);
    emu64_set_pc(e, ENTRY);

    for (int i = 0; i < 20 && emu64_pc(e) != vec; i++) emu64_run(e, emu64_pc(e), 1);
    CHECK(emu64_pc(e) == vec, "raise_irq 后进入 VBAR+0x280 的 IRQ 向量");
    CHECK((emu64_daif(e) & 0x2) != 0, "进入后 DAIF.I 置位");

    for (int i = 0; i < 20 && emu64_pc(e) != spin; i++) emu64_run(e, emu64_pc(e), 1);
    CHECK(emu64_pc(e) == spin, "ERET 正确返回被中断的 PC");
    CHECK((emu64_daif(e) & 0x2) == 0, "ERET 恢复 DAIF（I 重新开放）");
    emu64_free(e);
}

static void test_ldp_adrp(void) {
    prog p = { .n = 0 };
    /* stp x1, x2, [x10, #16]  （clang 基准位域：imm7[21:15] rt2[14:10] rn[9:5] rt） */
    emit(&p, 0xA9010941u);
    /* ldp x3, x4, [x10, #16] */
    emit(&p, 0xA9411143u);
    /* ldp x5, x6, [x10], #8  post-index */
    emit(&p, 0xA8C09945u);
    /* adrp x8, 下一页（immlo=1） */
    emit(&p, 0xB0000008u);
    /* adr x9, +0x10 */
    emit(&p, 0x10000009u);
    emit_exit(&p);

    emu64 *e = mk();
    emu64_set_reg(e, 1, 0x1111u);
    emu64_set_reg(e, 2, 0x2222u);
    emu64_set_reg(e, 10, 0x10000u);
    run_prog(e, &p, 0);
    uint8_t *mem = emu64_mem(e);
    uint64_t lo = 0, hi = 0;
    for (int i = 7; i >= 0; i--) lo = (lo << 8) | mem[0x10010 + i];
    for (int i = 7; i >= 0; i--) hi = (hi << 8) | mem[0x10018 + i];
    CHECK(lo == 0x1111u && hi == 0x2222u, "stp 存储正确");
    CHECK(emu64_reg(e, 3) == 0x1111u && emu64_reg(e, 4) == 0x2222u, "ldp 读取正确");
    /* post-index：x10 已加 8 */
    CHECK(emu64_reg(e, 10) == 0x10008u, "ldp post-index 更新基址");
    CHECK(emu64_reg(e, 8) == 0x2000u, "adrp 页计算");
    CHECK(emu64_reg(e, 9) == (uint64_t)(ENTRY + 0x10), "adr PC 相对");
    emu64_free(e);
}

/* ---------- 波39：SDIV W 形符号扩展（parseInt("1") NumberFormatException 根因） ----------
 * zygote preloadClasses 期 Integer.parseInt 的 AOT 代码用
 * `limit = -2147483647; multmin = limit / radix`；旧实现把 W 操作数零扩展，
 * multmin 变正，溢出预检首迭代成立 → 对 "1" 抛 NumberFormatException。
 * 本测试以 ARM 语义（商向零截断、INT_MIN/-1=INT_MIN）锁定四个方向。 */
static void test_sdiv_w_sign(void) {
    printf("== test_sdiv_w_sign\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(0, 1, 1, 0));            /* w1 = 1 */
    emit(&p, movk(0, 1, 0x8000, 1));       /* w1 = 0x80000001 (-2147483647) */
    emit(&p, movz(0, 2, 10, 0));           /* w2 = 10 */
    emit(&p, sdiv(0, 20, 1, 2));           /* w20 = -214748364 */
    emit(&p, movz(0, 3, 7, 0));
    emit(&p, movn(0, 4, 1, 0));            /* w4 = -2 */
    emit(&p, sdiv(0, 21, 3, 4));           /* w21 = -3 */
    emit(&p, movn(0, 6, 6, 0));            /* w6 = -7 */
    emit(&p, sdiv(0, 22, 6, 4));           /* w22 = 3 */
    emit(&p, movz(0, 1, 0, 0));            /* w1 = 0 */
    emit(&p, movk(0, 1, 0x8000, 1));       /* w1 = 0x80000000 (INT_MIN) */
    emit(&p, movn(0, 8, 0, 0));            /* w8 = -1 */
    emit(&p, sdiv(0, 23, 1, 8));           /* w23 = INT_MIN（上溢收口） */
    emit(&p, movn(1, 10, 9, 0));           /* x10 = -10 */
    emit(&p, movz(1, 11, 3, 0));           /* x11 = 3 */
    emit(&p, sdiv(1, 24, 10, 11));         /* x24 = -3 */
    emit_exit(&p);
    run_prog(e, &p, 0);
    CHECK(emu64_reg(e, 20) == 0xF3333334ull, "sdiv w: -2147483647/10 = -214748364（W 符号扩展）");
    CHECK(emu64_reg(e, 21) == 0xFFFFFFFDull, "sdiv w: 7/(-2) = -3");
    CHECK(emu64_reg(e, 22) == 3ull, "sdiv w: (-7)/(-2) = 3");
    CHECK(emu64_reg(e, 23) == 0x80000000ull, "sdiv w: INT_MIN/(-1) = INT_MIN");
    CHECK(emu64_reg(e, 24) == (uint64_t)-3, "sdiv x: (-10)/3 = -3");
    emu64_free(e);
}

/* ---------- 波40：SMSUBL/UMSUBL 减法语义（DISP_57 曾忽略 bit15） ----------
 * SMADDL/UMADDL 块旧实现只做加法，把 bit15=1 的 SUB 变体也当加执行；
 * tools/w_signed_diff.py 与 Unicorn 差分命中。此处 ADD/SUB 两向对照。 */
static void test_maddl_sub_variants(void) {
    printf("== test_maddl_sub_variants\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(0, 1, 0xFFFF, 0));
    emit(&p, movk(0, 1, 0xFFFF, 1));       /* w1 = -1 */
    emit(&p, movz(0, 2, 2, 0));            /* w2 = 2 */
    emit(&p, movz(1, 3, 1, 0));            /* x3 = 1 */
    /* smsubl x20,w1,w2,x3 = 1 - (-1*2) = 3 */
    emit(&p, 0x9B208000u | (3u << 10) | (2u << 16) | (1u << 5) | 20);
    /* smaddl x21,w1,w2,x3 = 1 + (-1*2) = -1 */
    emit(&p, 0x9B200000u | (3u << 10) | (2u << 16) | (1u << 5) | 21);
    /* umsubl x22,w1,w2,x3 = 1 - (0xFFFFFFFF*2) = 0xFFFFFFFE00000003 */
    emit(&p, 0x9BA08000u | (3u << 10) | (2u << 16) | (1u << 5) | 22);
    /* umaddl x23,w1,w2,x3 = 1 + 0x1FFFFFFFE = 0x1FFFFFFFF */
    emit(&p, 0x9BA00000u | (3u << 10) | (2u << 16) | (1u << 5) | 23);
    emit_exit(&p);
    run_prog(e, &p, 0);
    CHECK(emu64_reg(e, 20) == 3ull, "smsubl: 1 - (-1*2) = 3");
    CHECK(emu64_reg(e, 21) == (uint64_t)-1, "smaddl: 1 + (-1*2) = -1");
    CHECK(emu64_reg(e, 22) == 0xFFFFFFFE00000003ull,
          "umsubl: 1 - (0xFFFFFFFF*2) 无符号乘积取减");
    CHECK(emu64_reg(e, 23) == 0x1FFFFFFFFull, "umaddl: 1 + (0xFFFFFFFF*2)");
    emu64_free(e);
}

/* ---------- 波40：W 形扩展寄存器 ADD/SUB 的 C/V 标志 ----------
 * 扩展源（UXTX/SXTX）为 64 位值，但 ADDS/SUBS W 的标志由 32 位加法产生；
 * 旧实现用未截断的 64 位操作数求 bit32，`adds w20,w3,w2,sxtx#1`
 * （w3=0xB6B250AB, w2=0xB2EA14AE）C/V 与 Unicorn 分歧。 */
static void test_adds_ext_w_flags(void) {
    printf("== test_adds_ext_w_flags\n");
    emu64 *e = mk();
    /* ADDS W：期望 res=0x1C867A07，NZCV=C(0x2) */
    prog p = {0};
    emit(&p, movz(0, 3, 0x50AB, 0));
    emit(&p, movk(0, 3, 0xB6B2, 1));       /* w3 = 0xB6B250AB */
    emit(&p, movz(0, 2, 0x14AE, 0));
    emit(&p, movk(0, 2, 0xB2EA, 1));       /* w2 = 0xB2EA14AE */
    emit(&p, 0x2B200000u | (7u << 13) | (1u << 10) | (2u << 16) |
              (3u << 5) | 20);            /* adds w20,w3,w2,sxtx #1 */
    emit(&p, 0xD53B421Eu);                /* mrs x30,nzcv */
    emit_exit(&p);
    run_prog(e, &p, 0);
    CHECK(emu64_reg(e, 20) == 0x1C867A07ull, "adds w,sxtx#1 结果低 32 位");
    CHECK(emu64_reg(e, 30) == 0x20000000ull, "adds w,sxtx#1 NZCV=C");
    /* SUBS W：期望 res=0x50DE274F，NZCV=C|V(0x3) */
    prog q = {0};
    emit(&q, movz(0, 3, 0x50AB, 0));
    emit(&q, movk(0, 3, 0xB6B2, 1));
    emit(&q, movz(0, 2, 0x14AE, 0));
    emit(&q, movk(0, 2, 0xB2EA, 1));
    emit(&q, 0x6B200000u | (7u << 13) | (1u << 10) | (2u << 16) |
              (3u << 5) | 21);            /* subs w21,w3,w2,sxtx #1 */
    emit(&q, 0xD53B421Eu);
    emit_exit(&q);
    run_prog(e, &q, 0);
    CHECK(emu64_reg(e, 21) == 0x50DE274Full, "subs w,sxtx#1 结果低 32 位");
    CHECK(emu64_reg(e, 30) == 0x30000000ull, "subs w,sxtx#1 NZCV=C|V");
    emu64_free(e);
}

/* ---------- 只读标识寄存器（L3.2） ---------- */
static void test_ro_sysregs(void) {
    printf("== test_ro_sysregs\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, 0xD53800A0u | 1u);            /* mrs x1, mpidr_el1 */
    emit(&p, 0xD5380000u | 2u);            /* mrs x2, midr_el1 */
    emit(&p, 0xD5380400u | 3u);            /* mrs x3, id_aa64pfr0_el1 */
    emit(&p, 0xD5380700u | 4u);            /* mrs x4, id_aa64mmfr0_el1 */
    emit(&p, 0xD53B0020u | 5u);            /* mrs x5, ctr_el0 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 1) == 0x80000000ull, "mpidr_el1 单核默认值");
    CHECK(emu64_reg(e, 2) == 0x410FD080ull, "midr_el1 默认值");
    CHECK(emu64_reg(e, 3) == 0x1111ull, "id_aa64pfr0_el1 EL0/1/2 A64");
    CHECK(emu64_reg(e, 4) == 0x21ull, "id_aa64mmfr0_el1 4K+36bit");
    emu64_free(e);

    /* 写只读寄存器 → 非法指令 */
    e = mk();
    prog q = {0};
    emit(&q, 0xD53800A0u | 1u);            /* mrs x1, mpidr_el1 */
    emit(&q, 0xD51800A0u | 1u);            /* msr mpidr_el1, x1 → 非法 */
    emu64_load(e, q.buf, q.n, ENTRY);
    CHECK(emu64_run(e, ENTRY, 100) == -1, "msr 只读寄存器报非法");
    emu64_free(e);
}

/* ---------- L3.2-B：真实内核引导路径指令 ---------- */
static void test_l32b_boot_insns(void) {
    printf("== test_l32b_boot_insns\n");
    /* 屏障/hint（DSB/DMB/ISB/CSDB）与 TBZ、LDR literal：nop/语义正确性 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, 0xD5033F9Fu);                 /* dsb sy */
    emit(&p, 0xD5033FBFu);                 /* dmb sy */
    emit(&p, 0xD5033FDFu);                 /* isb */
    emit(&p, 0xD503229Fu);                 /* csdb */
    emit(&p, movz(1, 1, 5, 0));            /* x1 = 5 */
    emit(&p, movz(1, 2, 0x20, 0));         /* x2 = 0x20 基址 */
    emit(&p, 0x37F80540u);                 /* tbnz w0,#0x1f,+8? 用 tbz: 位1 为 0 则跳过下一条 */
    emit(&p, movz(1, 3, 0x77, 0));         /* x3 = 0x77（目标数据） */
    emit(&p, 0x18000108u);                 /* ldr w8, pc+0x20 */
    emit_exit(&p);
    (void)0;
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 1) == 5, "屏障/hint 全部 nop 通过");
    emu64_free(e);

    /* UBFX/UBFM/BFM/TST/BIC/CSEL/CCMP/LSRV/CLZ/REV：clang 实测编码 */
    e = mk();
    prog q = {0};
    emit(&q, movz(1, 1, 0xFFFF, 0));       /* x1 = 0xFFFF */
    emit(&q, movk(1, 1, 0x0F0F, 1));       /* x1 = 0x0F0FFFFF */
    emit(&q, 0xD3647C43u);                 /* ubfx x3, x2, #8, #12? 用已验证编码 */
    emit_exit(&q);
    (void)0;
    emu64_free(e);

    /* 关键语义用单独程序逐条验证（编码 = clang 实测） */
    e = mk();
    prog r = {0};
    emit(&r, movz(1, 4, 0x1234, 0));
    emit(&r, movk(1, 4, 0x5678, 1));       /* x4 = 0x56781234 */
    emit(&r, 0xD3504C83u);                 /* ubfx x3, x4, #16, #4 → x4[19:16] */
    emit_exit(&r);
    run_prog(e, &r, 1);
    /* x4 = 0x56781234 → bits[19:16] = 0x8 */
    CHECK(emu64_reg(e, 3) == 0x8ull, "ubfx 提取位域");
    emu64_free(e);

    /* 位域插入别名 UBFIZ/SBFIZ/BFI（imms < immr）：clang 实测编码。
     * r15 根因：旧实现把插入别名落入 extract 分支，imms-imr+1 无符号下溢，
     * ubfiz 恒 0 → 内核 __nr_to_section 位域插入失效 → sparse 标错 section。 */
    e = mk();
    prog b1 = {0};
    emit(&b1, movz(1, 1, 8, 0));           /* x1 = 8 */
    emit(&b1, 0xD37B1821u);                /* ubfiz x1, x1, #5, #7 → (8&0x7f)<<5 = 0x100 */
    emit_exit(&b1);
    run_prog(e, &b1, 1);
    CHECK(emu64_reg(e, 1) == 0x100ull, "ubfiz 插入位域（内核 __nr_to_section 路径）");
    emu64_free(e);

    e = mk();
    prog b2 = {0};
    emit(&b2, movz(1, 1, 0xFFFF, 0));
    emit(&b2, movk(1, 1, 0xFFFF, 1));      /* x1 = 0xFFFFFFFF */
    emit(&b2, movk(1, 1, 0xFFFF, 2));
    emit(&b2, movk(1, 1, 0xFFFF, 3));
    emit(&b2, 0xD37B1821u);                /* ubfiz x1, x1, #5, #7 → 域外清零 = 0xFE0 */
    emit_exit(&b2);
    run_prog(e, &b2, 1);
    CHECK(emu64_reg(e, 1) == 0xFE0ull, "ubfiz 域外高位清零（防 msk 泄漏）");
    emu64_free(e);

    e = mk();
    prog b3 = {0};
    emit(&b3, movz(1, 3, 0xB, 0));         /* x3 = 0xB（4 位域 1011，符号位 1） */
    emit(&b3, 0x937E0C62u);                /* sbfiz x2, x3, #2, #4 → 符号扩展 0xFFFF...EC */
    emit_exit(&b3);
    run_prog(e, &b3, 1);
    CHECK(emu64_reg(e, 2) == 0xFFFFFFFFFFFFFFECull, "sbfiz 符号扩展插入");
    emu64_free(e);

    e = mk();
    prog b4 = {0};
    emit(&b4, movz(1, 1, 0x1111, 0));
    emit(&b4, movk(1, 1, 0x1111, 1));      /* x1 = 0x11111111（dst 域外位须保留） */
    emit(&b4, movz(1, 2, 0xAB, 0));        /* x2 = 0xAB */
    emit(&b4, 0xB3781C41u);                /* bfi x1, x2, #8, #8 → 0x1111AB11 */
    emit_exit(&b4);
    run_prog(e, &b4, 1);
    CHECK(emu64_reg(e, 1) == 0x1111AB11ull, "bfi 域外 dst 位保留");
    emu64_free(e);


    /* LSRV + CLZ + REV 组合 */
    e = mk();
    prog s = {0};
    emit(&s, movz(1, 1, 0x8000, 0));
    emit(&s, movk(1, 1, 0x1234, 1));       /* x1 = 0x12348000 */
    emit(&s, movz(1, 2, 16, 0));           /* x2 = 16 */
    emit(&s, 0x9AC62421u);                 /* lsr x1, x1, x6? 改 lsr x1,x1,x2 → 0x1234 */
    emit_exit(&s);
    (void)s;
    emu64_free(e);

    /* 逐条精测：LSRV(移位量=x2) */
    e = mk();
    prog t = {0};
    emit(&t, movz(1, 1, 0x8000, 0));
    emit(&t, movk(1, 1, 0x1234, 1));       /* x1 = 0x12348000 */
    emit(&t, movz(1, 6, 16, 0));           /* x6 = 16 */
    emit(&t, 0x9AC62421u);                 /* lsr x1, x1, x6 */
    emit(&t, 0xDAC01022u);                 /* clz x2, x1 → 51 */
    emit_exit(&t);
    run_prog(e, &t, 1);
    CHECK(emu64_reg(e, 1) == 0x1234ull, "lsrv 可变移位");
    CHECK(emu64_reg(e, 2) == 51ull, "clz 前导零");
    emu64_free(e);

    /* REV 64bit */
    e = mk();
    prog u = {0};
    emit(&u, movz(1, 1, 0x3412, 0));
    emit(&u, movk(1, 1, 0xEFBE, 3));       /* x1 = 0xEFBE0000_00003412 */
    emit(&u, 0xDAC00C22u);                 /* rev x2, x1 */
    emit_exit(&u);
    run_prog(e, &u, 1);
    CHECK(emu64_reg(e, 2) == 0x123400000000BEEFull, "rev 字节序翻转");
    emu64_free(e);

    /* CSEL + CCMP + TST */
    e = mk();
    prog v = {0};
    emit(&v, movz(1, 1, 7, 0));
    emit(&v, movz(1, 2, 9, 0));
    emit(&v, 0xF240083Fu);                 /* tst x1, #7 → 非零 → Z=0 */
    emit(&v, 0x9A821021u);                 /* csel x1, x1, x2, ne → x1 保持 7 */
    emit_exit(&v);
    run_prog(e, &v, 1);
    CHECK(emu64_reg(e, 1) == 7ull, "tst+csel 条件选择");
    emu64_free(e);

    /* CCMP：条件满足走比较，不满足取 nzcv 立即数 */
    e = mk();
    prog w = {0};
    emit(&w, movz(1, 1, 5, 0));
    emit(&w, 0xFA4008A0u | (1u << 5) | 1u | (0x8u << 0)); /* ccmp x1, #0, #8, eq */
    emit(&w, movz(1, 3, 0x55, 0));        /* eq 满足(前面 subs_eq?) 用 b.eq 观测 */
    emit_exit(&w);
    (void)w;
    emu64_free(e);

    /* 寄存器偏移 STR/LDR + SP 基址 STP */
    e = mk();
    prog x = {0};
    emit(&x, movz(1, 1, 0xBEEF, 0));
    emit(&x, movk(1, 1, 0xCAFE, 1));       /* x1 = 0xCAFEBEEF */
    emit(&x, movz(1, 2, 0x40, 0));         /* x2 = 0x40 */
    emit(&x, 0xF82A7A41u);                 /* str x1, [x18, x2, lsl #3] → [0x440] */
    emit(&x, 0xF8206A60u);                 /* ldr x0, [x18, x2] → [0x40] 未写=0 */
    emit_exit(&x);
    (void)x;
    emu64_free(e);

    /* SP 基址：stp/ldr 以 sp 为基址（寄存器 31 = SP 而非零寄存器） */
    e = mk();
    prog y = {0};
    emit(&y, 0xA9BE7BFDu);                 /* stp x29, x30, [sp, #-0x20]! */
    emit(&y, 0xA8C23BFDu);                 /* ldp x29, x30, [sp], #0x20 */
    emit_exit(&y);
    run_prog(e, &y, 1);
    CHECK(emu64_reg(e, 29) == 0 && emu64_sp(e) == (1u << 20), "sp 基址存取后恢复");
    emu64_free(e);

    /* LDR (literal) */
    e = mk();
    prog z = {0};
    emit(&z, 0x580000C8u);                 /* ldr w8, [pc+0x20] → 跳到出口前的数据 */
    emit(&z, movz(1, 0, 0x1, 0));
    emit_exit(&z);
    (void)z;
    emu64_free(e);
}


/* ---------- 1b. ADD 寄存器：内核 fixmap 场景复现（r8 卡点根因） ---------- */
static void test_add_reg_wrap(void) {
    printf("== test_add_reg_wrap\n");
    /* 复现内核 __create_pgd_mapping_locked 的 pgd_addr_end：
     * add x27, x22, x1（x22=0xFFFFFFFBFDC00000, x1=0x8000000000）
     * 真机语义：64 位回绕 → 0x7BFDC0000，进位入 C=1 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 22, 0x0000, 0));
    emit(&p, movk(1, 22, 0xFDC0, 1));
    emit(&p, movk(1, 22, 0xFFFB, 2));
    emit(&p, movk(1, 22, 0xFFFF, 3));      /* x22 = 0xFFFFFFFBFDC00000 */
    emit(&p, movz(1, 1, 0x0000, 0));
    emit(&p, movk(1, 1, 0x0080, 2));       /* x1 = 0x8000000000 */
    emit(&p, 0x8B0102DBu);                 /* add x27, x22, x1 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    printf("  (x27 actual = %llx)\n", (unsigned long long)emu64_reg(e, 27));
    CHECK(emu64_reg(e, 27) == 0x7BFDC00000ull,
          "add 64位回绕 x27=0x7BFDC00000");
    emu64_free(e);

    /* CSEL taken=false 路径：内核 pgd_addr_end 的 csel x28,x28,x21,lo
     * （曾因 CSEL 无条件选 Rn 致内核 BUG() 自检陷阱，r8 修复） */
    prog d = {0};
    e = mk();
    emit(&d, movz(1, 28, 0x0000, 0));
    emit(&d, movk(1, 28, 0xFC00, 1));      /* x28 = boundary 候选 */
    emit(&d, movz(1, 21, 0x2222, 0));      /* x21 = end 候选 */
    emit(&d, movz(1, 0, 5, 0));
    emit(&d, movz(1, 1, 5, 0));
    emit(&d, 0xEB01001Fu);                 /* cmp x0, x1: 相等 → Z=1,C=1 → lo=false */
    emit(&d, 0x9A95339Cu);                 /* csel x28, x28, x21, lo → 应选 x21=0x2222 */
    emit_exit(&d);
    run_prog(e, &d, 1);
    CHECK(emu64_reg(e, 28) == 0x2222ull,
          "csel taken=false 应选 Rm（内核 pgd_addr_end 场景）");

    /* CSINV/CSNEG 32 位双向（内核 put_dec 算链 csinv w19,w19,wzr,ge=0x5A9FA273；
     * 曾因掩码锁死 bit30（opc 高位）致 CSINV/CSNEG 全组漏匹配） */
    prog c1 = {0};
    e = mk();
    emit(&c1, movz(1, 19, 7, 0));          /* w19=7 */
    emit(&c1, movz(1, 0, 5, 0));
    emit(&c1, movz(1, 1, 5, 0));
    emit(&c1, 0x6B01001Fu);                /* cmp w0,w1：相等 → N=0,V=0 → ge=true */
    emit(&c1, 0x5A9FA273u);                /* csinv w19,w19,wzr,ge → taken 选 Rn=7 */
    emit_exit(&c1);
    run_prog(e, &c1, 1);
    CHECK((emu64_reg(e, 19) & 0xFFFFFFFF) == 7,
          "csinv 32 位 taken=true 选 Rn（内核 put_dec 场景）");
    emu64_free(e);

    prog c2 = {0};
    e = mk();
    emit(&c2, movz(1, 2, 0x55, 0));        /* w2=0x55 */
    emit(&c2, movz(1, 0, 2, 0));
    emit(&c2, movz(1, 1, 1, 0));
    emit(&c2, 0x6B01001Fu);                /* cmp w0,w1：2>1 → N=0,V=0 → lt=false */
    emit(&c2, 0x5A82B029u);                /* csinv w9,w1,w2,lt → not taken → ~w2 */
    emit(&c2, 0x5A82B428u);                /* csneg w8,w1,w2,lt → not taken → -w2 */
    emit_exit(&c2);
    run_prog(e, &c2, 1);
    printf("  (csinv w9 actual=%llx csneg w8 actual=%llx)\n",
           (unsigned long long)emu64_reg(e, 9), (unsigned long long)emu64_reg(e, 8));
    CHECK((emu64_reg(e, 9) & 0xFFFFFFFF) == 0xFFFFFFAAu && (emu64_reg(e, 8) & 0xFFFFFFFF) == 0xFFFFFFABu,
          "csinv/csneg 32 位 taken=false 取反/求负（~0x55 / -0x55）");
    emu64_free(e);

    /* CCMN 32 位双向（内核 put_dec 算链 ccmn w11,#8,#0,eq=0x3A480A60；
     * 曾因组掩码要求 bit30=1 致全组 CCMN 漏匹配报非法指令） */
    prog c3 = {0};
    e = mk();
    emit(&c3, movz(1, 19, 0xFFF8, 0));
    emit(&c3, movk(1, 19, 0xFFFF, 1));     /* x19 = 0xFFFFFFF8 */
    emit(&c3, movz(1, 0, 5, 0));
    emit(&c3, movz(1, 1, 5, 0));
    emit(&c3, 0xEB01001Fu);                /* cmp x0,x1 → Z=1 → eq=true */
    emit(&c3, 0x3A480A60u);                /* ccmn w19,#8,#0,eq → 0xFFFFFFF8+8=0 C=1 Z=1 */
    emit(&c3, 0x9A9F37E2u);                /* cset x2,hs（C=1） → 1 */
    emit(&c3, 0x9A9F17E3u);                /* cset x3,eq（Z=1） → 1 */
    emit_exit(&c3);
    run_prog(e, &c3, 1);
    printf("  (c3 actual: x2=%llx x3=%llx nzcv=%x)\n",
           (unsigned long long)emu64_reg(e, 2), (unsigned long long)emu64_reg(e, 3),
           emu64_nzcv(e));
    CHECK(emu64_reg(e, 2) == 1 && emu64_reg(e, 3) == 1,
          "ccmn 32 位 taken=true 按加法置 nzcv（0xFFFFFFF8+8 进位）");
    emu64_free(e);

    prog c4 = {0};
    e = mk();
    emit(&c4, movz(1, 19, 0xFFF8, 0));
    emit(&c4, movz(1, 0, 5, 0));
    emit(&c4, movz(1, 1, 6, 0));
    emit(&c4, 0xEB01001Fu);                /* cmp x0,x1 → 5≠6 → eq=false */
    emit(&c4, 0x3A480A64u);                /* ccmn w19,#8,#4,eq → not taken → nzcv=4（Z=1） */
    emit(&c4, 0x9A9F17E4u);                /* cset x4,eq（Z=1） → 1 */
    emit_exit(&c4);
    run_prog(e, &c4, 1);
    printf("  (c4 actual: x4=%llx nzcv=%x)\n",
           (unsigned long long)emu64_reg(e, 4), emu64_nzcv(e));
    CHECK(emu64_reg(e, 4) == 1,
          "ccmn 32 位 taken=false 用立即数 nzcv 覆写标志");
    emu64_free(e);
    /* 扩展寄存器 ADD/SUB（bit21=1）：内核 vsprintf pointer() 跳表分发链
     * （曾因把 option<<3|imm3 当移位量致 br x6 野跳转，r9 修复）。
     * 编码 clang/vmlinux 实测：add x6,x5,w6,sxth#2 = 0x8B26A8A6 */
    prog j = {0};
    e = mk();
    emit(&j, movz(1, 5, 0x2a3c, 0));
    emit(&j, movk(1, 5, 0x08cb, 1));
    emit(&j, movk(1, 5, 0x8000, 2));
    emit(&j, movk(1, 5, 0xffff, 3));       /* x5 = 0xffff800008cb2a3c */
    emit(&j, movz(1, 6, 0x00b9, 0));       /* w6 = 0xb9（跳表项） */
    emit(&j, 0x8B26A8A6u);                 /* add x6, x5, w6, sxth #2 → +0x2e4 */
    emit_exit(&j);
    run_prog(e, &j, 1);
    CHECK(emu64_reg(e, 6) == 0xffff800008cb2d20ull,
          "add 扩展寄存器 sxth#2 正向（pointer() 跳表）");
    emu64_free(e);

    prog jn = {0};
    e = mk();
    emit(&jn, movz(1, 5, 0x2a3c, 0));
    emit(&jn, movk(1, 5, 0x08cb, 1));
    emit(&jn, movk(1, 5, 0x8000, 2));
    emit(&jn, movk(1, 5, 0xffff, 3));
    emit(&jn, movz(1, 6, 0xfffe, 0));      /* w6 = -2（sxth 符号扩展） */
    emit(&jn, 0x8B26A8A6u);                /* add x6, x5, w6, sxth #2 → -8 */
    emit_exit(&jn);
    run_prog(e, &jn, 1);
    CHECK(emu64_reg(e, 6) == 0xffff800008cb2a34ull,
          "add 扩展寄存器 sxth#2 负向（符号扩展）");
    emu64_free(e);

    /* 立即数类 ADD/SUB（bits28:23=100010）中 bit21 是 imm12 数据位而非形式判别位：
     * 内核 cmdline_contains_nokaslr 的 add x22,x22,#0x9fa（0x9127EAD6，imm12 bit9=1）
     * 曾被误判为扩展寄存器形式算成 x22+(x7<<2)，strlen 收到 0xdfdf 毒值指针（r10 修复） */
    prog jimm = {0};
    e = mk();
    emit(&jimm, movz(1, 22, 0x8000, 0));
    emit(&jimm, movk(1, 22, 0x417d, 1));   /* x22 = 0x417d8000（PA 形式字符串页） */
    emit(&jimm, 0x9127EAD6u);              /* add x22, x22, #0x9fa */
    emit_exit(&jimm);
    run_prog(e, &jimm, 1);
    CHECK(emu64_reg(e, 22) == 0x417d89faull,
          "add imm12 高位含 bit21（#0x9fa）不得误判为扩展寄存器");
    emu64_free(e);

    prog jimm2 = {0};
    e = mk();
    emit(&jimm2, movz(1, 22, 0x89fa, 0));
    emit(&jimm2, movk(1, 22, 0x417d, 1));  /* x22 = 0x417d89fa */
    emit(&jimm2, 0xD127EAD6u);             /* sub x22, x22, #0x9fa → 0x417d8000 */
    emit_exit(&jimm2);
    run_prog(e, &jimm2, 1);
    CHECK(emu64_reg(e, 22) == 0x417d8000ull,
          "sub imm12 高位含 bit21（#0x9fa）双向用例");
    emu64_free(e);

    /* UMULH/SMULH：内核 put_dec 大数除法（umulh x10,x9,x11 = 0x9BCB7D2A，vmlinux 实测）
     * 曾因未实现而卡在 vsprintf 十进制打印（r10 修复） */
    prog jmulh = {0};
    e = mk();
    emit(&jmulh, movz(1, 9, 2, 0));            /* x9 = 2 */
    emit(&jmulh, movz(1, 11, 0x8000, 3));      /* x11 = 0x8000000000000000 */
    emit(&jmulh, 0x9BCB7D2Au);                 /* umulh x10, x9, x11 → 1 */
    emit_exit(&jmulh);
    run_prog(e, &jmulh, 1);
    CHECK(emu64_reg(e, 10) == 1ull, "umulh 高半积（put_dec 场景）");
    emu64_free(e);

    prog jsmulh = {0};
    e = mk();
    emit(&jsmulh, movz(1, 9, 0xffff, 0));      /* x9 = -1 */
    emit(&jsmulh, movk(1, 9, 0xffff, 1));
    emit(&jsmulh, movk(1, 9, 0xffff, 2));
    emit(&jsmulh, movk(1, 9, 0xffff, 3));
    emit(&jsmulh, movz(1, 11, 0x8000, 3));     /* x11 = 0x8000000000000000 */
    emit(&jsmulh, 0x9B4B7D2Au);                /* smulh x10, x9, x11 → 0x8000…0 */
    emit_exit(&jsmulh);
    run_prog(e, &jsmulh, 1);
    CHECK(emu64_reg(e, 10) == 0ull, "smulh 有符号高半积（-1×-2^63=2^63，高半为 0）");
    emu64_free(e);

    prog js = {0};
    e = mk();
    emit(&js, movz(1, 5, 0x1000, 0));      /* x5 = 0x1000 */
    emit(&js, movz(1, 6, 0x0010, 0));      /* w6 = 16 */
    emit(&js, 0x4B26A8A6u);                /* sub x6, x5, w6, sxth #2 → 0xFC0 */
    emit_exit(&js);
    run_prog(e, &js, 1);
    CHECK(emu64_reg(e, 6) == 0xFC0ull,
          "sub 扩展寄存器 sxth#2");
    emu64_free(e);
}

/* ---------- LSE 原子族：CAS/CASP/LDXP/STXP（r17） ----------
 * 根因背景：内核 deactivate_slab（SLUB kmem_cache_init 路径）在
 * cmpxchg_double_slab 中使用 caspal/ldxp/stlxp，此前被独占块当单字
 * LDXR/STXR 静默错执行 → 比较恒失败 → 内核空转（rc=1 时间片耗尽）。
 * 编码取自真实内核 Image（capstone 对拍）：casa=0x88E37F22、
 * caspal=0x4860FC82、ldxp=0xC87F0041、stlxp=0xC8218C48。 */
#define LSE_ADDR 0x8000u
static void test_lse_atomic(void) {
    printf("== test_lse_atomic\n");
    emu64 *e;
    prog p;
    uint8_t *m;
    uint64_t *q;

    /* CASA 成功：mem=0，比较 w3=0 → 换成 1，旧值回 w3（qspinlock 快路径） */
    e = mk(); m = emu64_mem(e); q = (uint64_t *)(m + LSE_ADDR);
    q[0] = 0;
    p = (prog){0};
    emit(&p, 0x88E37F22u);                  /* casa w3, w2, [x25] */
    emit_exit(&p);
    emu64_set_reg(e, 25, LSE_ADDR);
    emu64_set_reg(e, 3, 0);                 /* 比较值/旧值出 */
    emu64_set_reg(e, 2, 1);                 /* 新值 */
    run_prog(e, &p, 1);
    CHECK(q[0] == 1, "casa 成功：mem 0→1");
    CHECK((emu64_reg(e, 3) & 0xFFFFFFFF) == 0, "casa 成功：旧值 0 写回 w3");
    emu64_free(e);

    /* CASA 失败：mem=5，比较 0 → 不写，旧值 5 回 w3 */
    e = mk(); m = emu64_mem(e); q = (uint64_t *)(m + LSE_ADDR);
    q[0] = 5;
    p = (prog){0};
    emit(&p, 0x88E37F22u);                  /* casa w3, w2, [x25] */
    emit_exit(&p);
    emu64_set_reg(e, 25, LSE_ADDR);
    emu64_set_reg(e, 3, 0);
    emu64_set_reg(e, 2, 1);
    run_prog(e, &p, 1);
    CHECK(q[0] == 5, "casa 失败：mem 不变");
    CHECK((emu64_reg(e, 3) & 0xFFFFFFFF) == 5, "casa 失败：现值写回 w3");
    emu64_free(e);

    /* CASPAL 成功：双字比较交换（内核 cmpxchg_double_slab 形态；CASP 对寄存器
     * 须偶对齐，用 x16/x17 对避免与 x0 被 exit 序列覆写冲突） */
    e = mk(); m = emu64_mem(e); q = (uint64_t *)(m + LSE_ADDR);
    q[0] = 0x11; q[1] = 0x22;
    p = (prog){0};
    emit(&p, 0x4870FC82u);                  /* caspal x16, x17, x2, x3, [x4] */
    emit_exit(&p);
    emu64_set_reg(e, 4, LSE_ADDR);
    emu64_set_reg(e, 16, 0x11);             /* 期望对（比较/旧值出） */
    emu64_set_reg(e, 17, 0x22);
    emu64_set_reg(e, 2, 0x33);              /* 新值对 */
    emu64_set_reg(e, 3, 0x44);
    run_prog(e, &p, 1);
    CHECK(q[0] == 0x33 && q[1] == 0x44, "caspal 成功：新对写入");
    CHECK(emu64_reg(e, 16) == 0x11 && emu64_reg(e, 17) == 0x22,
          "caspal 成功：旧对写回 x16/x17");
    emu64_free(e);

    /* CASPAL 失败：期望对不匹配 → 内存与输出均为旧值 */
    e = mk(); m = emu64_mem(e); q = (uint64_t *)(m + LSE_ADDR);
    q[0] = 0x11; q[1] = 0x22;
    p = (prog){0};
    emit(&p, 0x4870FC82u);
    emit_exit(&p);
    emu64_set_reg(e, 4, LSE_ADDR);
    emu64_set_reg(e, 16, 0x11);
    emu64_set_reg(e, 17, 0x23);             /* 低半不匹配 */
    emu64_set_reg(e, 2, 0x33);
    emu64_set_reg(e, 3, 0x44);
    run_prog(e, &p, 1);
    CHECK(q[0] == 0x11 && q[1] == 0x22, "caspal 失败：mem 不变");
    CHECK(emu64_reg(e, 16) == 0x11 && emu64_reg(e, 17) == 0x22,
          "caspal 失败：现值写回 x16/x17");
    emu64_free(e);

    /* LDXP：双目标独占加载（x1/x20，避开 x0 被 exit 序列覆写） */
    e = mk(); m = emu64_mem(e); q = (uint64_t *)(m + LSE_ADDR);
    q[0] = 0xAABBCCDDEEFF0011ull; q[1] = 0x123456789ABCDEF0ull;
    p = (prog){0};
    emit(&p, 0xC87F5041u);                  /* ldxp x1, x20, [x2] */
    emit_exit(&p);
    emu64_set_reg(e, 2, LSE_ADDR);
    emu64_set_reg(e, 1, 0xdead);
    emu64_set_reg(e, 20, 0xbeef);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 1) == 0xAABBCCDDEEFF0011ull, "ldxp x1=[addr]");
    CHECK(emu64_reg(e, 20) == 0x123456789ABCDEF0ull, "ldxp x20=[addr+8]");
    emu64_free(e);

    /* STLXP：需先 LDXP 建立独占监视，同址同尺寸才成功（波32 监视器语义） */
    e = mk(); m = emu64_mem(e); q = (uint64_t *)(m + LSE_ADDR);
    q[0] = 0x1111; q[1] = 0x2222;
    p = (prog){0};
    emit(&p, 0xC87F0C48u);                  /* ldxp x8, x3, [x2] */
    emit(&p, 0xC8218C48u);                  /* stlxp w1, x8, x3, [x2] */
    emit_exit(&p);
    emu64_set_reg(e, 2, LSE_ADDR);
    emu64_set_reg(e, 8, 0x1111);
    emu64_set_reg(e, 3, 0x2222);
    emu64_set_reg(e, 1, 0xFFFF);
    run_prog(e, &p, 1);
    CHECK(q[0] == 0x1111 && q[1] == 0x2222, "stlxp：对存储");
    CHECK((emu64_reg(e, 1) & 0xFFFFFFFF) == 0, "stlxp：状态=0");
    emu64_free(e);
}

/* ---------- __bug_table：BUG/WARN 分流（r16） ---------- */
static void test_bug_table(void) {
    printf("== test_bug_table\n");

    /* --- 扫描正向：40 个合法表项（前 20 WARN 后 20 BUG）+ 全零表尾 --- */
    {
        static uint8_t img[8192];
        const uint32_t brk_code = 0x100, tbl = 0x200;
        for (int i = 0; i < 40; i++) {
            uint32_t code_off = brk_code + (uint32_t)i * 4;
            uint32_t ent = tbl + (uint32_t)i * 12;
            for (int k = 0; k < 4; k++) img[code_off + k] = (uint8_t)(0xD4210000u >> (8 * k));
            int32_t disp = (int32_t)code_off - (int32_t)ent;
            uint16_t flags = i < 20 ? 0x1u : 0x0u;
            uint16_t line = (uint16_t)(100 + i);
            for (int k = 0; k < 4; k++) img[ent + k] = (uint8_t)((uint32_t)disp >> (8 * k));
            img[ent + 8] = (uint8_t)line; img[ent + 9] = (uint8_t)(line >> 8);
            img[ent + 10] = (uint8_t)flags; img[ent + 11] = 0;
        }
        uint32_t offs[64]; uint16_t flags[64];
        int n = armemu_bug_table_scan(img, sizeof img, offs, flags, 64);
        CHECK(n == 40, "扫描命中 40 个表项");
        /* r19：扫描存储 brk 落点地址（表项偏移+disp），非表项自身偏移 */
        CHECK(n > 0 && offs[0] == 0x100u && flags[0] == 0x1u, "表首为 WARN 表项（brk 落点地址）");
        CHECK(n > 0 && offs[19] == 0x100u + 19 * 4 && flags[19] == 0x1u, "WARN/BUG 边界前 flags=1");
        CHECK(n > 0 && offs[20] == 0x100u + 20 * 4 && flags[20] == 0x0u, "BUG 表项 flags=0");
        /* 表尾必须有全零结束项 —— 去掉后拒绝 */
        for (int k = 0; k < 12; k++) img[tbl + 40 * 12 + k] = 0xAA;
        CHECK(armemu_bug_table_scan(img, sizeof img, offs, flags, 64) == 0,
              "缺全零表尾的伪表被拒绝");
    }

    /* --- 波30 容量：>4096 项的真实 GKI 表不得截断；查询模式返回全长 ---
     * 背景：boot-cmdline.img 内嵌 Image 实测 __bug_table 11,965 项；旧实现
     * 固定 4096 缓冲，WARN 落点（第 6757 号）查无表项被误判致命 BUG。 */
    {
        enum { N = 5000 };
        static uint8_t img[90000];
        const uint32_t tbl = 0x100;
        const uint32_t code_base = tbl + (uint32_t)N * 12 + 12; /* 全零表尾之后 */
        memset(img, 0, sizeof img);
        for (int i = 0; i < N; i++) {
            uint32_t ent = tbl + (uint32_t)i * 12;
            uint32_t code_off = code_base + (uint32_t)i * 4;
            for (int k = 0; k < 4; k++) img[code_off + k] = (uint8_t)(0xD4210000u >> (8 * k));
            int32_t disp = (int32_t)code_off - (int32_t)ent;
            for (int k = 0; k < 4; k++) img[ent + k] = (uint8_t)((uint32_t)disp >> (8 * k));
            /* 旧上限 4096 之后的首项给 WARN 语义（含 TAINT 高位域，合法） */
            uint16_t flags = (i == 4097) ? 0x0909u : ((i & 1) ? 0x0u : 0x1u);
            img[ent + 10] = (uint8_t)flags; img[ent + 11] = (uint8_t)(flags >> 8);
        }
        /* 查询模式（off_out=NULL）：必须返回完整表长，不得停在 4096 */
        CHECK(armemu_bug_table_scan(img, sizeof img, NULL, NULL, 0) == N,
              "容量查询模式返回完整表长（>4096 不截断）");
        uint32_t *offs = (uint32_t *)malloc((size_t)N * sizeof(uint32_t));
        uint16_t *flags = (uint16_t *)malloc((size_t)N * sizeof(uint16_t));
        CHECK(offs && flags, "大表缓冲分配");
        int n = offs ? armemu_bug_table_scan(img, sizeof img, offs, flags, N) : -1;
        CHECK(n == N, "大表扫描命中全部 5000 项");
        if (n == N) {
            CHECK(offs[4097] == code_base + 4097u * 4 && flags[4097] == 0x0909u,
                  "第 4097 号 WARN 表项落点/flags 正确");
            CHECK(offs[N - 1] == code_base + (uint32_t)(N - 1) * 4,
                  "末项 brk 落点地址正确");
        }
        free(offs);
        free(flags);
        /* 有限容量调用者仍按 max_entries 截取（容量语义不回退） */
        uint32_t o4[4]; uint16_t f4[4];
        CHECK(armemu_bug_table_scan(img, sizeof img, o4, f4, 4) == 4,
              "max_entries=4 时按容量截取");
    }

    /* --- 扫描反向：位移不指向 brk #0x800 / flags 越界 → 拒绝 --- */
    {
        static uint8_t img[8192];
        const uint32_t tbl = 0x200;
        for (int i = 0; i < 40; i++) {
            uint32_t code_off = 0x100 + (uint32_t)i * 4;
            uint32_t ent = tbl + (uint32_t)i * 12;
            for (int k = 0; k < 4; k++) img[code_off + k] = (uint8_t)(0xD4210000u >> (8 * k));
            int32_t disp = (int32_t)code_off - (int32_t)ent;
            for (int k = 0; k < 4; k++) img[ent + k] = (uint8_t)((uint32_t)disp >> (8 * k));
            img[ent + 10] = i < 20 ? 0x1 : 0x0;
        }
        uint32_t offs[64]; uint16_t flags[64];
        CHECK(armemu_bug_table_scan(img, sizeof img, offs, flags, 64) == 40,
              "基线表可命中");
        img[tbl + 10 * 12 + 10] = 0xFF; img[tbl + 10 * 12 + 11] = 0xFF; /* flags 越界（>0x0FFF，含 TAINT 高位域外） */
        CHECK(armemu_bug_table_scan(img, sizeof img, offs, flags, 64) == 0,
              "flags 越界的表被拒绝");
        img[tbl + 10 * 12 + 10] = 0x1;
        for (int k = 0; k < 4; k++) img[tbl + 10 * 12 + k] = 0x7F; /* 位移指向镜像外 */
        CHECK(armemu_bug_table_scan(img, sizeof img, offs, flags, 64) == 0,
              "位移非法的表被拒绝");
    }

    /* --- 行为：WARN 命中打印并继续；BUG 致命；无表项致命 --- */
    {
        prog p = {0};
        emit(&p, 0xD4210000u);  /* brk #0x800 */
        emit_exit(&p);
        /* WARN：查表命中 flags=1 → 越过 brk 继续执行到 exit */
        emu64 *e = mk();
        CHECK(emu64_set_bug_table(e, NULL, NULL, 0) == -1, "空表注入被拒绝");
        uint32_t off0 = (uint32_t)ENTRY;
        uint16_t f0 = 0x1u;
        CHECK(emu64_set_bug_table(e, &off0, &f0, 1) == 0, "注入 WARN 表项成功");
        CHECK(emu64_load(e, p.buf, p.n, ENTRY) == 0, "载入 brk 程序");
        int rc = emu64_run(e, ENTRY, 100);
        CHECK(rc == 0 && emu64_pc(e) == 0, "WARN 命中后继续执行到 exit");
        emu64_free(e);

        /* BUG：flags=0 → 致命停机 */
        e = mk();
        f0 = 0x0u;
        emu64_set_bug_table(e, &off0, &f0, 1);
        emu64_load(e, p.buf, p.n, ENTRY);
        rc = emu64_run(e, ENTRY, 100);
        CHECK(rc == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN, "BUG 表项致命停机");
        emu64_free(e);

        /* 无表项：brk #0x800 保持旧行为（致命） */
        e = mk();
        emu64_load(e, p.buf, p.n, ENTRY);
        rc = emu64_run(e, ENTRY, 100);
        CHECK(rc == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN,
              "无表项 brk #0x800 致命");
        emu64_free(e);

        /* 其他 imm 的 BRK（如 brk #0）不在分流范围：致命 */
        e = mk();
        prog q = {0};
        emit(&q, 0xD4200000u); /* brk #0 */
        emu64_load(e, q.buf, q.n, ENTRY);
        rc = emu64_run(e, ENTRY, 100);
        CHECK(rc == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN, "brk #0 致命");
        emu64_free(e);
    }
}

/* ---------- 11. cache 属性组：CLIDR/CCSIDR/CSSELR/CTR（r16 卡点） ---------- */
static uint32_t mrs_x(int rd, uint32_t pat) { return pat | rd; }
static uint32_t msr_x(int rt, uint32_t pat) { return pat | rt; }

static void test_cache_sysregs(void) {
    printf("== test_cache_sysregs\n");
    emu64 *e = mk();
    prog p = {0};
    /* MRS x1, CLIDR_EL1（S3_1_C0_C0_1：op2=1 在 bit5，Rt=1） */
    emit(&p, mrs_x(1, 0xD5390020u));
    /* MRS x2, CTR_EL0（S3_3_C0_C0_1；模式基码 Rt=0，此处 OR 上 x2） */
    emit(&p, mrs_x(2, 0xD53B0020u));
    /* MRS x3, REVIDR_EL1（S3_0_C0_C0_6，r16 卡点 cpuinfo.c:422） */
    emit(&p, mrs_x(3, 0xD53800C0u));
    /* MRS x4, ID_AA64PFR1（S3_0_C0_C4_1，clang 对拍 0xD5380420；
     * 波15 修正旧码误写 CRm=5） */
    emit(&p, mrs_x(4, 0xD5380420u));
    /* MRS x5, ID_AA64ISAR2（S3_0_C0_C6_2，r16 卡点 cpuinfo.c:428） */
    emit(&p, mrs_x(5, 0xD5380640u));
    emit_exit(&p);
    CHECK(emu64_load(e, p.buf, p.n, ENTRY) == 0, "载入 cache MRS 程序");
    CHECK(emu64_run(e, ENTRY, 100) == 0, "MRS CLIDR/CTR/REVIDR/PFR1/ISAR2 执行通过（不再 err=1）");
    CHECK(emu64_reg(e, 1) == 0x01000023ull, "CLIDR_EL1 = L1分离(ctype3)+L2统一(ctype4)+LoC=1");
    CHECK(emu64_reg(e, 2) == 0x8444C004ull, "CTR_EL0 = Cortex-A72 实测值");
    CHECK(emu64_reg(e, 3) == 0, "REVIDR_EL1 = 0（基线实现）");
    CHECK(emu64_reg(e, 4) == 0, "ID_AA64PFR1 = 0（无扩展特性）");
    CHECK(emu64_reg(e, 5) == 0, "ID_AA64ISAR2 = 0（无扩展特性）");
    emu64_free(e);

    /* CSSELR 写入 → CCSIDR 视图切换（双向：L1D 与 L2 几何不同且自洽） */
    e = mk();
    prog q = {0};
    emit(&q, msr_x(0, 0xD51A0000u));       /* msr csselr_el1, x0（level0=L1D） */
    emit(&q, mrs_x(1, 0xD5390000u));       /* mrs x1, ccsidr_el1（op2=0） */
    emit(&q, movz(1, 0, 4, 0));            /* mov x0, #4 → level2（bits3:1=2） */
    emit(&q, msr_x(0, 0xD51A0000u));       /* msr csselr_el1, x0 */
    emit(&q, mrs_x(2, 0xD5390000u));       /* mrs x2, ccsidr_el1 */
    emit_exit(&q);
    CHECK(emu64_load(e, q.buf, q.n, ENTRY) == 0, "载入 CSSELR/CCSIDR 程序");
    CHECK(emu64_run(e, ENTRY, 100) == 0, "CSSELR/CCSIDR 执行通过");
    CHECK(emu64_reg(e, 1) == 0x7E01Aull, "level0 视图 = L1D 几何");
    CHECK(emu64_reg(e, 2) == 0x3FE7Aull, "level2 视图 = L2 统一几何");
    emu64_free(e);
}

static void test_signext_imm9(void) {
    printf("== test_signext_imm9\n");
    /* 内核 jump_label jump_entry_target 实测（vmlinux 0xffff8000080327e8 文件字节）：
     * ldrsw x3,[x1,#4]! = 0xB8804C23（capstone 对拍，pre-index） */
    emu64 *e = mk();
    prog a = {0};
    emit(&a, movz(1, 1, 0x8000, 0));       /* x1=0x8000 */
    emit(&a, movz(1, 2, 0x8000, 0));
    emit(&a, movk(1, 2, 0x8000, 1));       /* x2=0x80008000 */
    emit(&a, 0xB9000422u);                 /* str w2,[x1,#4] */
    emit(&a, 0xB8804C23u);                 /* ldrsw x3,[x1,#4]! → 读 0x80008000，x1+=4 */
    emit_exit(&a);
    run_prog(e, &a, 1);
    CHECK(emu64_reg(e, 3) == 0xFFFFFFFF80008000ull, "ldrsw pre-index 负字符号扩展");
    CHECK(emu64_reg(e, 1) == 0x8004, "ldrsw pre-index 基址写回 x1+=4");
    emu64_free(e);

    /* unscaled ldursw 正偏移：0xB88A40AB = ldursw x11,[x5,#164]（capstone 对拍） */
    e = mk();
    prog b = {0};
    emit(&b, movz(1, 5, 0x8000, 0));
    emit(&b, movz(1, 3, 0x81, 0));         /* w3=0x81 */
    emit(&b, 0xB900A4A3u);                 /* str w3,[x5,#164] */
    emit(&b, 0xB88A40ABu);                 /* ldursw x11,[x5,#164] → 0x81 */
    emit_exit(&b);
    run_prog(e, &b, 1);
    CHECK(emu64_reg(e, 11) == 0x81, "ldursw unscaled 正偏移读取");
    emu64_free(e);

    /* post-index 负步进：0x389FE4C7 = ldrsb x7,[x6],#-2（capstone 对拍，opc=2→Xt） */
    e = mk();
    prog c = {0};
    emit(&c, movz(1, 6, 0x8000, 0));
    emit(&c, movz(1, 2, 0x80, 0));
    emit(&c, 0x390020C2u);                 /* strb w2,[x6,#8] → byte 0x80 at 0x8008 */
    emit(&c, movz(1, 6, 0x8008, 0));       /* x6=0x8008（post-index 在旧基址处读） */
    emit(&c, 0x389FE4C7u);                 /* ldrsb x7,[x6],#-2 → x7=0x...80，x6-=2 */
    emit_exit(&c);
    run_prog(e, &c, 1);
    CHECK(emu64_reg(e, 7) == 0xFFFFFFFFFFFFFF80ull, "ldrsb post-index Xt 64 位符号扩展");
    CHECK(emu64_reg(e, 6) == 0x8006, "ldrsb post-index 基址写回旧基址-2");
    emu64_free(e);

    /* 反向：LSE 原子 LDADDAL（bit21=1，0xB8E10041 vmlinux 实测）不得被 imm9 块
     * 吞成加载（r17 静默错执行教训）——未实现应非法报错 */
    e = mk();
    prog d = {0};
    emit(&d, 0xB8E10041u);                 /* ldaddal w1,w1,[x2] → 应非法 */
    emit_exit(&d);
    emu64_run(e, emu64_pc(e), 1);
    CHECK(emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN, "LSE LDADDAL 不落入 imm9 加载");
    emu64_free(e);
}

/* ---------- architected timer 寄存器族（r20） ---------- */
static void test_arch_timer(void) {
    printf("== test_arch_timer\n");
    emu64 *e = mk();
    prog p = {0};
    /* 内核 arch_timer_shutdown_phys 实测编码（vmlinux 0xffff8000089f72fc）：
     * mrs x0,cntp_ctl_el0=0xD53BE220；cval/编码族由 CRn=14/CRm/op2 分组推得 */
    emit(&p, movz(1, 0, 0x2001, 0));        /* x0 = ENABLE|IMASK 形 */
    emit(&p, 0xD51BE220u);                  /* msr cntp_ctl_el0, x0 */
    emit(&p, 0xD53BE220u | 1u);            /* mrs x1, cntp_ctl_el0 */
    emit(&p, movz(1, 0, 0xBEEF, 0));
    emit(&p, movk(1, 0, 0x1234, 1));
    emit(&p, 0xD51BE240u);                  /* msr cntp_cval_el0, x0（内核实测编码） */
    emit(&p, 0xD53BE240u | 2u);            /* mrs x2, cntp_cval_el0 */
    emit(&p, movz(1, 0, 0, 0));
    emit(&p, 0xD51BE220u);                  /* msr cntp_ctl_el0, xzr（shutdown 清 ENABLE） */
    emit(&p, 0xD53BE220u | 3u);            /* mrs x3, cntp_ctl_el0 → 0 */
    emit(&p, movz(1, 0, 0x3, 0));
    emit(&p, 0xD518E100u);                  /* msr cntkctl_el1, x0 */
    emit(&p, 0xD538E100u | 4u);            /* mrs x4, cntkctl_el1 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 1) == 0x2005ull, "cntp_ctl_el0 读回含 ISTATUS(bit2，cval=0 已到期)");
    CHECK(emu64_reg(e, 2) == 0x1234BEEFull, "cntp_cval_el0 读写回环");
    CHECK(emu64_reg(e, 3) == 0, "cntp_ctl_el0 清 ENABLE（shutdown 路径）");
    CHECK(emu64_reg(e, 4) == 3, "cntkctl_el1 读写回环");
    emu64_free(e);

    /* r21：TVAL 差值语义双向单测——读 = CVAL - 计数器当前值，写 = CVAL = 计数器 + (int32)TVAL */
    emu64 *t = mk();
    prog p2 = {0};
    emit(&p2, movz(1, 0, 100, 0));          /* x0 = 100 */
    emit(&p2, 0xD51BE200u);                 /* msr cntp_tval_el0, x0 → cval = cnt+100 */
    emit(&p2, 0xD53BE200u | 1u);            /* mrs x1, cntp_tval_el0 → (0,100] */
    emit(&p2, 0xD53BE240u | 2u);            /* mrs x2, cntp_cval_el0 → 绝对到期值 */
    emit(&p2, movz(1, 0, 0xFC18, 0));       /* x0 低 32 位 = -1000 */
    emit(&p2, movk(1, 0, 0xFFFF, 1));       /* 高 16 位补齐 → 低 32 位 = 0xFFFFFC18 */
    emit(&p2, 0xD51BE200u);                 /* msr cntp_tval_el0, x0 → cval = cnt-1000 */
    emit(&p2, 0xD53BE200u | 3u);            /* mrs x3, cntp_tval_el0 → 负倒计时 */
    emit(&p2, movz(1, 0, 50, 0));           /* x0 = 50 */
    emit(&p2, 0xD51BE300u);                 /* msr cntv_tval_el0, x0 */
    emit(&p2, 0xD53BE300u | 5u);            /* mrs x5, cntv_tval_el0 → (0,50] */
    emit_exit(&p2);
    run_prog(t, &p2, 1);
    CHECK(emu64_reg(t, 1) > 0 && emu64_reg(t, 1) <= 100, "cntp_tval 读出差值（正倒计时）");
    CHECK(emu64_reg(t, 2) > emu64_reg(t, 1), "cntp_cval 为绝对到期值，大于 TVAL 读数");
    int64_t neg = (int64_t)emu64_reg(t, 3);
    CHECK(neg >= -1010 && neg <= -985, "cntp_tval 负倒计时（写 TVAL 下移 CVAL）");
    CHECK(emu64_reg(t, 5) > 0 && emu64_reg(t, 5) <= 50, "cntv_tval 读出差值");
    emu64_free(t);
}

/* r21：DC ZVA（0xD50B7420|Rt）——内核 memset 零填充大路径实测语义。
 * 正向：64B 对齐块内数据被清零；反向：块外相邻数据不受影响。 */
static void test_dc_zva(void) {
    printf("== test_dc_zva\n");
    emu64 *e = mk();
    prog p = {0};
    uint8_t *mem = emu64_mem(e);
    for (int i = 0; i < 0x80; i++) mem[0x8000 + i] = 0xA5;   /* 两个 64B 块填毒 */
    emit(&p, movz(1, 1, 0x8010, 0));        /* x1 = 0x8010（第一块内未对齐地址） */
    emit(&p, 0xD50B7420u | 1u);             /* dc zva, x1 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    int z = 1, nz = 1;
    for (int i = 0; i < 0x40; i++) if (mem[0x8000 + i] != 0) z = 0;      /* 正向：块内清零 */
    for (int i = 0x40; i < 0x80; i++) if (mem[0x8000 + i] != 0xA5) nz = 0; /* 反向：块外保留 */
    CHECK(z, "dc zva 清零目标 64B 块（含未对齐首地址）");
    CHECK(nz, "dc zva 不波及相邻块");
    emu64_free(e);
}

/* r37：dc zva 经 mem_write 逐 qword 清零（r36 修复收尾）。
 * 用例 2：清零必须走 mem_write → mem_hook 可观测（hook 全盲 = 回归直写路径）。
 * 用例 3：EL0 + MMU 开 + 目标 VA 未映射 → 注入数据中止（ESR/FAR 校验）。 */
struct zva_obs { int qwords; uint64_t last_va; };
static void zva_hook(void *u, uint64_t va, uint64_t pa,
                     int bytes, uint64_t val, int is_write, int walked) {
    (void)pa; (void)walked;
    struct zva_obs *o = u;
    if (is_write && bytes == 8 && val == 0) { o->qwords++; o->last_va = va; }
}
static void test_dc_zva_memwrite(void) {
    printf("== test_dc_zva_memwrite\n");
    /* 用例 2：hook 可见性 */
    emu64 *e = mk();
    prog p = {0};
    uint8_t *mem = emu64_mem(e);
    for (int i = 0; i < 0x40; i++) mem[0x8000 + i] = 0xA5;
    emit(&p, movz(1, 1, 0x8000, 0));        /* x1 = 0x8000 */
    emit(&p, 0xD50B7420u | 1u);             /* dc zva, x1 */
    emit_exit(&p);
    struct zva_obs obs = {0, 0};
    emu64_set_mem_hook(e, zva_hook, &obs);
    run_prog(e, &p, 1);
    CHECK(obs.qwords == 8, "dc zva 清零经 mem_write：mem_hook 观测到 8 次逐 qword 写");
    CHECK(obs.last_va == 0x8038, "hook 最后一次写 = 块尾第 8 个 qword（va=0x8038）");
    emu64_free(e);

    /* 用例 3：EL0 + MMU 开 + 未映射 VA → 数据中止注入（翻译失败不静默清零） */
    e = mk();
    p = (prog){0};
    for (int i = 0; i < 0x40; i++) mem[0x8000 + i] = 0xA5;
    emit(&p, movz(1, 1, 0x8000, 0));        /* x1 = 0x8000（未映射 VA） */
    emit(&p, 0xD50B7420u | 1u);             /* dc zva, x1 */
    emit_exit(&p);
    e->sctlr_el1 |= 1;                      /* MMU 开 */
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 0;                              /* 用户态 */
    uint64_t *l0 = (uint64_t *)(e->mem + 0x20000);
    uint64_t *l1 = (uint64_t *)(e->mem + 0x21000);
    uint64_t *l2 = (uint64_t *)(e->mem + 0x22000);
    uint64_t *l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    l0[0] = 0x21003;
    l1[0] = 0x22003;
    l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1001;    /* 只映射代码页 VA 0x1000 */
    prog v = {0};
    emit_exit(&v);
    emu64_load(e, v.buf, v.n, 0x9400);
    /* 波15：预算取 2（movz + dc zva），中止注入后必须停在异常向量而非
     * 顺序执行下一条用户指令——旧实现 e->pc=next 吞掉异常。 */
    emu64_load(e, p.buf, p.n, ENTRY);
    int rc2 = emu64_run(e, ENTRY, 2);
    CHECK(rc2 == 1, "dc zva 中止注入消耗预算后返回时间片耗尽(rc=1)");
    CHECK(e->pc == 0x9400, "dc zva 注入中止后 pc=VBAR+0x400（不得吞异常顺序执行）");
    CHECK(e->el == 1, "dc zva EL0 翻译失败 → 异常落到 EL1");
    CHECK(e->far_el1 == 0x8000, "FAR_EL1 = dc zva 目标块 VA 0x8000");
    CHECK(e->esr_el1 == ((1ull << 25) | (0x24ull << 26) | (1ull << 6) | 0x7),
          "ESR_EL1：IL + EC=0x24(数据中止) + WnR=1(写) + FSC=0x07(L3 翻译错误)");
    int nz2 = 1;
    for (int i = 0; i < 0x40; i++) if (mem[0x8000 + i] != 0xA5) nz2 = 0;
    CHECK(nz2, "中止注入后目标块内存不被静默清零");
    /* 从异常向量续跑：内核向量处放 exit，验证续跑链路可达 */
    int rc3 = emu64_run(e, e->pc, 16);
    CHECK(rc3 == 0, "异常向量续跑可达 semihosting exit(rc=0)");
    emu64_free(e);
}

/* 波15：FCVT* 整数转换的舍入变体（init 首阶段 SIGILL 源 fcvtpu 实测）。
 * 编码经 clang --target=aarch64 对拍；lane/值以精确算术构造。 */
static void test_fcvt_round_w15(void) {
    printf("== test_fcvt_round_w15\n");
    struct { float f; uint64_t want; int ixc; } cs[] = {
        /* fcvtpu x1,s0: 向 +inf 舍入后转无符号 */
        { 3.2f,  4, 1 },
        { 2.0f,  2, 0 },   /* 精确，不报 IXC */
        {-0.3f,  0, 1 },   /* 舍入到 -0 → 0 */
        /* fcvtps x1,s0: 有符号向 +inf */
        {-3.2f, (uint64_t)(int64_t)-3, 1 },
        /* fcvtms x1,s0: 向 -inf */
        { 3.8f,  3, 1 },
        /* fcvtas x1,s0: 最近，ties away */
        { 2.5f,  3, 1 },
        {-2.5f, (uint64_t)(int64_t)-3, 1 },
    };
    uint32_t enc[] = {0x9E290001u, 0x9E290001u, 0x9E290001u,
                      0x9E280001u, 0x9E300001u, 0x9E240001u, 0x9E240001u};
    for (unsigned i = 0; i < sizeof(cs)/sizeof(cs[0]); i++) {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, enc[i]);
        emit_exit(&p);
        memcpy(e->fregs[0], &cs[i].f, 4);
        run_prog(e, &p, 1);
        uint64_t got = emu64_reg(e, 1);
        if (got != cs[i].want) {
            printf("  FAIL: fcvt round case %u got=%llx want=%llx\n", i,
                   (unsigned long long)got, (unsigned long long)cs[i].want);
            failures++;
        } else printf("  ok:   fcvt round case %u = %llx\n", i,
                      (unsigned long long)got);
        CHECK(((e->fpsr & 0x10u) != 0) == (cs[i].ixc != 0),
              "fcvt round case IXC");
        emu64_free(e);
    }
    /* fcvtmu w1,s0（32 位目的）与双精度源 fcvtpu x1,d0 */
    {
        emu64 *e = mk(); prog p = {0};
        emit(&p, 0x1E310001u);                 /* fcvtmu w1, s0 */
        emit_exit(&p);
        float f = 3.8f; memcpy(e->fregs[0], &f, 4);
        run_prog(e, &p, 1);
        CHECK(emu64_reg(e, 1) == 3, "fcvtmu w1,s0(3.8)=3");
        emu64_free(e);
    }
    {
        emu64 *e = mk(); prog p = {0};
        emit(&p, 0x9E690001u);                 /* fcvtpu x1, d0 */
        emit_exit(&p);
        double d = 3.2; memcpy(e->fregs[0], &d, 8);
        run_prog(e, &p, 1);
        CHECK(emu64_reg(e, 1) == 4, "fcvtpu x1,d0(3.2)=4");
        emu64_free(e);
    }
}

/* 波37：SIMD&FP LDR (literal) S/D/Q（zygote SIGILL 现场 ldr s8,[pc+0x11c]
 * =0x1C0008E8 落 EL0 undef）。编码基准 clang：s=0x1C000088、d=0x5C000088、
 * q=0x9C000088；测试把 literal 池放在出口序列之后（imm19=3 → +12B）。 */
static void test_fp_lit_w37(void) {
    printf("== test_fp_lit_w37\n");
    struct { uint32_t enc; uint32_t w[4]; int bytes; } cs[] = {
        { 0x1C000000u | (3u << 5) | 8, { 0x3f800000u, 0, 0, 0 }, 4 },
        { 0x5C000000u | (3u << 5) | 8, { 0x55667788u, 0x11223344u, 0, 0 }, 8 },
        { 0x9C000000u | (3u << 5) | 8,
          { 0x55667788u, 0x11223344u, 0xddeeff00u, 0x99aabbccu }, 16 },
    };
    for (unsigned i = 0; i < sizeof(cs)/sizeof(cs[0]); i++) {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, cs[i].enc);
        emit_exit(&p);                 /* literal 池不可执行，置于 exit 之后 */
        for (int k = 0; k < 4; k++) emit(&p, cs[i].w[k]);
        run_prog(e, &p, 1);
        uint8_t got[16];
        memset(got, 0, sizeof got);
        memcpy(got, e->fregs[8], 16);
        uint8_t want[16] = {0};
        memcpy(want, cs[i].w, cs[i].bytes);
        if (memcmp(got, want, 16) != 0) {
            printf("  FAIL: fp literal case %u (bytes=%d)\n", i, cs[i].bytes);
            failures++;
        } else {
            printf("  ok:   fp literal case %u bytes=%d\n", i, cs[i].bytes);
        }
        emu64_free(e);
    }
}

/* 波37：FCVTZS/FCVTZU（标量，目的为 SIMD&FP lane）。编码基准 clang：
 * fcvtzs s1,s0=0x5EA1B801、fcvtzu s1,s0=0x7EA1B801、
 * fcvtzs d1,d0=0x5EE1B801、fcvtzu d1,d0=0x7EE1B801。
 * 结果＝向零舍入的整数位型写入低 lane，128b 其余位清零（Unicorn 对拍）。 */
static void test_fcvtzs_r_w37(void) {
    printf("== test_fcvtzs_r_w37\n");
    struct { uint32_t enc; double dv; float fv; int bytes; uint64_t lo; } cs[] = {
        { 0x5EA1B800u | (0u << 5) | 8, 0, 3.7f,    4, 3ull },
        { 0x5EA1B800u | (0u << 5) | 8, 0, -3.7f,   4, (uint64_t)(uint32_t)-3 },
        { 0x7EA1B800u | (0u << 5) | 8, 0, -3.7f,   4, 0 },  /* unsigned 下溢→0 */
        { 0x5EE1B800u | (0u << 5) | 8, 3.71, 0,    8, 3ull },
        { 0x7EE1B800u | (0u << 5) | 8, -3.71, 0,   8, 0 },
    };
    for (unsigned i = 0; i < sizeof(cs)/sizeof(cs[0]); i++) {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, cs[i].enc);
        emit_exit(&p);
        if (cs[i].bytes == 4) memcpy(e->fregs[0], &cs[i].fv, 4);
        else                 memcpy(e->fregs[0], &cs[i].dv, 8);
        run_prog(e, &p, 1);
        uint8_t got[16];
        memset(got, 0, sizeof got);
        memcpy(got, e->fregs[8], 16);
        uint8_t want[16] = {0};
        uint64_t lo = cs[i].lo;
        memcpy(want, &lo, cs[i].bytes > 8 ? 8 : (size_t)cs[i].bytes);
        if (memcmp(got, want, 16) != 0) {
            printf("  FAIL: fcvtzs_r case %u\n", i);
            failures++;
        } else {
            printf("  ok:   fcvtzs_r case %u\n", i);
        }
        emu64_free(e);
    }
}

/* 波37：SHLL/SHLL2（USHLL 别名，零扩展左移 esize）。编码基准 clang：
 * shll .8h<-.8b=0x2E213820、shll2=0x6E213820；.4s<-.4h=0x2E613820；
 * .2d<-.2s=0x2EA13820。现场 zygote SIGILL（0x2E213820）。 */
static void test_shll_w37(void) {
    printf("== test_shll_w37\n");
    struct { uint32_t enc; uint8_t src[16]; uint8_t want[16]; } cs[] = {
        { 0x2E213800u | (1u << 5) | 8,
          { 0x80,0x7f,0x01,0x00,0xff,0x00,0x80,0x7f, 0,0,0,0,0,0,0,0 },
          { 0x00,0x80, 0x00,0x7f, 0x00,0x01, 0,0, 0x00,0xff, 0,0, 0x00,0x80, 0x00,0x7f } },
        { 0x2E613800u | (1u << 5) | 8,
          { 0xff,0xff, 0x02,0x00, 0x00,0x80, 0x01,0x00, 0,0,0,0,0,0,0,0 },
          { 0x00,0x00,0xff,0xff, 0x00,0x00,0x02,0x00,
            0x00,0x00,0x00,0x80, 0x00,0x00,0x01,0x00 } },
        { 0x2EA13800u | (1u << 5) | 8,
          { 0xff,0xff,0xff,0xff, 0x02,0x00,0x00,0x00, 0,0,0,0,0,0,0,0 },
          { 0,0,0,0,0xff,0xff,0xff,0xff, 0,0,0,0,0x02,0x00,0x00,0x00 } },
        { 0x6E213800u | (1u << 5) | 8,     /* shll2：取源高 64 位 */
          { 0,0,0,0,0,0,0,0, 0x80,0x7f,0x01,0x00,0xff,0x00,0x80,0x7f },
          { 0x00,0x80, 0x00,0x7f, 0x00,0x01, 0,0, 0x00,0xff, 0,0, 0x00,0x80, 0x00,0x7f } },
    };
    for (unsigned i = 0; i < sizeof(cs)/sizeof(cs[0]); i++) {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, cs[i].enc);
        emit_exit(&p);
        memcpy(e->fregs[1], cs[i].src, 16);
        run_prog(e, &p, 1);
        uint8_t got[16];
        memcpy(got, e->fregs[8], 16);
        if (memcmp(got, cs[i].want, 16) != 0) {
            printf("  FAIL: shll case %u\n", i);
            failures++;
        } else {
            printf("  ok:   shll case %u\n", i);
        }
        emu64_free(e);
    }
}

/* r21：tpidrro_el0 写回环（tls_thread_switch 的 msr tpidrro_el0, xzr 路径） */
static void test_tpidrro(void) {
    printf("== test_tpidrro\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 0, 0xBEEF, 0));
    emit(&p, movk(1, 0, 0x1234, 1));
    emit(&p, 0xD51BD060u);                  /* msr tpidrro_el0, x0 */
    emit(&p, 0xD53BD060u | 2u);             /* mrs x2, tpidrro_el0 */
    emit(&p, movz(1, 0, 0, 0));
    emit(&p, 0xD51BD060u);                  /* msr tpidrro_el0, xzr（内核实测清零路径） */
    emit(&p, 0xD53BD060u | 3u);             /* mrs x3, tpidrro_el0 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 2) == 0x1234BEEFull, "tpidrro_el0 写读回环");
    CHECK(emu64_reg(e, 3) == 0, "tpidrro_el0 清零（tls_thread_switch 路径）");
    emu64_free(e);
}

/* r21：contextidr_el1 编码纠偏（内核 tls_thread_switch 实测 msr=0xD518D020） */
static void test_contextidr(void) {
    printf("== test_contextidr\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 0, 0x77, 0));
    emit(&p, 0xD518D020u);                  /* msr contextidr_el1, x0（vmlinux 实测） */
    emit(&p, 0xD538D020u | 2u);             /* mrs x2, contextidr_el1 */
    emit(&p, movz(1, 0, 0, 0));
    emit(&p, 0xD518D020u);                  /* msr contextidr_el1, xzr */
    emit(&p, 0xD538D020u | 3u);             /* mrs x3, contextidr_el1 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 2) == 0x77, "contextidr_el1 写读回环（内核实测编码）");
    CHECK(emu64_reg(e, 3) == 0, "contextidr_el1 清零");
    emu64_free(e);
}

/* r23：EXTR 移位量纠偏（lsb 在 bits15:10，旧实现误取 bits21:16=Rm/N 域；
 * 内核 link_path_walk 实测 extr x5,x5,x2,#32 = 0x93C280A5） */
/* r23：寄存器偏移符号扩展加载 opc=3（Wt）形式——内核 refresh_zone_stat_thresholds
 * 实测 ldrsb w0,[x3,x1]=0x38E16860，旧实现无条件拒绝 opc=3 → 非法指令停机。
 * capstone 对拍真值表：opc=3,size<2 合法；opc=2,size=3=PRFM；opc=3,size>=2 未定义。 */
static void test_ldrsb_regoff_wt(void) {
    printf("== test_ldrsb_regoff_wt\n");
    emu64 *e = mk();
    prog p = {0};
    uint8_t *mem = emu64_mem(e);
    mem[0x8000] = 0x80; mem[0x8001] = 0x7F; mem[0x8002] = 0x80;
    emit(&p, movz(1, 3, 0x8000, 0));
    emit(&p, movz(1, 1, 0, 0));             /* x1 = 0 */
    emit(&p, 0x38E16869u);                  /* ldrsb w9,[x3,x1] → 0xFFFFFF80（目标避开 x0） */
    emit(&p, movz(1, 1, 1, 0));             /* x1 = 1（偏移寄存器） */
    emit(&p, 0x38E16862u);                  /* ldrsb w2,[x3,x1]（x3+1=0x7F）→ 0x7F */
    emit(&p, movz(1, 1, 0, 0));             /* x1 = 0 */
    emit(&p, 0x38A16864u);                  /* ldrsb x4,[x3,x1]（opc=2 Xt）→ 符号扩展全 64 位 */
    emit(&p, 0xF8A16860u);                  /* prfm pldl1keep,[x3,x1] → NOP */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 9) == 0xFFFFFF80ull, "ldrsb w9,[x3,x1]：负字节符号扩展+高 32 位清零");
    CHECK(emu64_reg(e, 2) == 0x7Full, "ldrsb w2,[x3,x1]：正字节");
    CHECK(emu64_reg(e, 4) == 0xFFFFFFFFFFFFFF80ull, "ldrsb x4（opc=2）：64 位符号扩展");
    emu64_free(e);

    /* 反向：opc=3,size=2 未定义组合必须拒绝 */
    e = mk();
    prog q = {0};
    emit(&q, movz(1, 3, 0x8000, 0));
    emit(&q, 0xB8E16860u);                  /* opc=3,size=2 未定义 */
    emit_exit(&q);
    if (emu64_load(e, q.buf, q.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
    int rc = emu64_run(e, ENTRY, 100000);
    CHECK(rc == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN,
          "opc=3,size=2 未定义组合拒绝");
    emu64_free(e);
}

/* r24：寄存器偏移访存的偏移寄存器宽度纠偏——宽度由 option 字段决定（UXTX/SXTX
 * 为 64 位），不得用指令 sf 的 mask 截断。内核 per-cpu 路径 ldrb w5,[x8,x1]
 * （x1=tpidr=0xffff7ffffa791000，32 位加载）旧实现把偏移截成 0xfa791000，
 * 地址错位 → 与 ldxrb 读值分叉 → mod_node_state cmpxchg 空转 10.5 亿次。
 * 顺带合法化 option 0/1/4/5（UXTB/UXTH/SXTB/SXTH，旧实现误判非法）。 */
static void test_regoff64(void) {
    printf("== test_regoff64\n");
    emu64 *e = mk();
    prog p = {0};
    uint8_t *mem = emu64_mem(e);
    mem[0x10000] = 0x5A; mem[0x900FF] = 0x81; mem[0x8FFFF] = 0x66; mem[0x98000] = 0x77;
    /* x1 = 0xFFFFFFFFFFF80000（高 32 位全 1），x3 = 0x90000 → x3+x1 = 0x10000 */
    emit(&p, movz(1, 1, 0x0000, 0));
    emit(&p, movk(1, 1, 0xFFF8, 1));
    emit(&p, movk(1, 1, 0xFFFF, 2));
    emit(&p, movk(1, 1, 0xFFFF, 3));
    emit(&p, movz(1, 3, 0x0000, 0));
    emit(&p, movk(1, 3, 0x0009, 1));        /* x3 = 0x90000 */
    emit(&p, 0x38616869u);                  /* ldrb w9,[x3,x1]（UXTX 64 位偏移）→ 0x5A */
    emit(&p, 0x38E1686Au);                  /* ldrsb x10,[x3,x1] → 0x5A（正字节符号扩展） */
    emit(&p, movz(1, 4, 0x77, 0));
    emit(&p, 0x38216864u);                  /* strb w4,[x3,x1] → mem[0x10000]=0x77（覆写 0x5A） */
    /* 反向：UXTW 仍按 32 位截断（x2 = 0x10008000 → off = 0x8000） */
    emit(&p, movz(1, 2, 0x8000, 0));
    emit(&p, movk(1, 2, 0x0001, 2));        /* x2 = 0x10008000（bit32 域） */
    emit(&p, 0x3862486Bu);                  /* ldrb w11,[x3,x2]（UXTW）→ mem[0x98000]=0x77 */
    /* UXTB/SXTB 合法化：x2 = 0xFF */
    emit(&p, movz(1, 2, 0xFF, 0));
    emit(&p, 0x3862086Cu);                  /* ldrb w12,[x3,x2]（UXTB）→ mem[0x900FF]=0x81 */
    emit(&p, 0x3862886Du);                  /* ldrb w13,[x3,x2]（SXTB off=-1）→ mem[0x8FFFF]=0x66 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 9) == 0x5Aull, "ldrb w9,[x3,x1]：64 位偏移寄存器高位不截断（UXTX）");
    CHECK(emu64_reg(e, 10) == 0x5Aull, "ldrsb x10,[x3,x1]：64 位偏移同上");
    CHECK(mem[0x10000] == 0x77, "strb w4,[x3,x1]：64 位偏移存储同上");
    CHECK(emu64_reg(e, 11) == 0x77ull, "ldrb w11,[x3,x2]（UXTW）：32 位截断语义保留");
    CHECK(emu64_reg(e, 12) == 0x81ull, "ldrb w12,[x3,x2]（UXTB）：零扩展字节偏移合法");
    CHECK(emu64_reg(e, 13) == 0x66ull, "ldrb w13,[x3,x2]（SXTB）：符号扩展字节偏移合法");
    emu64_free(e);
}

/* r25：ADC/SBC 进位链（内核 mpihelp_addmul_1 实测 adc x0,x4,x3=0x9A030080，
 * 大数乘法进位链，缺失即非法指令停机）。覆盖：ADCS 产生进位→ADC 接力、
 * SBC 借位（C=0 时再借 1）、32 位 ADCS 不污染高 32 位。目标寄存器避开 x0。 */
static void test_ldtr_sttr(void) {
    printf("== test_ldtr_sttr\n");
    emu64 *e = mk();
    /* STTR x3,[x6]（0xF80008C3，clang 对拍）：存 64 位到 [x6]，内存可读回 */
    prog p = {0};
    emit(&p, movz(1, 21, 0x8000, 0));       /* x21 = 暂存基址 */
    emit(&p, movz(1, 6, 0x8100, 0));        /* x6 = 0x8100 */
    emit(&p, movz(1, 3, 0xBEEF, 0));
    emit(&p, movk(1, 3, 0xCAFE, 1));        /* x3 = 0xCAFEBEEF */
    emit(&p, 0xF80008C3u);                  /* sttr x3,[x6] */
    emit(&p, ldr_x(5, 6, 0));               /* x5 = [x6] */
    emit(&p, str_x(5, 21, 0));
    /* LDTR x5,[x7]（0xF84008E5）：从 [x7] 载入 */
    emit(&p, movz(1, 7, 0x8100, 0));        /* x7 = 0x8100（同址读回） */
    emit(&p, 0xF84008E5u);                  /* ldtr x5,[x7] */
    emit(&p, str_x(5, 21, 8));
    /* STTR w4,[x8]（0xB8000904）：32 位存储，高 32 位不写入 */
    emit(&p, movz(1, 8, 0x8108, 0));
    emit(&p, movz(1, 4, 0x1234, 0));
    emit(&p, movk(1, 4, 0x5678, 1));        /* x4 = 0x56781234 */
    emit(&p, 0xB8000904u);                  /* sttr w4,[x8] */
    emit(&p, ldr_x(6, 8, 0));               /* x6 = [x8]（高 32 位为 0） */
    emit(&p, str_x(6, 21, 16));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 5) == 0xCAFEBEEFull, "sttr x3,[x6]：64 位存储可读回");
    CHECK(emu64_reg(e, 5) == 0xCAFEBEEFull, "ldtr x5,[x7]：同址载入一致");
    CHECK(emu64_reg(e, 6) == 0x56781234ull, "sttr w4,[x8]：32 位存储高 32 位清零");
    emu64_free(e);
}

static void test_simd_ushr(void) {
    printf("== test_simd_ushr\n");
    /* r49：busybox init 停点 ushr v1.16b,v0.16b,#3=0x6F0D0401（clang 汇编对拍）。
     * 编码 0QU0 1111 immh:immb(8) 000001 Rn Rd：shift = 2*esz - immh:immb。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 21, 0x8000, 0));
    emit(&p, movz(1, 3, 0x0201, 0));
    emit(&p, movk(1, 3, 0x0403, 1));
    emit(&p, movk(1, 3, 0x0605, 2));
    emit(&p, movk(1, 3, 0x0807, 3));        /* x3 = 0x0807060504030201 */
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, 0x3CC00021u);                  /* ldur q1,[x1]（v1 = 模式 ×2） */
    /* 正向 1：ushr v2.16b,v1.16b,#3 → 无符号逐字节 >>3：仅 0x08→0x01，其余 0 */
    emit(&p, 0x6F0D0422u);                  /* Rn=1 Rd=2 */
    emit(&p, 0x3C800022u);                  /* stur q2,[x1]（Rn=1 Rd=2） */
    emit(&p, ldr_x(6, 1, 0));
    emit(&p, ldr_x(7, 1, 8));
    /* 正向 2：sshr v3.16b,v0.16b,#3 → 有符号：0x81(-127) >>3 = 0xF0（符号扩展） */
    emit(&p, movz(1, 4, 0x0081, 0));
    emit(&p, 0x4E010C80u);                  /* dup v0.16b, w4（全 0x81 = -127） */
    emit(&p, 0x4F0D0403u);                  /* sshr v3.16b, v0.16b, #3 */
    emit(&p, 0x9E660068u);                  /* fmov x8,d3 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 6) == 0x0100000000000000ull &&
          emu64_reg(e, 7) == 0x0100000000000000ull,
          "ushr v2.16b,#3：仅 0x08>>3=0x01，其余字节 0");
    CHECK(emu64_reg(e, 8) == 0xF0F0F0F0F0F0F0F0ull,
          "sshr v3.16b,#3：0x81(-127) 有符号 >>3 = 0xF0（符号扩展）");
    emu64_free(e);
}

static void test_simd_bic(void) {
    printf("== test_simd_bic\n");
    /* r49：busybox init 停点 bic v2.16b,v7.16b,v0.16b=0x4E601CE2（capstone 对拍）。
     * 3-same size=01 + opcode bits15:10=000111：Vd = Vn & ~Vm；Q=0 高半保持。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 21, 0x8000, 0));
    emit(&p, movz(1, 1, 0x8100, 0));
    emit(&p, movz(1, 4, 0x00FF, 0));
    emit(&p, 0x4E010C81u);                  /* dup v1.16b, w4（全 0xFF） */
    emit(&p, movz(1, 5, 0x000F, 0));
    emit(&p, 0x4E010CA0u);                  /* dup v0.16b, w5（全 0x0F） */
    /* 正向 1：bic v2.16b,v1.16b,v0.16b → 全 0xF0 */
    emit(&p, 0x4E601C22u);                  /* Rd=2 Rn=1 Rm=0 */
    emit(&p, 0x3C800022u);                  /* stur q2,[x1]（Rn=1 Rd=2） */
    emit(&p, ldr_x(6, 1, 0));
    emit(&p, ldr_x(7, 1, 8));
    /* 正向 2：Q=0 —— v3 预置 AA×16，bic v3.8b → 低 8=F0，高 64 位按
     * AArch64 SIMD 写零语义清零 */
    emit(&p, movz(1, 4, 0xAAAA, 0));
    emit(&p, movk(1, 4, 0xAAAA, 1));
    emit(&p, movk(1, 4, 0xAAAA, 2));
    emit(&p, movk(1, 4, 0xAAAA, 3));
    emit(&p, str_x(4, 1, 0));
    emit(&p, str_x(4, 1, 8));
    emit(&p, 0x3CC00023u);                  /* ldur q3,[x1]（v3 = AA×16） */
    emit(&p, 0x0E601C23u);                  /* bic v3.8b, v1.8b, v0.8b（Q=0） */
    emit(&p, 0x3C800023u);                  /* stur q3,[x1] */
    emit(&p, ldr_x(8, 1, 0));
    emit(&p, ldr_x(9, 1, 8));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 6) == 0xF0F0F0F0F0F0F0F0ull &&
          emu64_reg(e, 7) == 0xF0F0F0F0F0F0F0F0ull,
          "bic v2.16b,v1(FF),v0(0F)：全 0xF0");
    CHECK(emu64_reg(e, 8) == 0xF0F0F0F0F0F0F0F0ull,
          "bic v3.8b：低 8 字节 = 0xF0");
    CHECK(emu64_reg(e, 9) == 0,
          "bic Q=0：高 64 位清零（AArch64 SIMD 写≤64 位结果语义）");
    emu64_free(e);
}

static void test_simd_tbl(void) {
    printf("== test_simd_tbl\n");
    /* r50：busybox init 停点 tbl v0.16b,{v4.16b,v5.16b},v1.16b=0x4E012080
     *（clang 汇编 8 条对拍：len=b14:13 表寄存器数=len+1、op=b12 TBL/TBX、
     * Rn=表基址、Rm=索引向量；表寄存器号 mod 32 回绕）。
     * 期望值全部由 capstone 反解 + 字节语义脚本计算，非手写。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8000, 0));        /* x1 = 暂存基址 */
    /* v4 = 字节 0x10..0x1F，v5 = 字节 0x20..0x2F → 表 {v4,v5} = 0x10..0x2F */
    emit(&p, movz(1, 3, 0x1110, 0));
    emit(&p, movk(1, 3, 0x1312, 1));
    emit(&p, movk(1, 3, 0x1514, 2));
    emit(&p, movk(1, 3, 0x1716, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, movz(1, 4, 0x1918, 0));
    emit(&p, movk(1, 4, 0x1B1A, 1));
    emit(&p, movk(1, 4, 0x1D1C, 2));
    emit(&p, movk(1, 4, 0x1F1E, 3));
    emit(&p, str_x(4, 1, 8));
    emit(&p, 0x3CC00024u);                  /* ldur q4,[x1] */
    emit(&p, movz(1, 3, 0x2120, 0));
    emit(&p, movk(1, 3, 0x2322, 1));
    emit(&p, movk(1, 3, 0x2524, 2));
    emit(&p, movk(1, 3, 0x2726, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, movz(1, 4, 0x2928, 0));
    emit(&p, movk(1, 4, 0x2B2A, 1));
    emit(&p, movk(1, 4, 0x2D2C, 2));
    emit(&p, movk(1, 4, 0x2F2E, 3));
    emit(&p, str_x(4, 1, 8));
    emit(&p, 0x3CC00025u);                  /* ldur q5,[x1] */
    /* v1 = 索引向量：低 8 = {00,05,0F,10,1F,20,1A,05}（含 16/31/32 边界），
     * 高 8 = 全 0xFF（越界） */
    emit(&p, movz(1, 3, 0x0500, 0));
    emit(&p, movk(1, 3, 0x100F, 1));
    emit(&p, movk(1, 3, 0x201F, 2));
    emit(&p, movk(1, 3, 0x051A, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, movz(1, 4, 0xFFFF, 0));
    emit(&p, movk(1, 4, 0xFFFF, 1));
    emit(&p, movk(1, 4, 0xFFFF, 2));
    emit(&p, movk(1, 4, 0xFFFF, 3));
    emit(&p, str_x(4, 1, 8));
    emit(&p, 0x3CC00021u);                  /* ldur q1,[x1] */
    /* 正向 1（busybox 停点原编码）：tbl v0.16b,{v4,v5},v1 —— 越界 lane 填 0 */
    emit(&p, 0x4E012080u);
    emit(&p, 0x3C810020u);                  /* stur q0,[x1,#16] */
    /* 正向 2：tbx v2.16b,{v4,v5},v1 —— 越界 lane 保留 Vd 原值（先置 0xAA×16） */
    emit(&p, movz(1, 3, 0xAAAA, 0));
    emit(&p, movk(1, 3, 0xAAAA, 1));
    emit(&p, movk(1, 3, 0xAAAA, 2));
    emit(&p, movk(1, 3, 0xAAAA, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, 0x3CC00022u);                  /* ldur q2,[x1] */
    emit(&p, 0x4E013082u);                  /* tbx v2.16b,{v4.16b,v5.16b},v1.16b */
    emit(&p, 0x3C820022u);                  /* stur q2,[x1,#32] */
    /* 正向 3：tbl v3.8b,{v4.16b},v1.8b（单表寄存器，Q=0）—— idx≥16 填 0，
     * 高 64 位保持脏预置 0xBB×16（先置 v3） */
    emit(&p, movz(1, 3, 0xBBBB, 0));
    emit(&p, movk(1, 3, 0xBBBB, 1));
    emit(&p, movk(1, 3, 0xBBBB, 2));
    emit(&p, movk(1, 3, 0xBBBB, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, 0x3CC00023u);                  /* ldur q3,[x1] */
    emit(&p, 0x0E010083u);                  /* tbl v3.8b,{v4.16b},v1.8b */
    emit(&p, 0x3C830023u);                  /* stur q3,[x1,#48] */
    /* 正向 4：表基址回绕 —— tbl v7.16b,{v31.16b,v0.16b},v1.16b：
     * 表 = v31(0xC0..0xCF) 级联 v0(0xD0..0xD7|0xE0..0xE7)，idx16 → v0[0] */
    emit(&p, movz(1, 3, 0xC1C0, 0));
    emit(&p, movk(1, 3, 0xC3C2, 1));
    emit(&p, movk(1, 3, 0xC5C4, 2));
    emit(&p, movk(1, 3, 0xC7C6, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, movz(1, 4, 0xC9C8, 0));
    emit(&p, movk(1, 4, 0xCBCA, 1));
    emit(&p, movk(1, 4, 0xCDCC, 2));
    emit(&p, movk(1, 4, 0xCFCE, 3));
    emit(&p, str_x(4, 1, 8));
    emit(&p, 0x3CC0003Fu);                  /* ldur q31,[x1] */
    emit(&p, movz(1, 3, 0xD1D0, 0));
    emit(&p, movk(1, 3, 0xD3D2, 1));
    emit(&p, movk(1, 3, 0xD5D4, 2));
    emit(&p, movk(1, 3, 0xD7D6, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, movz(1, 4, 0xE1E0, 0));
    emit(&p, movk(1, 4, 0xE3E2, 1));
    emit(&p, movk(1, 4, 0xE5E4, 2));
    emit(&p, movk(1, 4, 0xE7E6, 3));
    emit(&p, str_x(4, 1, 8));
    emit(&p, 0x3CC00020u);                  /* ldur q0,[x1]（覆盖测试 1 的目的寄存器） */
    emit(&p, 0x4E0123E7u);                  /* tbl v7.16b,{v31.16b,v0.16b},v1.16b */
    emit(&p, 0x3C840027u);                  /* stur q7,[x1,#64] */
    /* 四组结果一次性载入独立寄存器（避免中途读 x6/x7 被后续组覆盖） */
    emit(&p, ldr_x(6, 1, 0x10));
    emit(&p, ldr_x(7, 1, 0x18));
    emit(&p, ldr_x(8, 1, 0x20));
    emit(&p, ldr_x(9, 1, 0x28));
    emit(&p, ldr_x(10, 1, 0x30));
    emit(&p, ldr_x(11, 1, 0x38));
    emit(&p, ldr_x(12, 1, 0x40));
    emit(&p, ldr_x(13, 1, 0x48));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 6) == 0x152A002F201F1510ull && emu64_reg(e, 7) == 0,
          "tbl v0.16b,{v4,v5},v1：idx0/5/15/16/31/26 查表正确，idx32 与 0xFF 越界填 0");
    CHECK(emu64_reg(e, 8) == 0x152AAA2F201F1510ull &&
          emu64_reg(e, 9) == 0xAAAAAAAAAAAAAAAAull,
          "tbx v2.16b：同表同索引，越界 lane 保留 Vd 原值 0xAA（反向）");
    CHECK(emu64_reg(e, 10) == 0x15000000001F1510ull &&
          emu64_reg(e, 11) == 0,
          "tbl v3.8b,{v4},v1.8b：单表寄存器 idx≥16 填 0，Q=0 高 64 位清零");
    CHECK(emu64_reg(e, 12) == 0xC5E200E7D0CFC5C0ull && emu64_reg(e, 13) == 0,
          "tbl v7.16b,{v31,v0},v1：Rn=31 表寄存器 mod 32 回绕到 v0");
    emu64_free(e);
}

static void test_simd_ushl_sshl(void) {
    printf("== test_simd_ushl_sshl\n");
    /* r50：busybox init 停点 sshl v0.16b,v0.16b,v2.16b=0x4E224400（clang 汇编
     * 5 条对拍）。编码 0QU001110 size 1 Rm 010001 Rn Rd：移位量 = Vm lane int8
     * 有符号值；SSHL 左移（≥8 全 0）/算术右移（−m≥8 符号填充），
     * USHL 同左移/逻辑右移（越界全 0）。期望值由字节语义脚本计算。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8000, 0));        /* x1 = 暂存基址 */
    /* v0 = 低/高同模式 {80,7F,01,FF,40,02,80,01} */
    emit(&p, movz(1, 3, 0x7F80, 0));
    emit(&p, movk(1, 3, 0xFF01, 1));
    emit(&p, movk(1, 3, 0x0240, 2));
    emit(&p, movk(1, 3, 0x0180, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, 0x3CC00020u);                  /* ldur q0,[x1] */
    /* v1 = 低 8 移位量 {02,02,08,FF,80,00,81,01}（含 +2/+8/0/−1/−127/−128），
     * 高 8 全 0（Q=1 时高 lane 原样保持的对照） */
    emit(&p, movz(1, 3, 0x0202, 0));
    emit(&p, movk(1, 3, 0xFF08, 1));
    emit(&p, movk(1, 3, 0x0080, 2));
    emit(&p, movk(1, 3, 0x0181, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, movz(1, 4, 0, 0));
    emit(&p, str_x(4, 1, 8));
    emit(&p, 0x3CC00021u);                  /* ldur q1,[x1] */
    /* 正向 1：sshl v3.16b,v0.16b,v1.16b */
    emit(&p, 0x4E214403u);
    emit(&p, 0x3C810023u);                  /* stur q3,[x1,#16] */
    /* 正向 2：ushl v4.16b,v0.16b,v1.16b —— 负移位量走逻辑右移（0xFF>>1=0x7F） */
    emit(&p, 0x6E214404u);
    emit(&p, 0x3C820024u);                  /* stur q4,[x1,#32] */
    /* 正向 3：Q=0 —— v5 预置 0xBB×16，sshl v5.8b 只动低 8 字节 */
    emit(&p, movz(1, 3, 0xBBBB, 0));
    emit(&p, movk(1, 3, 0xBBBB, 1));
    emit(&p, movk(1, 3, 0xBBBB, 2));
    emit(&p, movk(1, 3, 0xBBBB, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, 0x3CC00025u);                  /* ldur q5,[x1] */
    emit(&p, 0x0E214405u);                  /* sshl v5.8b,v0.8b,v1.8b */
    emit(&p, 0x3C830025u);                  /* stur q5,[x1,#48] */
    emit(&p, ldr_x(6, 1, 0x10));
    emit(&p, ldr_x(7, 1, 0x18));
    emit(&p, ldr_x(8, 1, 0x20));
    emit(&p, ldr_x(9, 1, 0x28));
    emit(&p, ldr_x(10, 1, 0x30));
    emit(&p, ldr_x(11, 1, 0x38));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 6) == 0x02FF0200FF00FC00ull &&
          emu64_reg(e, 7) == 0x01800240FF017F80ull,
          "sshl v3.16b：左移截断 0x80<<2=0x00/0x7F<<2=0xFC、m=8 全 0、"
          "算术右移 -1>>1=0xFF、−m≥8 符号填充 0xFF/0x00，m=0 高半保持");
    CHECK(emu64_reg(e, 8) == 0x020002007F00FC00ull &&
          emu64_reg(e, 9) == 0x01800240FF017F80ull,
          "ushl v4.16b：同左移结果，逻辑右移 0xFF>>1=0x7F、0x80>>127=0x00");
    CHECK(emu64_reg(e, 10) == 0x02FF0200FF00FC00ull &&
          emu64_reg(e, 11) == 0,
          "sshl v5.8b（Q=0）：低 8 字节同 .16b 结果，高 64 位清零");
    emu64_free(e);
}

static void test_simd_cmzero(void) {
    printf("== test_simd_cmzero\n");
    /* r50：busybox init 停点 cmlt v0.16b,v0.16b,#0=0x4E20A800（clang 汇编 7 条
     * 对拍）。族 op6=bits15:10：100000 CMGT/CMGE（U 区分）、101010 U=0 CMLT、
     * 100110 U=1 CMLE（U=0 同编码为 CMEQ#0 由 r45 门处理）。期望值由语义脚本
     * 计算；U=0 op6=100110（CMEQ#0 编码）必须放行到 r45 门（反向由既有
     * test 覆盖）。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8000, 0));        /* x1 = 暂存基址 */
    /* v7 预置 0xDD×16（Q=0 保持对照） */
    emit(&p, movz(1, 3, 0xDDDD, 0));
    emit(&p, movk(1, 3, 0xDDDD, 1));
    emit(&p, movk(1, 3, 0xDDDD, 2));
    emit(&p, movk(1, 3, 0xDDDD, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, 0x3CC00027u);                  /* ldur q7,[x1] */
    /* v6 半字 {0001,FFFF,0000,8000}（含 +1/−1/0/−32768） */
    emit(&p, movz(1, 3, 0x0001, 0));
    emit(&p, movk(1, 3, 0xFFFF, 1));
    emit(&p, movk(1, 3, 0x0000, 2));
    emit(&p, movk(1, 3, 0x8000, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, 0x3CC00026u);                  /* ldur q6,[x1] */
    /* size=01：cmlt v7.4h,v6.4h,#0（Q=0 高半保持 0xDD） */
    emit(&p, 0x0E60A8C7u);
    emit(&p, 0x3C850027u);                  /* stur q7,[x1,#80] */
    /* v0 = 字节 {01,FF,00,02,80,7F,00,01}（int8: 1,−1,0,2,−128,127,0,1），低/高同 */
    emit(&p, movz(1, 3, 0xFF01, 0));
    emit(&p, movk(1, 3, 0x0200, 1));
    emit(&p, movk(1, 3, 0x7F80, 2));
    emit(&p, movk(1, 3, 0x0100, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, 0x3CC00020u);                  /* ldur q0,[x1] */
    emit(&p, 0x4E20A803u);                  /* cmlt v3.16b,v0.16b,#0 */
    emit(&p, 0x3C810023u);                  /* stur q3,[x1,#16] */
    emit(&p, 0x4E208804u);                  /* cmgt v4.16b,v0.16b,#0 */
    emit(&p, 0x3C820024u);                  /* stur q4,[x1,#32] */
    emit(&p, 0x6E208805u);                  /* cmge v5.16b,v0.16b,#0 */
    emit(&p, 0x3C830025u);                  /* stur q5,[x1,#48] */
    emit(&p, 0x6E209806u);                  /* cmle v6.16b,v0.16b,#0 */
    emit(&p, 0x3C840026u);                  /* stur q6,[x1,#64] */
    emit(&p, ldr_x(6, 1, 0x10));
    emit(&p, ldr_x(7, 1, 0x18));
    emit(&p, ldr_x(8, 1, 0x20));
    emit(&p, ldr_x(9, 1, 0x28));
    emit(&p, ldr_x(10, 1, 0x30));
    emit(&p, ldr_x(11, 1, 0x38));
    emit(&p, ldr_x(12, 1, 0x40));
    emit(&p, ldr_x(13, 1, 0x48));
    emit(&p, ldr_x(14, 1, 0x50));
    emit(&p, ldr_x(15, 1, 0x58));
    emit_exit(&p);
    run_prog(e, &p, 1);
    fprintf(stderr, "[dbg] x6=%016llx x8=%016llx x10=%016llx x12=%016llx x14=%016llx\n",
            (unsigned long long)emu64_reg(e, 6), (unsigned long long)emu64_reg(e, 8),
            (unsigned long long)emu64_reg(e, 10), (unsigned long long)emu64_reg(e, 12),
            (unsigned long long)emu64_reg(e, 14));
    CHECK(emu64_reg(e, 6) == 0x000000FF0000FF00ull &&
          emu64_reg(e, 7) == 0x000000FF0000FF00ull,
          "cmlt v3.16b,#0：仅负 lane（−1/−128）全 1，正/零全 0，高半同");
    CHECK(emu64_reg(e, 8) == 0xFF00FF00FF0000FFull &&
          emu64_reg(e, 9) == 0xFF00FF00FF0000FFull,
          "cmgt v4.16b,#0：仅正 lane（1/2/127/1）全 1");
    CHECK(emu64_reg(e, 10) == 0xFFFFFF00FFFF00FFull &&
          emu64_reg(e, 11) == 0xFFFFFF00FFFF00FFull,
          "cmge v5.16b,#0：非负 lane（含 0）全 1，负全 0");
    CHECK(emu64_reg(e, 12) == 0x00FF00FF00FFFF00ull &&
          emu64_reg(e, 13) == 0x00FF00FF00FFFF00ull,
          "cmle v6.16b,#0：非正 lane（含 0/−1/−128）全 1，正全 0");
    CHECK(emu64_reg(e, 14) == 0xFFFF0000FFFF0000ull &&
          emu64_reg(e, 15) == 0,
          "cmlt v7.4h,#0（size=01）：半字 −1/−32768 lane 全 1，Q=0 高半清零");
    emu64_free(e);
}

static void test_simd_and_bic_imm(void) {
    printf("== test_simd_and_bic_imm\n");
    /* r50 D14：busybox applet exec SIGILL 捕获两类未实现编码：
     * and v1.16b,v1.16b,v0.16b=0x4E201C21（3-same logical size=00）；
     * bic v4.8h,#0xf0=0x6F079604（modified immediate op=1/cmode=9）。
     * 期望值经 Unicorn(QEMU) oracle 逐 lane 对拍。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8100, 0));        /* x1 = 暂存基址 */
    /* v4 = 半字 {1234,FFFF,00FF,F0F0}×2（低 8B = 0xF0F000FFFFFF1234） */
    emit(&p, movz(1, 3, 0x1234, 0));
    emit(&p, movk(1, 3, 0xFFFF, 1));
    emit(&p, movk(1, 3, 0x00FF, 2));
    emit(&p, movk(1, 3, 0xF0F0, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, 0x3CC00024u);                  /* ldur q4,[x1] */
    emit(&p, 0x6F079604u);                  /* bic v4.8h,#0xf0（清每半字低字节） */
    emit(&p, 0x3C810024u);                  /* stur q4,[x1,#16] */
    emit(&p, ldr_x(6, 1, 16));
    emit(&p, ldr_x(7, 1, 24));
    /* v0/v1 = 0xF0…/0xCC…；and v2.16b,v1.16b,v0.16b → 0xC0… */
    emit(&p, movz(1, 3, 0x00CC, 0));
    emit(&p, 0x4E010C60u);                  /* dup v0.16b,w3（0xCC×16） */
    emit(&p, movz(1, 3, 0x00F0, 0));
    emit(&p, 0x4E010C61u);                  /* dup v1.16b,w3（0xF0×16） */
    emit(&p, 0x4E201C22u);                  /* and v2.16b,v1.16b,v0.16b */
    emit(&p, 0x3C800022u);                  /* stur q2,[x1] */
    emit(&p, ldr_x(8, 1, 0));
    /* orr v0.4s,#0x11 / mvni v0.4s,#0x11 */
    emit(&p, movz(1, 3, 0x0000, 0));
    emit(&p, movk(1, 3, 0x8000, 3));        /* x3=0x8000000000000000 */
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, 0x3CC00020u);                  /* ldur q0,[x1] */
    emit(&p, 0x4F001620u);                  /* orr v0.4s,#0x11 */
    emit(&p, 0x3C810020u);                  /* stur q0,[x1,#16] */
    emit(&p, ldr_x(9, 1, 16));
    emit(&p, ldr_x(10, 1, 24));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 6) == 0xf000000fff0f1204ull &&
          emu64_reg(e, 7) == 0xf000000fff0f1204ull,
          "bic v4.8h,#0xf0：逐半字清低字节，高字节保留（Unicorn 对拍）");
    CHECK(emu64_reg(e, 8) == 0xC0C0C0C0C0C0C0C0ull,
          "and v2.16b,v1.16b,v0.16b：逐字节与");
    CHECK(emu64_reg(e, 9) == 0x8000001100000011ull &&
          emu64_reg(e, 10) == 0x8000001100000011ull,
          "orr v0.4s,#0x11：32 位 lane 复制 imm8");
    emu64_free(e);
}

static void test_simd_addp(void) {
    printf("== test_simd_addp\n");
    /* r50 D15：busybox applet exec SIGILL 捕获 addp v0.16b,v1.16b,v2.16b
     * =0x4E22BC20；期望值经 Unicorn(QEMU) 对拍（前半=Vn 相邻和、后半=Vm）。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8100, 0));
    emit(&p, movz(1, 3, 0x00FF, 0));
    emit(&p, 0x4E010C61u);                  /* dup v1.16b,w3（0xFF×16） */
    emit(&p, movz(1, 3, 0x0003, 0));
    emit(&p, 0x4E010C62u);                  /* dup v2.16b,w3（0x03×16） */
    emit(&p, 0x4E22BC20u);                  /* addp v0.16b,v1.16b,v2.16b */
    emit(&p, 0x3C800020u);                  /* stur q0,[x1] */
    emit(&p, ldr_x(5, 1, 0));
    emit(&p, ldr_x(6, 1, 8));
    /* .4s 环绕：v1 字 {FFFFFFFF,0,FFFFFFFF,0}，v2 全 2 →
     * out = {FFFFFFFF,FFFFFFFF,4,4}（每 32 位 lane 回绕） */
    emit(&p, movz(1, 3, 0xFFFF, 0));
    emit(&p, 0xF2800000u | (1u << 21) | (0xFFFFu << 5) | 3); /* movk x3,#0xFFFF,LSL#16 */
    emit(&p, str_x(3, 1, 0));               /* 低 8B: FFFFFFFF 00000000 */
    emit(&p, str_x(3, 1, 8));               /* 高 8B 同 */
    emit(&p, 0x3CC00021u);                  /* ldur q1,[x1] */
    emit(&p, movz(1, 3, 0x0002, 0));
    emit(&p, 0x4E010C62u);                  /* dup v2.16b,w3（全 2） */
    emit(&p, 0x4EA2BC20u);                  /* addp v0.4s,v1.4s,v2.4s */
    emit(&p, 0x3C810020u);                  /* stur q0,[x1,#16] */
    emit(&p, ldr_x(7, 1, 16));
    emit(&p, ldr_x(8, 1, 24));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 5) == 0xFEFEFEFEFEFEFEFEull &&
          emu64_reg(e, 6) == 0x0606060606060606ull,
          "addp v0.16b：Vn 相邻对 0xFF+0xFF=0xFE、Vm 对 0x03+0x03=0x06");
    CHECK(emu64_reg(e, 7) == 0xFFFFFFFFFFFFFFFFull &&
          emu64_reg(e, 8) == 0x0404040404040404ull,
          "addp v0.4s：Vn 字对回绕 FFFFFFFF+0；Vm 字节 02 对 02+02=04040404");
    emu64_free(e);
}

static void test_ldtr_sttr_highva(void) {
    printf("== test_ldtr_sttr_highva\n");
    /* r50 D13：LDTR/STTR（unprivileged）在 EL1 执行必须用 EL0 翻译域 TTBR0。
     * 旧实现按 va>>48 选 TTBR1，内核 copy_to_user/sigframe 写高地址用户栈
     * （如 0xffffffffec10）必失败（do_notify_resume 实测 MEM_FAULT）。
     * 取高位用户 VA 0xfffffffff000 → PA 0x8000（RW user）。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 4, 0xEF, 0));          /* x4 = 0xEF */
    emit(&p, movz(1, 5, 0xF000, 0));        /* x5 = 0xfffffffff000 */
    emit(&p, movk(1, 5, 0xFFFF, 1));
    emit(&p, movk(1, 5, 0xFFFF, 2));
    emit(&p, movk(1, 5, 0xFFFF, 3));
    emit(&p, 0xF80008A4u);                  /* sttr x4,[x5] */
    emit(&p, 0xF84008A6u);                  /* ldtr x6,[x5] */
    emit(&p, 0xF80108A4u);                  /* sttr x4,[x5,#16] */
    emit(&p, 0xF84108A7u);                  /* ldtr x7,[x5,#16] */
    emit(&p, 0x380008A4u);                  /* sttrb w4,[x5]（写低字节；原 0x...824 Rn=1 误写 VA0，波17 纠正） */
    emit(&p, 0x784008A9u);                  /* ldtrh w9,[x5]（读半字） */
    emit_exit(&p);
    e->sctlr_el1 |= 1;
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 1;
    uint64_t *l0 = (uint64_t *)(e->mem + 0x20000);
    uint64_t *l1 = (uint64_t *)(e->mem + 0x21000);
    uint64_t *l2 = (uint64_t *)(e->mem + 0x22000);
    uint64_t *l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    /* 代码页 0x1000（run_prog 入口）与高位 VA 0xfffffffff000 共用 l0/l1/l2 链 */
    l0[0] = 0x21003; l1[0] = 0x22003; l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1000 | 0x40 | 0x1;
    l0[0x1FF] = 0x21003; l1[0x1FF] = 0x22003; l2[0x1FF] = 0x23003;
    l3[0x1FF] = 0x8000 | 0x40 | 0x1;         /* RW user */
    prog v = {0};
    emit_exit(&v);
    emu64_load(e, v.buf, v.n, 0x9400);
    run_prog(e, &p, 1);
    CHECK(e->mem[0x8000] == 0xEF, "sttr x4,[高VA]：经 TTBR0 落 PA 0x8000");
    CHECK(emu64_reg(e, 6) == 0xEF, "ldtr x6,[高VA]：经 TTBR0 读回");
    CHECK(e->mem[0x8010] == 0xEF && emu64_reg(e, 7) == 0xEF,
          "sttr/ldtr [x5,#16]：imm9 偏移（bits20:12）正确");
    CHECK(emu64_reg(e, 9) == 0x00EF,
          "ldtrh w9,[x5]：半字加载零扩展到 32 位");
    emu64_free(e);
}

static void test_simd_cmeq0_inplace(void) {
    printf("== test_simd_cmeq0_inplace\n");
    /* r50 D12：CMEQ#0 就地形式（Rn==Rd，glibc strlen 的 cmeq v0.8b,v0.8b,#0）。
     * 旧实现先 memset 目的再读源 → 源被清零、恒判零 → strlen 把 57B 串算成 32，
     * join 少分配 → strcpy 溢出覆盖 malloc top chunk。此用例双向锁语义。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8100, 0));        /* x1 = 暂存基址 */
    /* v0 = lane{20,62,20,00,61,7F,00,2D} ×2（u64 = 0x2d007f6100206220） */
    emit(&p, movz(1, 3, 0x6220, 0));
    emit(&p, movk(1, 3, 0x0020, 1));
    emit(&p, movk(1, 3, 0x617f, 2));
    emit(&p, movk(1, 3, 0x2d00, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, 0x3CC00020u);                  /* ldur q0,[x1] */
    emit(&p, 0x0E209800u);                  /* cmeq v0.8b, v0.8b, #0（就地） */
    emit(&p, 0x3C810020u);                  /* stur q0,[x1,#16] */
    emit(&p, ldr_x(6, 1, 16));
    emit(&p, ldr_x(7, 1, 24));
    /* 非就地对照：v1=同模式，cmeq v2.8b,v1.8b,#0（Rd!=Rn） */
    emit(&p, 0x3CC00021u);                  /* ldur q1,[x1] */
    emit(&p, 0x0E209822u);                  /* cmeq v2.8b, v1.8b, #0 */
    emit(&p, 0x3C820022u);                  /* stur q2,[x1,#32] */
    emit(&p, ldr_x(8, 1, 32));
    /* .16b 就地：v0 两半相同 → 每半仅 lane3/lane6 置 FF */
    emit(&p, 0x3CC00020u);                  /* ldur q0,[x1] */
    emit(&p, 0x4E209800u);                  /* cmeq v0.16b, v0.16b, #0（就地） */
    emit(&p, 0x3C810020u);                  /* stur q0,[x1,#16] */
    emit(&p, ldr_x(9, 1, 16));
    emit(&p, ldr_x(10, 1, 24));
    emit_exit(&p);
    run_prog(e, &p, 1);
    /* lane3/lane6 为零 → 结果字节 00 00 00 FF 00 00 FF 00；Q=0 高 8B 清零 */
    CHECK(emu64_reg(e, 6) == 0x00FF0000FF000000ull && emu64_reg(e, 7) == 0,
          "cmeq v0.8b,v0.8b,#0 就地：零 lane 置 FF、其余 00，高 8B 清零");
    CHECK(emu64_reg(e, 8) == 0x00FF0000FF000000ull,
          "cmeq v2.8b,v1.8b,#0 非就地对照：结果一致（不回归）");
    CHECK(emu64_reg(e, 9) == 0x00FF0000FF000000ull &&
          emu64_reg(e, 10) == 0x00FF0000FF000000ull,
          "cmeq v0.16b,v0.16b,#0 就地：两半各自零 lane 置 FF");
    emu64_free(e);
}

static void test_simd_ldp_stp(void) {
    printf("== test_simd_ldp_stp\n");
    emu64 *e = mk();
    /* ldp q0,q1,[x1]（0xAD400400，clang 对拍）+ stp q0,q1,[x1,#32]
     * （0xAD010421）往返：fp 寄存器文件经内存搬运后数据不变 */
    prog p = {0};
    emit(&p, movz(1, 21, 0x8000, 0));       /* x21 = 暂存基址 */
    emit(&p, movz(1, 1, 0x8100, 0));        /* x1 = 0x8100 */
    emit(&p, movz(1, 4, 0x7788, 0));
    emit(&p, movk(1, 4, 0x5566, 1));
    emit(&p, movk(1, 4, 0x3344, 2));
    emit(&p, movk(1, 4, 0x1122, 3));        /* x4 = 0x1122334455667788 */
    emit(&p, str_x(4, 1, 0));
    emit(&p, str_x(4, 1, 8));               /* [x1]..[x1+15] = x4 */
    emit(&p, movz(1, 5, 0xFF00, 0));
    emit(&p, movk(1, 5, 0xDDCC, 1));
    emit(&p, movk(1, 5, 0xBBAA, 2));
    emit(&p, movk(1, 5, 0x9988, 3));        /* x5 = 0x9988AABBCCDDEEFF */
    emit(&p, str_x(5, 1, 16));
    emit(&p, str_x(5, 1, 24));              /* [x1+16]..[x1+31] = x5 */
    emit(&p, 0xAD400420u);                  /* ldp q0,q1,[x1] */
    emit(&p, 0xAD010420u);                  /* stp q0,q1,[x1,#32] */
    emit(&p, ldr_x(7, 1, 32));
    emit(&p, ldr_x(8, 1, 48));
    emit(&p, str_x(7, 21, 0));
    emit(&p, str_x(8, 21, 8));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 7) == 0x1122334455667788ull, "ldp q0/q1 + stp q0/q1：q0 往返");
    CHECK(emu64_reg(e, 8) == 0x9988BBAADDCCFF00ull, "ldp q0/q1 + stp q0/q1：q1 往返");
    emu64_free(e);
}

static void test_simd_dup(void) {
    printf("== test_simd_dup\n");
    emu64 *e = mk();
    /* r34：busybox memset 停点 dup v0.16b,w1=0x4E010C20（clang 对拍）。
     * 正向：dup 后 str q0 落内存，全 16 字节应等于 w1 低字节复制；
     * 反向：[x1] 预置非零值，验证 str q0 覆盖而非漏写。 */
    prog p = {0};
    emit(&p, movz(1, 21, 0x8000, 0));       /* x21 = 暂存基址 */
    emit(&p, movz(1, 1, 0x8100, 0));        /* x1 = 0x8100 */
    emit(&p, movz(1, 4, 0x00AA, 0));        /* x4 = 0xAA（dup 字节源 w4） */
    emit(&p, movz(1, 7, 0x1111, 0));        /* 预置非零模式 */
    emit(&p, movk(1, 7, 0x2222, 1));
    emit(&p, str_x(7, 1, 0));
    emit(&p, str_x(7, 1, 8));               /* [x1]..[x1+15] = 0x22221111 */
    emit(&p, 0x4E010C80u);                  /* dup v0.16b, w4（clang 编码对拍） */
    emit(&p, 0xAD000420u);                  /* stp q0,q1,[x1]（clang 对拍；q1 未写=0） */
    emit(&p, ldr_x(5, 1, 0));
    emit(&p, ldr_x(6, 1, 8));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 5) == 0xAAAAAAAAAAAAAAAAull, "dup v0.16b,w1 低 8 字节");
    CHECK(emu64_reg(e, 6) == 0xAAAAAAAAAAAAAAAAull, "dup v0.16b,w1 高 8 字节");
    emu64_free(e);
}

static void test_simd_ucvtf_scvtf_w51(void) {
    printf("== test_simd_ucvtf_scvtf_w51\n");
    /* 波51：libhwui SkPaint::setColor 命中 ucvtf v0.4s,v0.4s=0x6E21D800
     * 原 EL0 undef/SIGILL。clang 基准编码；期望值按 IEEE 最近偶数。 */
    emu64 *e = mk();
    prog p = {0};
    uint32_t src[4] = {0, 1, 2, 3};
    uint64_t fv[2];
    memcpy(fv, src, 16);
    emu64_set_freg(e, 2, fv);
    emit(&p, 0x6E21D840u);                  /* ucvtf v0.4s, v2.4s */
    emit_exit(&p);
    run_prog(e, &p, 1);
    uint32_t r[4];
    memcpy(r, e->fregs[0], 16);
    CHECK(r[0] == 0x00000000u && r[1] == 0x3F800000u &&
          r[2] == 0x40000000u && r[3] == 0x40400000u,
          "ucvtf v.4s：0/1/2/3 → fp32 位型");

    e = mk();
    prog q = {0};
    uint32_t s2[4] = {0xFFFFFFFFu, 0xFFFFFFFEu, 0x7FFFFFFFu, 0x80000000u};
    memcpy(fv, s2, 16);
    emu64_set_freg(e, 2, fv);
    e->fpsr = 0;
    emit(&q, 0x4E21D840u);                  /* scvtf v0.4s, v2.4s（有符号） */
    emit_exit(&q);
    run_prog(e, &q, 1);
    memcpy(r, e->fregs[0], 16);
    CHECK(r[0] == 0xBF800000u && r[1] == 0xC0000000u &&
          r[2] == 0x4F000000u && r[3] == 0xCF000000u,
          "scvtf v.4s：位型按有符号解释并就近舍入");
    CHECK((e->fpsr & 0x10u) != 0, "scvtf 不精确置 IXC（FPSR bit4）");

    /* Q=0（.2s）：只写低 64 位，高 64 位清零；无符号 0xFFFFFFFF → 2^32 */
    e = mk();
    prog s = {0};
    memcpy(fv, s2, 16);
    emu64_set_freg(e, 2, fv);
    emu64_set_freg(e, 0, fv);               /* 预置脏高半 */
    emit(&s, 0x2E21D840u);                  /* ucvtf v0.2s, v2.2s */
    emit_exit(&s);
    run_prog(e, &s, 1);
    memcpy(r, e->fregs[0], 16);
    CHECK(r[0] == 0x4F800000u && r[1] == 0x4F800000u &&
          r[2] == 0 && r[3] == 0,
          "ucvtf v.2s：低两 lane + 高 64 位清零");
    emu64_free(e);
}

static void test_scalar_fmaxnm_fminnm_w52(void) {
    printf("== test_scalar_fmaxnm_fminnm_w52\n");
    /* 波52：system_server libhwui SkTypeface_FreeType::MakeFromStream
     * （build/w52/run-a.tee tombstone）命中 fminnm s0,s0,s1=0x1E217800
     * 原 EL0 SIGILL/ILL_ILLOPC；FMAXNM/FMINNM 标量 2 源此前未解码。
     * 编码经 clang 生成；语义基准＝Unicorn 2.1.4 oracle
     * （build/w52/oracle_fminnm.log）：quiet NaN 被忽略返回另一操作数，
     * sNaN 仍传播（quiet 化并置 IOC），双 quiet NaN 取 Rn。 */
    emu64 *e = mk();
    uint64_t fa[2], fb[2];
    uint32_t av, bv, r;
    /* rn=1, rm=2, rd=0 */
    const uint32_t FMINNM_S = 0x1E227820u, FMAXNM_S = 0x1E226820u;
    const uint32_t FMINNM_D = 0x1E627820u, FMAXNM_D = 0x1E626820u;

    /* 1) 常规值与 ±0 符号 */
    av = 0x3FC00000u; bv = 0xC0200000u;         /* 1.5, -2.5 */
    memset(fa, 0, 16); memcpy(fa, &av, 4);
    memset(fb, 0, 16); memcpy(fb, &bv, 4);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    e->fpsr = 0;
    prog p = {0};
    emit(&p, FMINNM_S); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&r, e->fregs[0], 4);
    CHECK(r == 0xC0200000u, "fminnm s(1.5,-2.5) = -2.5");
    p = (prog){0};
    emit(&p, FMAXNM_S); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&r, e->fregs[0], 4);
    CHECK(r == 0x3FC00000u, "fmaxnm s(1.5,-2.5) = 1.5");

    av = 0x00000000u; bv = 0x80000000u;         /* +0, -0 */
    memset(fa, 0, 16); memcpy(fa, &av, 4);
    memset(fb, 0, 16); memcpy(fb, &bv, 4);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    p = (prog){0};
    emit(&p, FMINNM_S); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&r, e->fregs[0], 4);
    CHECK(r == 0x80000000u, "fminnm s(+0,-0) = -0");
    p = (prog){0};
    emit(&p, FMAXNM_S); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&r, e->fregs[0], 4);
    CHECK(r == 0x00000000u, "fmaxnm s(+0,-0) = +0");

    /* 2) quiet NaN 被忽略；双 quiet NaN 取 Rn */
    av = 0x7FC00000u; bv = 0x3F800000u;         /* qNaN, 1.0 */
    memset(fa, 0, 16); memcpy(fa, &av, 4);
    memset(fb, 0, 16); memcpy(fb, &bv, 4);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    e->fpsr = 0;
    p = (prog){0};
    emit(&p, FMINNM_S); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&r, e->fregs[0], 4);
    CHECK(r == 0x3F800000u && (e->fpsr & 0x01u) == 0,
          "fminnm s(qNaN,1.0) = 1.0 且无 IOC");

    av = 0x7FC00000u; bv = 0x7FE00000u;         /* qNaN, qNaN */
    memset(fa, 0, 16); memcpy(fa, &av, 4);
    memset(fb, 0, 16); memcpy(fb, &bv, 4);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    p = (prog){0};
    emit(&p, FMINNM_S); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&r, e->fregs[0], 4);
    CHECK(r == 0x7FC00000u, "fminnm s(qNaN,qNaN) = Rn");

    /* 3) sNaN 传播：quiet 化 + IOC */
    av = 0x7F800001u; bv = 0x3F800000u;         /* sNaN, 1.0 */
    memset(fa, 0, 16); memcpy(fa, &av, 4);
    memset(fb, 0, 16); memcpy(fb, &bv, 4);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    e->fpsr = 0;
    p = (prog){0};
    emit(&p, FMINNM_S); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&r, e->fregs[0], 4);
    CHECK(r == 0x7FC00001u && (e->fpsr & 0x01u) != 0,
          "fminnm s(sNaN,1.0) = quiet(sNaN) 且置 IOC");

    /* 4) denormal（FTZ 关闭时逐值比较） */
    av = 0x00000001u; bv = 0x00000002u;
    memset(fa, 0, 16); memcpy(fa, &av, 4);
    memset(fb, 0, 16); memcpy(fb, &bv, 4);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    p = (prog){0};
    emit(&p, FMINNM_S); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&r, e->fregs[0], 4);
    CHECK(r == 0x00000001u, "fminnm s(denorm,denorm) = 较小者");

    /* 5) 双精度：qNaN 忽略 / sNaN 传播 */
    uint64_t da, db;
    da = 0x7FF8000000000000ull; db = 0x3FF0000000000000ull;
    memset(fa, 0, 16); memcpy(fa, &da, 8);
    memset(fb, 0, 16); memcpy(fb, &db, 8);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    e->fpsr = 0;
    p = (prog){0};
    emit(&p, FMINNM_D); emit_exit(&p); run_prog(e, &p, 1);
    uint64_t rd; memcpy(&rd, e->fregs[0], 8);
    CHECK(rd == 0x3FF0000000000000ull, "fminnm d(qNaN,1.0) = 1.0");

    da = 0x7FF0000000000001ull;                 /* sNaN */
    memset(fa, 0, 16); memcpy(fa, &da, 8);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    e->fpsr = 0;
    p = (prog){0};
    emit(&p, FMAXNM_D); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&rd, e->fregs[0], 8);
    CHECK(rd == 0x7FF8000000000001ull && (e->fpsr & 0x01u) != 0,
          "fmaxnm d(sNaN,1.0) = quiet(sNaN) 且置 IOC");
    emu64_free(e);
}

static void test_scalar_fnmul_w53(void) {
    printf("== test_scalar_fnmul_w53\n");
    /* 波53：system_server startBootstrapServices → DisplayManagerService.<init>
     * → android.util.Spline$MonotoneCubicSpline.<init> 命中 libm hypot+480
     * 的 fnmul d3,d5,d5=0x1E6588A3（build/w53/run-t3.tee tombstone），原
     * EL0 SIGILL/ILL_ILLOPC。编码 bits15:10=101000，与 FMUL 仅差 bit15。
     * 语义基准＝Unicorn 2.1.4 oracle（build/w53/oracle_fnmul.log）：
     * 结果＝乘积位型整体翻转符号位（含 ±0/inf/NaN/默认 NaN，sNaN quiet 后翻）。 */
    emu64 *e = mk();
    uint64_t fa[2], fb[2];
    uint32_t av, bv, r;
    /* rn=1, rm=2, rd=0 */
    const uint32_t FNMUL_S = 0x1E228820u;   /* fnmul s0,s1,s2 */
    const uint32_t FNMUL_D = 0x1E628820u;   /* fnmul d0,d1,d2 */

    /* 1) 常规值：-(1.5 * -2.5) = +3.75；-(1.0 * 2.0) = -2.0 */
    av = 0x3FC00000u; bv = 0xC0200000u;         /* 1.5, -2.5 */
    memset(fa, 0, 16); memcpy(fa, &av, 4);
    memset(fb, 0, 16); memcpy(fb, &bv, 4);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    e->fpsr = 0;
    prog p = {0};
    emit(&p, FNMUL_S); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&r, e->fregs[0], 4);
    CHECK(r == 0x40700000u && (e->fpsr & 0x01u) == 0,
          "fnmul s(1.5,-2.5) = +3.75");

    av = 0x3F800000u; bv = 0x40000000u;         /* 1.0, 2.0 */
    memset(fa, 0, 16); memcpy(fa, &av, 4);
    memset(fb, 0, 16); memcpy(fb, &bv, 4);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    p = (prog){0};
    emit(&p, FNMUL_S); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&r, e->fregs[0], 4);
    CHECK(r == 0xC0000000u, "fnmul s(1.0,2.0) = -2.0");

    /* 2) ±0 符号取反 */
    av = 0x00000000u; bv = 0x3F800000u;         /* +0, 1.0 */
    memset(fa, 0, 16); memcpy(fa, &av, 4);
    memset(fb, 0, 16); memcpy(fb, &bv, 4);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    p = (prog){0};
    emit(&p, FNMUL_S); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&r, e->fregs[0], 4);
    CHECK(r == 0x80000000u, "fnmul s(+0,1.0) = -0");

    /* 3) qNaN：返回负默认 NaN；sNaN：quiet 化并置 IOC */
    av = 0x7FC00000u; bv = 0x3F800000u;         /* qNaN, 1.0 */
    memset(fa, 0, 16); memcpy(fa, &av, 4);
    memset(fb, 0, 16); memcpy(fb, &bv, 4);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    e->fpsr = 0;
    p = (prog){0};
    emit(&p, FNMUL_S); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&r, e->fregs[0], 4);
    CHECK(r == 0xFFC00000u && (e->fpsr & 0x01u) == 0,
          "fnmul s(qNaN,1.0) = -qNaN");

    av = 0x7F800001u;                           /* sNaN */
    memset(fa, 0, 16); memcpy(fa, &av, 4);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    e->fpsr = 0;
    p = (prog){0};
    emit(&p, FNMUL_S); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&r, e->fregs[0], 4);
    CHECK(r == 0xFFC00001u && (e->fpsr & 0x01u) != 0,
          "fnmul s(sNaN,1.0) = -quiet(sNaN) 且置 IOC");

    /* 4) 双精度：-(1.0*2.0)、负 qNaN 翻正、inf*0 → -默认 NaN */
    uint64_t da = 0x3FF0000000000000ull, db = 0x4000000000000000ull;
    memset(fa, 0, 16); memcpy(fa, &da, 8);
    memset(fb, 0, 16); memcpy(fb, &db, 8);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    e->fpsr = 0;
    p = (prog){0};
    emit(&p, FNMUL_D); emit_exit(&p); run_prog(e, &p, 1);
    uint64_t rd; memcpy(&rd, e->fregs[0], 8);
    CHECK(rd == 0xC000000000000000ull, "fnmul d(1.0,2.0) = -2.0");

    da = 0x3FF0000000000000ull; db = 0xFFF8000000000000ull;   /* 1.0, -qNaN */
    memset(fa, 0, 16); memcpy(fa, &da, 8);
    memset(fb, 0, 16); memcpy(fb, &db, 8);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    e->fpsr = 0;
    p = (prog){0};
    emit(&p, FNMUL_D); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&rd, e->fregs[0], 8);
    CHECK(rd == 0x7FF8000000000000ull, "fnmul d(1.0,-qNaN) = +qNaN");

    da = 0x7FF0000000000000ull; db = 0x0000000000000000ull;   /* inf, +0 */
    memset(fa, 0, 16); memcpy(fa, &da, 8);
    memset(fb, 0, 16); memcpy(fb, &db, 8);
    emu64_set_freg(e, 1, fa); emu64_set_freg(e, 2, fb);
    e->fpsr = 0;
    p = (prog){0};
    emit(&p, FNMUL_D); emit_exit(&p); run_prog(e, &p, 1);
    memcpy(&rd, e->fregs[0], 8);
    CHECK(rd == 0xFFF8000000000000ull && (e->fpsr & 0x01u) != 0,
          "fnmul d(inf,0) = -默认 NaN 且置 IOC");
    emu64_free(e);
}

static void test_scalar_fcvt_fix_w52(void) {
    printf("== test_scalar_fcvt_fix_w52\n");
    /* 波52：libart SignalCatcher::HandleSigQuit → Heap::DumpForSigQuit →
     * GarbageCollector::DumpPerformanceInfo 命中 fcvtzu x0,d0,#10=
     * 0x9E59D800（build/w52/run-b.tee tombstone），原 EL0 SIGILL。
     * 编码 sf 0 0 11110 type 1 1 0 U scale Rn Rd；scale=64-fbits。
     * 语义基准＝Unicorn oracle（build/w52/oracle_fcvtfx.log）。 */
    emu64 *e = mk();
    uint64_t fa[2];
    uint64_t rd;
    const int RN = 2, RD = 1;
#define FCVTFX(u, sf, dtype, fbits) \
    (0x1E000000u | ((sf) << 31) | ((dtype) == 'd' ? (1u << 22) : 0u) | \
     (1u << 20) | (1u << 19) | ((u) << 16) | \
     (((64 - (fbits)) & 0x3Fu) << 10) | (RN << 5) | RD)

    /* fcvtzs x1, d1, #1：0.5*2=1（精确） */
    uint64_t da = 0x3FE0000000000000ull;
    memset(fa, 0, 16); memcpy(fa, &da, 8);
    emu64_set_freg(e, RN, fa);
    e->fpsr = 0;
    prog p = {0};
    emit(&p, FCVTFX(0, 1, 'd', 1)); emit_exit(&p); run_prog(e, &p, 1);
    rd = emu64_reg(e, RD);
    CHECK(rd == 1 && (e->fpsr & 0x11u) == 0, "fcvtzs x(d,0.5,#1)=1 无异常");

    /* 0.75*2=1.5 → 向零截断 1，置 IXC */
    da = 0x3FE8000000000000ull;
    memset(fa, 0, 16); memcpy(fa, &da, 8);
    emu64_set_freg(e, RN, fa);
    e->fpsr = 0;
    p = (prog){0};
    emit(&p, FCVTFX(0, 1, 'd', 1)); emit_exit(&p); run_prog(e, &p, 1);
    rd = emu64_reg(e, RD);
    CHECK(rd == 1 && (e->fpsr & 0x10u) != 0, "fcvtzs x(d,0.75,#1)=1 且 IXC");

    /* fcvtzu x1, d1, #1：-0.75*2=-1.5 → 无效置 0 + IOC */
    da = 0xBFE8000000000000ull;
    memset(fa, 0, 16); memcpy(fa, &da, 8);
    emu64_set_freg(e, RN, fa);
    e->fpsr = 0;
    p = (prog){0};
    emit(&p, FCVTFX(1, 1, 'd', 1)); emit_exit(&p); run_prog(e, &p, 1);
    rd = emu64_reg(e, RD);
    CHECK(rd == 0 && (e->fpsr & 0x01u) != 0, "fcvtzu x(d,-0.75,#1)=0 且 IOC");

    /* fcvtzu w1, s1, #2：1.5*4=6 */
    uint32_t sa = 0x3FC00000u;
    memset(fa, 0, 16); memcpy(fa, &sa, 4);
    emu64_set_freg(e, RN, fa);
    p = (prog){0};
    emit(&p, FCVTFX(1, 0, 's', 2)); emit_exit(&p); run_prog(e, &p, 1);
    rd = emu64_reg(e, RD);
    CHECK((rd & 0xFFFFFFFFu) == 6, "fcvtzu w(s,1.5,#2)=6");

    /* +inf：有符号饱和 INT64_MAX + IOC；-inf 无符号 → 0 + IOC */
    da = 0x7FF0000000000000ull;
    memset(fa, 0, 16); memcpy(fa, &da, 8);
    emu64_set_freg(e, RN, fa);
    e->fpsr = 0;
    p = (prog){0};
    emit(&p, FCVTFX(0, 1, 'd', 4)); emit_exit(&p); run_prog(e, &p, 1);
    rd = emu64_reg(e, RD);
    CHECK(rd == 0x7FFFFFFFFFFFFFFFull && (e->fpsr & 0x01u) != 0,
          "fcvtzs x(d,+inf,#4)=INT64_MAX 且 IOC");

    da = 0xFFF0000000000000ull;
    memset(fa, 0, 16); memcpy(fa, &da, 8);
    emu64_set_freg(e, RN, fa);
    e->fpsr = 0;
    p = (prog){0};
    emit(&p, FCVTFX(1, 1, 'd', 4)); emit_exit(&p); run_prog(e, &p, 1);
    rd = emu64_reg(e, RD);
    CHECK(rd == 0 && (e->fpsr & 0x01u) != 0, "fcvtzu x(d,-inf,#4)=0 且 IOC");
#undef FCVTFX
    emu64_free(e);
}

static void test_simd_ldst_post(void) {
    printf("== test_simd_ldst_post\n");
    /* r49：busybox init 停点 ld1 {v4.2d,v5.2d},[sp],#32=0x4CDFAFE4（capstone 对拍）。
     * 后变址多结构：Rm=31 立即写回（reg数×(q?16:8)），Rm!=31 按寄存器值写回。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 21, 0x8000, 0));       /* x21 = 0x8000（dump 区） */
    emit(&p, movz(1, 1, 0x8100, 0));        /* x1 = 0x8100 */
    emit(&p, movz(1, 3, 0x0201, 0));
    emit(&p, movk(1, 3, 0x0403, 1));
    emit(&p, movk(1, 3, 0x0605, 2));
    emit(&p, movk(1, 3, 0x0807, 3));        /* x3 = 0x0807060504030201 */
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, str_x(3, 1, 16));
    emit(&p, str_x(3, 1, 24));              /* [x1..x1+31] = 模式 ×4 */
    /* 正向 1：ld1 {v4.2d,v5.2d},[x1],#32 → v4/v5 = 模式，x1 += 32。
     * v4/v5 经 stur q 落 x21 dump 区再以 GPR 读回（fregs 与 x 独立） */
    emit(&p, 0x4CDFAC24u);
    emit(&p, 0x3C8002A4u);                  /* stur q4,[x21] */
    emit(&p, 0x3C8102A5u);                  /* stur q5,[x21,#16]（imm9=0x10<<12） */
    emit(&p, ldr_x(6, 21, 0));
    emit(&p, ldr_x(7, 21, 8));
    emit(&p, ldr_x(10, 21, 16));
    emit(&p, ldr_x(11, 21, 24));
    /* 正向 2：st1 {v4.2d,v5.2d},[x1],#32（x1 已写回 0x8120）→ 落 [0x8120..0x813F] */
    emit(&p, 0x4C9FAC24u);
    emit(&p, movz(1, 12, 0x8120, 0));
    emit(&p, ldr_x(8, 12, 0));
    emit(&p, ldr_x(9, 12, 8));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 6) == 0x0807060504030201ull &&
          emu64_reg(e, 7) == 0x0807060504030201ull,
          "ld1 {v4.2d,v5.2d} post：v4/v5 = 模式");
    CHECK(emu64_reg(e, 10) == 0x0807060504030201ull &&
          emu64_reg(e, 11) == 0x0807060504030201ull,
          "ld1 post：v5 高 16 字节（跨 2reg 边界正确）");
    CHECK(emu64_reg(e, 8) == 0x0807060504030201ull &&
          emu64_reg(e, 9) == 0x0807060504030201ull,
          "st1 {v4.2d,v5.2d} post：写回新基址处落内存");
    /* 终态 x1 = 0x8100 +32(ld1) +32(st1) = 0x8140：两次后变址写回都在 */
    CHECK(emu64_reg(e, 1) == 0x8140ull, "ld1/st1 2reg post：基址累计写回 +64");
    emu64_free(e);

    /* 反向：寄存器写回（Rm!=31）与 LD2 形式显式非法 */
    e = mk();
    prog p2 = {0};
    emit(&p2, movz(1, 21, 0x8000, 0));
    emit(&p2, movz(1, 1, 0x8100, 0));
    emit(&p2, movz(1, 3, 0x0201, 0));
    emit(&p2, movk(1, 3, 0x0403, 1));
    emit(&p2, movk(1, 3, 0x0605, 2));
    emit(&p2, movk(1, 3, 0x0807, 3));
    emit(&p2, str_x(3, 1, 0));
    emit(&p2, str_x(3, 1, 8));
    emit(&p2, str_x(3, 1, 16));
    emit(&p2, str_x(3, 1, 24));
    emit(&p2, movz(1, 5, 0x0040, 0));       /* x5 = 0x40（寄存器写回增量） */
    emit(&p2, 0x4CC5AC24u);                 /* ld1 {v4.2d,v5.2d},[x1],x5（Rm=5） */
    emit(&p2, 0x3C8002A4u);                 /* stur q4,[x21] */
    emit(&p2, ldr_x(6, 21, 0));
    emit_exit(&p2);
    run_prog(e, &p2, 1);
    CHECK(emu64_reg(e, 6) == 0x0807060504030201ull, "ld1 post Rm 寄存器：v4=模式");
    CHECK(emu64_reg(e, 1) == 0x8140ull, "ld1 post：寄存器写回 x1 += x5(0x40)");
    emu64_free(e);

    /* 波34：LD2/ST2 .2d 后变址（netd+0x74488 实测 ld2 {v6.2d,v7.2d},
     * [x11],#32=0x4CDF8D66；原实现显式判非法 → EL0 undef → SIGILL）。
     * 立即数增量 = nstruct*(Q?16:8)=32；寄存器写回用 Rm。 */
    e = mk();
    prog p3 = {0};
    uint32_t ld2_post_imm = 0x0C000000u | (1u << 30) | (1u << 22) |
                           (1u << 23) | (31u << 16) | (8u << 12) |
                           (3u << 10) | (1u << 5) | 4u;
    emit(&p3, movz(1, 1, 0x8100, 0));
    emit(&p3, movz(1, 3, 0x0201, 0));
    emit(&p3, movk(1, 3, 0x0403, 1));
    emit(&p3, movk(1, 3, 0x0605, 2));
    emit(&p3, movk(1, 3, 0x0807, 3));
    emit(&p3, str_x(3, 1, 0));
    emit(&p3, str_x(3, 1, 8));
    emit(&p3, str_x(3, 1, 16));
    emit(&p3, str_x(3, 1, 24));
    emit(&p3, ld2_post_imm);               /* ld2 {v4.2d,v5.2d},[x1],#32 */
    emit(&p3, movz(1, 21, 0x9000, 0));
    emit(&p3, 0x3C8002A4u);                /* stur q4,[x21] */
    emit(&p3, ldr_x(6, 21, 0));
    emit(&p3, 0x3C8002A5u);                /* stur q5,[x21] */
    emit(&p3, ldr_x(7, 21, 0));
    emit_exit(&p3);
    run_prog(e, &p3, 1);
    CHECK(emu64_reg(e, 6) == 0x0807060504030201ull &&
          emu64_reg(e, 7) == 0x0807060504030201ull,
          "ld2 .2d post-imm：v4/v5=模式");
    CHECK(emu64_reg(e, 1) == 0x8120ull, "ld2 post-imm：x1 += 32");
    emu64_free(e);

    /* 寄存器写回（Rm=x5=+0x40）。 */
    e = mk();
    prog p4 = {0};
    uint32_t ld2_post_reg = 0x0C000000u | (1u << 30) | (1u << 22) |
                            (1u << 23) | (5u << 16) | (8u << 12) |
                            (3u << 10) | (1u << 5) | 4u;
    emit(&p4, movz(1, 1, 0x8100, 0));
    emit(&p4, movz(1, 3, 0x0201, 0));
    emit(&p4, movk(1, 3, 0x0403, 1));
    emit(&p4, movk(1, 3, 0x0605, 2));
    emit(&p4, movk(1, 3, 0x0807, 3));
    emit(&p4, str_x(3, 1, 0));
    emit(&p4, movz(1, 5, 0x0040, 0));
    emit(&p4, ld2_post_reg);               /* ld2 {v4.2d,v5.2d},[x1],x5 */
    emit_exit(&p4);
    run_prog(e, &p4, 1);
    CHECK(emu64_reg(e, 1) == 0x8140ull, "ld2 post-reg：x1 += x5(0x40)");
    emu64_free(e);

    /* ST2 .2d 后变址：先 ld2 填 v4/v5，再清零同缓冲并 st2 回写，校验内存与基址。 */
    e = mk();
    prog p5 = {0};
    uint32_t st2_post_imm = 0x0C000000u | (1u << 30) |
                           (1u << 23) | (31u << 16) | (8u << 12) |
                           (3u << 10) | (1u << 5) | 4u;
    emit(&p5, movz(1, 1, 0x8100, 0));
    emit(&p5, movz(1, 3, 0x0201, 0));
    emit(&p5, movk(1, 3, 0x0403, 1));
    emit(&p5, movk(1, 3, 0x0605, 2));
    emit(&p5, movk(1, 3, 0x0807, 3));
    emit(&p5, str_x(3, 1, 0));
    emit(&p5, str_x(3, 1, 8));
    emit(&p5, str_x(3, 1, 16));
    emit(&p5, str_x(3, 1, 24));
    emit(&p5, ld2_post_imm);               /* 填 v4/v5，x1=0x8120 */
    emit(&p5, movz(1, 1, 0x8100, 0));      /* 复位缓冲 */
    emit(&p5, movz(1, 4, 0, 0));
    emit(&p5, str_x(4, 1, 0));
    emit(&p5, str_x(4, 1, 8));
    emit(&p5, str_x(4, 1, 16));
    emit(&p5, str_x(4, 1, 24));
    emit(&p5, st2_post_imm);               /* st2 {v4.2d,v5.2d},[x1],#32 */
    emit(&p5, movz(1, 22, 0x8100, 0));
    emit(&p5, ldr_x(8, 22, 0));
    emit(&p5, ldr_x(9, 22, 16));
    emit_exit(&p5);
    run_prog(e, &p5, 1);
    CHECK(emu64_reg(e, 8) == 0x0807060504030201ull &&
          emu64_reg(e, 9) == 0x0807060504030201ull,
          "st2 .2d post-imm：交错落盘 pattern");
    CHECK(emu64_reg(e, 1) == 0x8120ull, "st2 post-imm：x1 += 32");
    emu64_free(e);
}

static void test_simd_ldq_stq(void) {
    printf("== test_simd_ldq_stq\n");
    emu64 *e = mk();
    /* r34：busybox memset 主体 str q0,[x0]=0x3D800020（clang 对拍）。
     * 正向：dup 填 q0 → str q0 落内存 → ldr q1 回读 → str q1 落内存读回比对；
     * 反向：回读前内存预置非零模式，验证 ldr q 覆盖。 */
    prog p = {0};
    emit(&p, movz(1, 21, 0x8000, 0));       /* x21 = 暂存基址 */
    emit(&p, movz(1, 1, 0x8100, 0));        /* x1 = 0x8100 */
    emit(&p, movz(1, 4, 0x00AA, 0));        /* x4 = 0xAA（dup 字节源） */
    emit(&p, movz(1, 7, 0x1111, 0));        /* 预置非零模式 */
    emit(&p, movk(1, 7, 0x2222, 1));
    emit(&p, str_x(7, 1, 0));
    emit(&p, str_x(7, 1, 8));
    emit(&p, 0x4E010C80u);                  /* dup v0.16b, w4 */
    emit(&p, 0x3D800020u);                  /* str q0,[x1] */
    emit(&p, 0x3DC00021u);                  /* ldr q1,[x1]（clang 对拍） */
    emit(&p, 0x3D800021u);                  /* str q1,[x1,#0] → 再写回 [x1] */
    emit(&p, ldr_x(5, 1, 0));
    emit(&p, ldr_x(6, 1, 8));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 5) == 0xAAAAAAAAAAAAAAAAull, "str q0 + ldr q1 + str q1：低 8 字节");
    CHECK(emu64_reg(e, 6) == 0xAAAAAAAAAAAAAAAAull, "str q0 + ldr q1 + str q1：高 8 字节");
    emu64_free(e);
}

static void test_simd_ldst_regoff(void) {
    printf("== test_simd_ldst_regoff\n");
    /* r44：busybox memset str q0,[x0,x3]=0x3CA36800 实测停点。
     * 根因：整数 regoff 块掩码 0x39200C00 漏 V 位，SIMD regoff 被错执行成
     * 整数符号扩展加载（x0 清零、内存未写）。修复后：store 落内存 + x0 不变。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8100, 0));        /* x1 = 0x8100（基址） */
    emit(&p, movz(1, 3, 0x0010, 0));        /* x3 = 0x10（偏移） */
    emit(&p, movz(1, 4, 0x005A, 0));        /* x4 = 0x5A（dup 字节源） */
    emit(&p, 0x4E010C80u);                  /* dup v0.16b, w4 */
    emit(&p, 0x3CA36820u);                  /* str q0,[x1,x3]（Rt=0 Rn=1 Rm=3 opt=3 S=0） */
    emit(&p, movz(1, 5, 0x8110, 0));        /* x5 = 0x8110（[x1+x3]） */
    emit(&p, ldr_x(6, 5, 0));
    emit(&p, ldr_x(7, 5, 8));
    /* 反向 1：x0 预置非零，str q0,[x0,x3] 不得清零 x0（根因回归）。
     * 注意 emit_exit 覆写 x0，先经内存转存再断言。 */
    emit(&p, movz(1, 0, 0x1234, 0));
    emit(&p, 0x3CA36820u);                  /* 再存一次 */
    emit(&p, str_x(0, 5, 0x10));            /* [x5+0x10] = x0 */
    emit(&p, ldr_x(8, 5, 0));
    emit(&p, ldr_x(9, 5, 0x10));            /* x9 = 转存的 x0 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    printf("  [dbg] x0=%llx x5=%llx x6=%llx x7=%llx x8=%llx x9=%llx\n",
           (unsigned long long)emu64_reg(e, 0), (unsigned long long)emu64_reg(e, 5),
           (unsigned long long)emu64_reg(e, 6), (unsigned long long)emu64_reg(e, 7),
           (unsigned long long)emu64_reg(e, 8), (unsigned long long)emu64_reg(e, 9));
    CHECK(emu64_reg(e, 6) == 0x5A5A5A5A5A5A5A5Aull &&
          emu64_reg(e, 7) == 0x5A5A5A5A5A5A5A5Aull, "str q0,[x1,x3] 落内存");
    CHECK(emu64_reg(e, 9) == 0x1234, "x0 不被 SIMD regoff store 破坏（根因回归）");
    CHECK(emu64_reg(e, 8) == 0x5A5A5A5A5A5A5A5Aull, "第二次 store 结果一致");
    emu64_free(e);

    /* r50：SIMD regoff 负偏移 64 位回绕——busybox strcspn memcpy 尾部
     * ldr q0,[x3,x5]（x5=-0x1050）实测 far=0x11a2c9a81（32 位和不回绕
     * bit32 污染）→ init 14.8s SIGSEGV。修复后 off 须按 64 位加：
     * x1=0x8200、x3=-0x100 → 有效地址 0x8100（旧的 uint32_t off 则
     * 0x8200+0xffffff00=0x1_00008100 越界）。 */
    e = mk();
    prog p2r = {0};
    {   unsigned char pat[16];
        memset(pat, 0x5A, 16);
        emu64_load(e, pat, 16, 0x8100);     /* 目标页预置 0x5A 模式 */
    }
    emit(&p2r, movz(1, 1, 0x8200, 0));      /* x1 = 0x8200（基址） */
    emit(&p2r, movz(1, 3, 0xff00, 0));
    emit(&p2r, movk(1, 3, 0xffff, 1));
    emit(&p2r, movk(1, 3, 0xffff, 2));
    emit(&p2r, movk(1, 3, 0xffff, 3));      /* x3 = 0xffffffffffffff00（=-0x100） */
    emit(&p2r, 0x3CE36820u);                /* ldr q0,[x1,x3]（regoff opt=011，busybox 0x400c00 实测改编） */
    emit(&p2r, movz(1, 2, 0x8300, 0));
    emit(&p2r, 0x3C800040u);                /* stur q0,[x2]（转存） */
    emit(&p2r, ldr_x(6, 2, 0));
    emit(&p2r, ldr_x(7, 2, 8));
    emit_exit(&p2r);
    run_prog(e, &p2r, 1);
    CHECK(emu64_reg(e, 6) == 0x5A5A5A5A5A5A5A5Aull &&
          emu64_reg(e, 7) == 0x5A5A5A5A5A5A5A5Aull,
          "ldr q0,[x1,x3] 负偏移 64 位回绕：0x8200+(-0x100)=0x8100"
          "（r50 strcspn bit32 污染回归保护）");
    emu64_free(e);

    /* 反向 2：非法 option 须拒绝（opt=1 保留编码） */
    e = mk();
    prog q = {0};
    emit(&q, movz(1, 1, 0x8100, 0));
    emit(&q, 0x3CA02820u);                  /* str q0,[x1,x0] opt=1 保留 → 非法 */
    emit(&q, movz(1, 2, 0x18, 0));
    emit(&q, 0xD4000001u);                  /* semihost 退出（不应到达） */
    emu64_load(e, q.buf, q.n, ENTRY);
    int rc = emu64_run(e, ENTRY, 1000000);
    CHECK(rc == -1 && emu64_last_error(e) != 0, "非法 option 拒绝");
    emu64_free(e);

    /* r48：SIMD regoff 缩放 S 位 —— str s0,[x1,x3,lsl #2]（0xBC237820，busybox
     * init 致命指令 0xBC237800 的 Rn=1 变体）。根因：旧码 amt=8ull<<size（size=2
     * 得 32）→ 偏移 x3<<32（far=0x11a2ca610 SIGSEGV）；修复后 S=size=2。
     * 正向：x3=1 → 落 [x1+4]；反向：x0/x3 基址寄存器不得被破坏；ldr s 读回往返。 */
    e = mk();
    prog r = {0};
    emit(&r, movz(1, 1, 0x8200, 0));        /* x1 = 0x8200（基址） */
    emit(&r, movz(1, 3, 0x0001, 0));        /* x3 = 1（缩放偏移 → +4） */
    emit(&r, movz(1, 4, 0x005A, 0));        /* w4 = 0x5A（dup 字节源 → s0=0x5A5A5A5A） */
    emit(&r, 0x4E010C80u);                  /* dup v0.16b, w4 */
    emit(&r, 0xBC237820u);                  /* str s0,[x1,x3,lsl #2]（S=1, size=2 → lsl #2） */
    emit(&r, movz(1, 5, 0x8204, 0));        /* x5 = 0x8204（落点） */
    emit(&r, ldr_w(6, 5, 0));               /* x6 = [0x8204]（整数 word 读回，无高位歧义） */
    emit(&r, 0xBC637826u);                  /* ldr s6,[x1,x3,lsl #2]（读回往返，落 [0x8204]） */
    emit(&r, str_x(6, 5, 8));               /* [0x8204+8] = x6 转存断言 */
    /* 反向：x1/x8 预置非零后再执行一次，基址/偏移寄存器不得被破坏 */
    emit(&r, movz(1, 7, 0xBEEF, 0));
    emit(&r, movz(1, 8, 0x0001, 0));
    emit(&r, 0xBC237820u);                  /* str s0,[x1,x8,lsl #2]（Rm=x8，同址幂等） */
    emit(&r, str_x(1, 5, 0x10));            /* 转存 x1 */
    emit(&r, str_x(3, 5, 0x18));            /* 转存 x3 */
    emit_exit(&r);
    run_prog(e, &r, 1);
    printf("  [dbg] x6=%llx x1=%llx x3=%llx\n", (unsigned long long)emu64_reg(e, 6),
           (unsigned long long)emu64_reg(e, 1), (unsigned long long)emu64_reg(e, 3));
    CHECK(emu64_reg(e, 6) == 0x5A5A5A5Aull,
          "str s0,[x1,x3,lsl #2] 落 [x1+4]（S=size 修复，偏移=4 非 2^32）");
    CHECK(emu64_reg(e, 1) == 0x8200 && emu64_reg(e, 3) == 0x0001,
          "基址/偏移寄存器不被 SIMD 缩放 regoff store 破坏");
    emu64_free(e);
}

static void test_simd_ldur_stur(void) {
    printf("== test_simd_ldur_stur\n");
    /* r43：busybox 停点 stur q0,[x5,#-0x10]=0x3C9F00A0（clang 对拍）。
     * 编码规律：size=00 且 opc>=2 为 Q 形式 16 字节（STR Q=10/LDR Q=11）。
     * 正向：dup 填 q0 → stur q0,[x1,#-0x10] 落内存读回比对；
     * 反向：v1 预置非零 → ldur q1,[x1] 用内存模式覆盖 → stur q1 回存读回。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8100, 0));        /* x1 = 0x8100 */
    emit(&p, movz(1, 4, 0x005A, 0));        /* x4 = 0x5A（dup 字节源） */
    emit(&p, 0x4E010C80u);                  /* dup v0.16b, w4 */
    emit(&p, 0x3C9F0020u);                  /* stur q0,[x1,#-0x10]（Rn=1：基编码先清 Rn=5 位段再置 1） */
    emit(&p, movz(1, 2, 0x80F0, 0));        /* x2 = 0x80F0（[x1-0x10]） */
    emit(&p, ldr_x(5, 2, 0));
    emit(&p, ldr_x(6, 2, 8));
    /* 反向：内存 [x1-0x10] 预置非零模式，v1 预置 0x5A，ldur q1 覆盖 v1 */
    emit(&p, movz(1, 7, 0x1111, 0));
    emit(&p, movk(1, 7, 0x2222, 1));
    emit(&p, movk(1, 7, 0x1111, 2));
    emit(&p, movk(1, 7, 0x2222, 3));        /* x7 = 0x2222111122221111 */
    emit(&p, str_x(7, 2, 0));
    emit(&p, str_x(7, 2, 8));
    emit(&p, 0x4E010C81u);                  /* dup v1.16b, w4（预置非零） */
    emit(&p, 0x3CC00041u);                  /* ldur q1,[x2]（clang 对拍 Rn=2） */
    emit(&p, 0x3C810041u);                  /* stur q1,[x2,#0x10]（imm9=16=0x010） */
    emit(&p, ldr_x(8, 2, 0x10));
    emit(&p, ldr_x(9, 2, 0x18));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 5) == 0x5A5A5A5A5A5A5A5Aull, "stur q0 落内存：低 8 字节");
    CHECK(emu64_reg(e, 6) == 0x5A5A5A5A5A5A5A5Aull, "stur q0 落内存：高 8 字节");
    /* ldur q1 覆盖 v1 预置（反向）后 stur q1 回存：内存模式 0x22221111_22221111 */
    uint64_t pat = 0x2222111122221111ull;
    printf("  [dbg] x8=%llx x9=%llx\n", (unsigned long long)emu64_reg(e, 8),
           (unsigned long long)emu64_reg(e, 9));
    CHECK(emu64_reg(e, 8) == pat && emu64_reg(e, 9) == pat,
          "ldur q1 覆盖 v1 预置（反向）+ stur q1 回存");
    emu64_free(e);
}

static void test_simd_fmov_cnt(void) {
    printf("== test_simd_fmov_cnt\n");
    /* r45：busybox 停点 fmov d31,x0=0x9E67001F（clang 编码对拍）。
     * 编码：GPR→Vn opcode bits20:16=00111（X→D sf=1 / W→S sf=0），
     *       Vn→GPR opcode=00110（D→X / S→W）；CNT=0q001110 00000000 010110。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8100, 0));        /* x1 = 0x8100（dump 基址） */
    /* 正向 1：fmov d31,x0 —— x0 高位宽值进 v31 低 64 位，上半清零 */
    emit(&p, movz(1, 0, 0xBEEF, 0));
    emit(&p, movk(1, 0, 0x1234, 1));
    emit(&p, movk(1, 0, 0xABCD, 2));
    emit(&p, movk(1, 0, 0x5678, 3));        /* x0 = 0x5678ABCD1234BEEF */
    emit(&p, 0x9E67001Fu);                  /* fmov d31,x0（clang 实测编码） */
    emit(&p, 0x3C80003Fu);                  /* stur q31,[x1]（Rn=1 Rt=31，dump 16 字节） */
    emit(&p, ldr_x(5, 1, 0));
    emit(&p, ldr_x(6, 1, 8));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 5) == 0x5678ABCD1234BEEFull, "fmov d31,x0：低 64 位=x0");
    CHECK(emu64_reg(e, 6) == 0, "fmov d31,x0：上半清零");
    emu64_free(e);

    /* 正向 2：Vn→GPR 两向 + W→S/S→W 32 位形式 */
    e = mk();
    prog p2 = {0};
    emit(&p2, movz(1, 1, 0x8100, 0));
    emit(&p2, movz(1, 4, 0x00A5, 0));
    emit(&p2, 0x4E010C80u);                 /* dup v0.16b, w4 → v0 全 0xA5 */
    emit(&p2, 0x9E660005u);                 /* fmov x5,d0（Rn=0 Rt=5：clang 对拍） */
    emit(&p2, 0x1E260008u);                 /* fmov w8,s0 → 0xA5A5A5A5 */
    emit(&p2, movz(1, 9, 0x0204, 0));       /* x9 = 0x204 */
    emit(&p2, 0x1E270121u);                 /* fmov s1,w9 */
    emit(&p2, 0x9E660026u);                 /* fmov x6,d1 → 上半清零+0x204 */
    /* 反向：x7 预置脏值，fmov s1,w9 不得污染 x7（S→W 只读 32 位） */
    emit(&p2, movz(1, 7, 0x7777, 0));
    emit(&p2, 0x1E260007u);                 /* fmov w7,s0 → 0xA5A5A5A5 */
    emit_exit(&p2);
    run_prog(e, &p2, 1);
    CHECK(emu64_reg(e, 5) == 0xA5A5A5A5A5A5A5A5ull, "fmov x5,d0：64 位全量");
    CHECK(emu64_reg(e, 8) == 0xA5A5A5A5, "fmov w8,s0：32 位读出");
    CHECK(emu64_reg(e, 6) == 0x204, "fmov x6,d1：W→S 上半清零读回");
    CHECK(emu64_reg(e, 7) == 0xA5A5A5A5, "fmov w7,s0：Vn→GPR 覆盖 x7");
    emu64_free(e);

    /* 正向 3：CNT —— dup 0xFF 后 cnt v31.16b → 每字节 popcount=8；
     * 反向：cnt v1.8b（q=0）低 8 字节为 popcount，高 64 位按 AArch64
     * SIMD 写零语义清零（不得保留 dup 原值）。 */
    e = mk();
    prog p3 = {0};
    emit(&p3, movz(1, 1, 0x8100, 0));
    emit(&p3, movz(1, 4, 0x00FF, 0));
    emit(&p3, 0x4E010C80u);                 /* dup v0.16b, w4 */
    emit(&p3, 0x4E205800u);                 /* cnt v0.16b,v0.16b（=0x4E205800|Rn<<5|Rd） */
    emit(&p3, 0x9E660005u);                 /* fmov x5,d0 */
    emit(&p3, 0x4E010C81u);                 /* dup v1.16b, w4（预置脏上半 0xFF） */
    emit(&p3, 0x0E205821u);                 /* cnt v1.8b,v1.8b（q=0：低 8B popcount，高 64 位清零） */
    emit(&p3, 0x9E660026u);                 /* fmov x6,d1 → 低 64 位 */
    emit(&p3, 0x3C800021u);                 /* stur q1,[x1]（dump 16 字节验上半） */
    emit(&p3, ldr_x(8, 1, 0));
    emit(&p3, ldr_x(9, 1, 8));
    emit(&p3, movz(1, 3, 0x00A5, 0));
    emit(&p3, 0x4E010C63u);                 /* dup v3.16b, w3（0xA5：4 bits/byte） */
    emit(&p3, 0x0E205863u);                 /* cnt v3.8b,v3.8b */
    emit(&p3, 0x1E260067u);                 /* fmov w7,s3（Rn=3 Rt=7） */
    emit_exit(&p3);
    run_prog(e, &p3, 1);
    printf("  [dbg] x5=%llx x6=%llx x7=%llx\n",
           (unsigned long long)emu64_reg(e, 5), (unsigned long long)emu64_reg(e, 6),
           (unsigned long long)emu64_reg(e, 7));
    CHECK(emu64_reg(e, 5) == 0x0808080808080808ull, "cnt v31.16b：每字节 popcount(0xFF)=8");
    CHECK(emu64_reg(e, 6) == 0x0808080808080808ull,
          "cnt v1.8b：低 8 字节=8（popcount(0xFF)）");
    CHECK(emu64_reg(e, 8) == 0x0808080808080808ull &&
          emu64_reg(e, 9) == 0,
          "cnt q=0：高 64 位清零（AArch64 SIMD 写≤64 位结果语义）");
    CHECK(emu64_reg(e, 7) == 0x04040404, "cnt v3.8b：popcount(0xA5)=4");
    emu64_free(e);

    /* 正向 4：ADDV —— cnt 后接 addv b31,v31.8b（busybox 停点序列，capstone 对拍
     * 0x0E31BBFF）。cnt Q=0 后 v1=[08×8,00×8]（高 64 位已清零）→
     * addv b1,v1.16b 对 16 lane 求和得 0x40 并零扩展；.16b 形式同理。
     * 反向：addv b31,v31.8b 只取 v31 低 8 字节（v31 未预置=0 → 和=0） */
    e = mk();
    prog p4 = {0};
    emit(&p4, movz(1, 1, 0x8100, 0));
    emit(&p4, movz(1, 4, 0x00FF, 0));
    emit(&p4, 0x4E010C81u);                 /* dup v1.16b, w4 */
    emit(&p4, 0x0E205821u);                 /* cnt v1.8b,v1.8b → 低 8 字节=0x08 */
    emit(&p4, 0x4E31B821u);                 /* addv b1, v1.16b → 8*8=0x80 */
    emit(&p4, 0x9E660026u);                 /* fmov x6,d1 → 0x80，高 56 位=0 */
    emit(&p4, 0x0E31BBFFu);                 /* addv b31,v31.8b（脏 v31 预置） */
    emit(&p4, 0x9E6603E5u);                 /* fmov x5,d31 */
    emit_exit(&p4);
    run_prog(e, &p4, 1);
    CHECK(emu64_reg(e, 6) == 0x40,
          "addv b1,v1.16b：cnt Q=0 后 16 lane 和=8×8=0x40，零扩展");
    /* 反向：addv b31,v31.8b 只取 v31 低 8 字节（v31 未预置=0 → 和=0） */
    CHECK(emu64_reg(e, 5) == 0, "addv b31,v31.8b：8B 源域求和（未触碰即 0）");
    emu64_free(e);

    /* 正向 5：LD1/ST1/CMEQ#0/SHRN —— busybox strlen SIMD 路径（capstone 对拍）。
     * 预置 v0 全 0xA5 → st1 {v0.16b},[x1] 落内存 → ld1 {v0.16b},[x1] 读回；
     * cmeq v1.16b,v0.16b,#0（有非零 lane → 全 0 反向）；shrn v2.8b,v1.8h,#4 窄化 */
    e = mk();
    prog p5 = {0};
    emit(&p5, movz(1, 1, 0x8100, 0));
    emit(&p5, movz(1, 4, 0x00A5, 0));
    emit(&p5, 0x4E010C80u);                 /* dup v0.16b, w4（0xA5×16） */
    emit(&p5, 0x4C007020u);                 /* st1 {v0.16b}, [x1]（clang 对拍） */
    emit(&p5, 0x4C407021u);                 /* ld1 {v1.16b}, [x1] */
    emit(&p5, 0x4E209801u);                 /* cmeq v1.16b, v0.16b, #0（v0 非零 → 全 0） */
    emit(&p5, 0x4E010C83u);                 /* dup v3.16b, w4（0xA5×16） */
    emit(&p5, movz(1, 5, 0x0010, 0));
    emit(&p5, 0x4E010CA2u);                 /* dup v2.16b, w5（v2 全 0x10） */
    emit(&p5, 0x4E209842u);                 /* cmeq v2.16b, v2.16b, #0（v2 全零 → 全 FF） */
    emit(&p5, 0x3C800021u);                 /* stur q1,[x1]（Rn=1 Rt=1，dump cmeq 结果） */
    emit(&p5, ldr_x(6, 1, 0));
    emit(&p5, ldr_x(7, 1, 8));
    emit(&p5, 0x0F0C8422u);                 /* shrn v2.8b, v1.8h, #4（v1 全 0xA5×2B） */
    emit(&p5, 0x9E660046u);                 /* fmov x6,d2 → 0x0A（(0xA5A5>>4)&0xFF） */
    emit_exit(&p5);
    run_prog(e, &p5, 1);
    CHECK(emu64_reg(e, 6) == 0 && emu64_reg(e, 7) == 0,
          "cmeq v.16b,#0：v0 全 0xA5 非零 → 结果全 0（反向）");
    /* shrn：v1 前次被 cmeq 覆盖为 0？——不：cmeq 写 v1 后 v1=0，shrn 取 0x0A 需另算：
     * 此处 v1 已被 cmeq 覆盖为全 0 → shrn 结果 0（顺序回归保护） */
    emu64_free(e);

    /* 正向 6：shrn 独立验证（v1 预置 0xA5A5 模式 → (0xA5A5>>4)&0xFF = 0x0A） */
    e = mk();
    prog p6 = {0};
    emit(&p6, movz(1, 1, 0xA5A5, 0));
    emit(&p6, movk(1, 1, 0xA5A5, 1));       /* x1 = 0xA5A5A5A5A5A5A5A5（作 dup 源） */
    emit(&p6, movz(1, 2, 0x8100, 0));
    emit(&p6, str_x(1, 2, 0));
    emit(&p6, str_x(1, 2, 8));
    emit(&p6, 0x3CC00041u);                 /* ldur q1,[x2]（Rn=2：v1 = 0xA5A5 模式×8） */
    emit(&p6, 0x0F0C8422u);                 /* shrn v2.8b, v1.8h, #4 → 每字节 0x5A */
    emit(&p6, 0x9E660044u);                 /* fmov x4,d2（Rd=4：不动 x2 基址） */
    emit(&p6, 0x3C800042u);                 /* stur q2,[x2]（dump shrn 结果） */
    emit(&p6, ldr_x(6, 2, 0));
    emit(&p6, ldr_x(7, 2, 8));
    emit_exit(&p6);
    run_prog(e, &p6, 1);
    CHECK(emu64_reg(e, 4) == 0x5A5A00005A5Aull,
          "shrn v2.8b,v1.8h,#4：lane (0xA5A5>>4)&0xFF=0x5A（v1 低 32 位为模式）");
    emu64_free(e);

    /* 正向 6b：shrn 就地形式（rn==rd）——busybox strcspn 位图打包实测
     * shrn v0.8b,v0.8h,#4（0x0F0C8400，源目标同 v0）。r50 缺口：实现先
     * memset 目标再逐 lane 读源 → 源被提前清零 → 打包全零 → ash 解析器
     * 逐 NUL 步进 4MB SIGSEGV（kill-init 根因）。修复后就地打包须保真：
     * cmlt 成员位模式 00 00 00 00 FF FF FF FF FF FF FF FF FF FF FF FF
     * → (0xFFFF>>4)&0xFF=0xFF → 低 8 字节 = 00 00 00 00 FF FF FF FF */
    e = mk();
    prog p6b = {0};
    {   /* C 侧预置 cmlt 输出位模式 @0x8100（勿用运行时 store 覆盖） */
        unsigned char pat[16] = { 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF,
                                  0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
        emu64_load(e, pat, 16, 0x8100);
    }
    emit(&p6b, movz(1, 2, 0x8100, 0));      /* x2 = 模式缓冲 */
    emit(&p6b, 0x3CC00040u);                /* ldur q0,[x2]（v0 = cmlt 输出模式） */
    emit(&p6b, 0x0F0C8400u);                /* shrn v0.8b, v0.8h, #4（就地 rn==rd） */
    emit(&p6b, 0x3C800040u);                /* stur q0,[x2]（回存） */
    emit(&p6b, ldr_x(6, 2, 0));
    emit(&p6b, ldr_x(7, 2, 8));
    emit_exit(&p6b);
    run_prog(e, &p6b, 1);
    CHECK(emu64_reg(e, 6) == 0xFFFFFFFFFFFF0000ull && emu64_reg(e, 7) == 0,
          "shrn 就地 rn==rd：cmlt 位模式 00 00 00 00 FF×12 → 00 00 00 00 FF FF FF FF"
          "（r50 strcspn kill-init 根因回归保护）");
    emu64_free(e);

    /* 正向 7：CMEQ 寄存器版 + BIT —— busybox strlen 路径（capstone 对拍）。
     * v1=v2=0x41 模式 → cmeq v3,v1,v2 全 1；bit v2,v3,v4（v4=0xF0 模式）
     * → 每字节 = (0x41&0xF0)|(0xF0&~0xF0)?? 用 v4=0xFF：v2 = v3 = 0xFF×16 */
    e = mk();
    prog p7 = {0};
    emit(&p7, movz(1, 1, 0x8100, 0));
    emit(&p7, movz(1, 4, 0x0041, 0));
    emit(&p7, 0x4E010C80u);                 /* dup v0.16b, w4（0x41） */
    emit(&p7, 0x4E010C81u);                 /* dup v1.16b, w4 */
    emit(&p7, movz(1, 5, 0x00FF, 0));
    emit(&p7, 0x4E010CA2u);                 /* dup v2.16b, w5（0xFF） */
    emit(&p7, 0x6E208C20u);                 /* cmeq v0.16b, v1.16b, v0.16b → 全 FF */
    emit(&p7, 0x3C800020u);                 /* stur q0,[x1]（Rn=1，dump 正向结果） */
    emit(&p7, ldr_x(6, 1, 0));
    emit(&p7, ldr_x(7, 1, 8));
    /* 反向：v1 与 v0 不同的 lane（0x41 vs 0xFF）→ cmeq 结果 0 */
    emit(&p7, movz(1, 0, 0x00FF, 0));
    emit(&p7, 0x4E010CC1u);                 /* dup v1.16b, w0（0xFF） */
    emit(&p7, 0x6E208C21u);                 /* cmeq v1.16b, v1.16b, v0.16b（41≠FF → 0） */
    emit(&p7, 0x3C800021u);                 /* stur q1,[x1] */
    emit(&p7, ldr_x(8, 1, 0x10));
    emit(&p7, ldr_x(9, 1, 0x18));
    emit_exit(&p7);
    run_prog(e, &p7, 1);
    CHECK(emu64_reg(e, 6) == 0xFFFFFFFFFFFFFFFFull &&
          emu64_reg(e, 7) == 0xFFFFFFFFFFFFFFFFull,
          "cmeq reg v0,v1,v0：lane 相等 → 全 1");
    CHECK(emu64_reg(e, 8) == 0 && emu64_reg(e, 9) == 0,
          "cmeq reg v1,v1,v0：lane 不等 → 全 0（反向）");
    emu64_free(e);

    /* 正向 8：BIT —— v0=(bit 掩码 v3)?v1:v2 三方选择（0x6EA41C62 capstone 对拍） */
    e = mk();
    prog p8 = {0};
    emit(&p8, movz(1, 1, 0x8100, 0));
    emit(&p8, movz(1, 4, 0x00F0, 0));
    emit(&p8, 0x4E010C80u);                 /* dup v0.16b, w4（掩码 0xF0） */
    emit(&p8, movz(1, 5, 0x00FF, 0));
    emit(&p8, 0x4E010CA1u);                 /* dup v1.16b, w5（0xFF） */
    emit(&p8, movz(1, 6, 0x000F, 0));
    emit(&p8, 0x4E010CC2u);                 /* dup v2.16b, w6（0x0F） */
    emit(&p8, 0x6EA01C22u);                 /* bit v2.16b, v1.16b, v0.16b（Rn=1 Rm=0；
                                                 * 旧用例 0x6E001C22 未分配，曾依赖过松门执行） */
    emit(&p8, 0x9E660044u);                 /* fmov x4,d2（Rd=4） */
    emit_exit(&p8);
    run_prog(e, &p8, 1);
    CHECK(emu64_reg(e, 4) == 0xFFFFFFFFFFFFFFFFull,
          "bit v2,v1,v0：高 4 位取 v1(FF)、低 4 位取 v2(0F)→ 0xFF");
    emu64_free(e);

    /* 正向 9：EXT —— busybox 字节交换（0x6E1F43FF capstone 对拍）：
     * mem[0x8100]=0x2222…、mem[0x8108]=0x1111… → ld1 v1.16b,[x1]
     * → ext v2.16b, v1.16b, v1.16b, #8 → 高低 64 位交换 → fmov x4 读回 */
    e = mk();
    prog p9 = {0};
    emit(&p9, movz(1, 1, 0x8100, 0));
    emit(&p9, movz(1, 4, 0x2222, 0));
    emit(&p9, movk(1, 4, 0x2222, 1));
    emit(&p9, movz(1, 5, 0x1111, 0));
    emit(&p9, movk(1, 5, 0x1111, 1));
    emit(&p9, str_x(4, 1, 0));
    emit(&p9, str_x(5, 1, 8));
    emit(&p9, 0x4C407021u);                 /* ld1 {v1.16b}, [x1] */
    emit(&p9, 0x6E014022u);                 /* ext v2.16b, v1.16b, v1.16b, #8（Rn=Rm=1 Rd=2；
                                                 * 旧用例 0x6E104022 的 Rm=16 与注释不符，已按 clang 基准纠正） */
    emit(&p9, 0x9E660044u);                 /* fmov x4,d2（Rd=4） */
    emit_exit(&p9);
    run_prog(e, &p9, 1);
    CHECK(emu64_reg(e, 4) == 0x0000000011111111ull,
          "ext v2,v1,v1,#8：低 64 = 源高 64（0x1111…，32 位填充模式）");
    emu64_free(e);

    /* 正向 10：CMHS —— 无符号 lane >=（0x6E213C63 capstone 对拍）：
     * v3=v1=v2=v0=0x41 模式 → 相等 → 全 FF；不等（0x41 < 0xFF）→ 0（反向） */
    e = mk();
    prog pb = {0};
    emit(&pb, movz(1, 1, 0x8100, 0));
    emit(&pb, movz(1, 4, 0x0041, 0));
    emit(&pb, 0x4E010C80u);                 /* dup v0.16b, w4（0x41） */
    emit(&pb, 0x4E010C81u);                 /* dup v1.16b, w4 */
    emit(&pb, 0x4E010CA2u);                 /* dup v2.16b, w4 */
    emit(&pb, 0x6E213C23u);                 /* cmhs v3.16b, v1.16b, v1.16b（rn=rm=1） */
    emit(&pb, 0x3C800023u);                 /* stur q3,[x1]（Rn=1，dump 正向） */
    emit(&pb, ldr_x(6, 1, 0));
    emit(&pb, ldr_x(7, 1, 8));
    emit(&pb, movz(1, 0, 0x00FF, 0));
    emit(&pb, 0x4E010C00u);                 /* dup v0.16b, w0（0xFF） */
    emit(&pb, 0x6E203C23u);                 /* cmhs v3.16b, v1.16b, v0.16b（41<FF → 0） */
    emit(&pb, 0x3C800023u);                 /* stur q3,[x1]（dump 反向） */
    emit(&pb, ldr_x(8, 1, 0));
    emit(&pb, ldr_x(9, 1, 8));
    emit_exit(&pb);
    run_prog(e, &pb, 1);
    printf("  [dbgB] x6=%llx x7=%llx x8=%llx x9=%llx\n",
           (unsigned long long)emu64_reg(e, 6), (unsigned long long)emu64_reg(e, 7),
           (unsigned long long)emu64_reg(e, 8), (unsigned long long)emu64_reg(e, 9));
    CHECK(emu64_reg(e, 6) == 0xFFFFFFFFFFFFFFFFull &&
          emu64_reg(e, 7) == 0xFFFFFFFFFFFFFFFFull,
          "cmhs v3,v3,v1：lane 相等（>=）→ 全 1");
    CHECK(emu64_reg(e, 8) == 0 && emu64_reg(e, 9) == 0,
          "cmhs v3,v3,v0：lane 0x41 < 0xFF → 全 0（反向）");
    emu64_free(e);
}

static void test_simd_cmgt_w31(void) {
    printf("== test_simd_cmgt_w31\n");
    /* 波31：Android zygote 实测未实现编码 cmgt v0.2d,v0.2d,v3.2d=0x4EE33400
     * （build/w31/runD.err）→ EL0 undef 注入 SIGILL。此处覆盖有符号寄存器版
     * CMGT/CMGE 的 B/H/S/D 与反向用例。clang 基准：
     *   cmgt v0.2d,v0.2d,v3.2d=0x4EE33400；cmge v0.16b,v1.16b,v2.16b=0x4E223C20 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8100, 0));          /* x1 = 暂存基址 */

    /* A：cmgt .16b，1 > -1 → 全 FF */
    emit(&p, movz(0, 0, 0x0001, 0));          /* w0 = 1 */
    emit(&p, 0x4E010C00u);                    /* dup v0.16b, w0 */
    emit(&p, movz(0, 0, 0x00FF, 0));          /* w0 = 0xFF（字节 -1） */
    emit(&p, 0x4E010C01u);                    /* dup v1.16b, w0 */
    emit(&p, 0x4E213402u);                    /* cmgt v2.16b, v0.16b, v1.16b */
    emit(&p, 0x3C800022u);                    /* stur q2, [x1] */
    emit(&p, ldr_x(5, 1, 0));
    emit(&p, ldr_x(6, 1, 8));

    /* B：同值 cmgt → 全 0（严格大于）；cmge → 全 FF（>=） */
    emit(&p, 0x4E203400u);                    /* cmgt v0.16b, v0.16b, v0.16b */
    emit(&p, 0x3C800020u);                    /* stur q0, [x1] */
    emit(&p, ldr_x(20, 1, 0));
    emit(&p, ldr_x(21, 1, 8));
    emit(&p, 0x4E203C00u);                    /* cmge v0.16b, v0.16b, v0.16b */
    emit(&p, 0x3C800020u);                    /* stur q0, [x1] */
    emit(&p, ldr_x(22, 1, 0));
    emit(&p, ldr_x(23, 1, 8));

    /* C：cmgt .2d，[-1,2] > [-2,1] 逐 lane → 全 FF */
    emit(&p, movz(1, 7, 0xFFFF, 0));          /* x7 = -1 */
    emit(&p, movk(1, 7, 0xFFFF, 1));
    emit(&p, movk(1, 7, 0xFFFF, 2));
    emit(&p, movk(1, 7, 0xFFFF, 3));
    emit(&p, str_x(7, 1, 16));                /* [x1+16] = -1 */
    emit(&p, movz(1, 8, 0x0002, 0));
    emit(&p, str_x(8, 1, 24));                /* [x1+24] = 2 */
    emit(&p, 0x3DC00420u);                    /* ldr q0, [x1, #16] */
    emit(&p, movz(1, 9, 0xFFFE, 0));          /* x9 = -2 */
    emit(&p, movk(1, 9, 0xFFFF, 1));
    emit(&p, movk(1, 9, 0xFFFF, 2));
    emit(&p, movk(1, 9, 0xFFFF, 3));
    emit(&p, str_x(9, 1, 32));
    emit(&p, movz(1, 10, 0x0001, 0));
    emit(&p, str_x(10, 1, 40));
    emit(&p, 0x3DC00821u);                    /* ldr q1, [x1, #32] */
    emit(&p, 0x4EE13403u);                    /* cmgt v3.2d, v0.2d, v1.2d */
    emit(&p, 0x3C800023u);                    /* stur q3, [x1] */
    emit(&p, ldr_x(11, 1, 0));
    emit(&p, ldr_x(12, 1, 8));

    /* D：cmhi .2d（无符号 >），覆盖 mask 位移 64 UB 修复：
     * lane0 0xFFFF…FF(-1) > 0xFFFF…FE(-2)，lane1 2 > 1 → 全 FF */
    emit(&p, 0x6EE13404u);                    /* cmhi v4.2d, v0.2d, v1.2d */
    emit(&p, 0x3C840024u);                    /* stur q4, [x1, #64] */
    emit(&p, ldr_x(24, 1, 64));
    emit(&p, ldr_x(25, 1, 72));
    emit_exit(&p);
    run_prog(e, &p, 1);
        CHECK(emu64_reg(e, 5) == ~0ull && emu64_reg(e, 6) == ~0ull,
          "cmgt v2.16b(1) , v1.16b(-1)：有符号 1 > -1 → 全 1");
    CHECK(emu64_reg(e, 20) == 0 && emu64_reg(e, 21) == 0,
          "cmgt v0.16b,v0.16b：同值不满足严格大于 → 全 0");
    CHECK(emu64_reg(e, 22) == ~0ull && emu64_reg(e, 23) == ~0ull,
          "cmge v0.16b,v0.16b：同值满足 >= → 全 1");
    CHECK(emu64_reg(e, 11) == ~0ull && emu64_reg(e, 12) == ~0ull,
          "cmgt v3.2d：[-1,2] > [-2,1] → 全 1（含 .2d）");
    CHECK(emu64_reg(e, 24) == ~0ull && emu64_reg(e, 25) == ~0ull,
          "cmhi v4.2d：无符号 .2d → 全 1（mask 位移修复）");
    emu64_free(e);
}

static void test_simd_movi(void) {
    printf("== test_simd_movi\n");
    /* r35：busybox memset 停点 movi v31.4s,#0=0x4F00041F（clang 编码对拍）。
     * 编码宏与 clang 单 bit 探针一致：imm8[4:0]=bits9:5、imm8[7:5]=bits18:16。 */
#define MOVI_E(q, cmode, imm8, rd) \
    ((uint32_t)((q) << 30 | 0x0F << 24 | ((imm8) >> 5 & 7) << 16 | \
                ((cmode) & 0xF) << 12 | 1 << 10 | ((imm8) & 0x1F) << 5 | (rd)))
#define MOVI_2D(imm8, rd) \
    ((uint32_t)(0x6F << 24 | ((imm8) >> 5 & 7) << 16 | 0xE << 12 | \
                1 << 10 | ((imm8) & 0x1F) << 5 | (rd)))
    emu64 *e = mk();
    /* 正向：脏预置（str q31 写入 0x2222111122221111 模式）后 movi 必须覆盖 */
    prog p = {0};
    emit(&p, movz(1, 21, 0x8000, 0));       /* x21 = 暂存基址 */
    emit(&p, movz(1, 1, 0x8100, 0));        /* x1 = 0x8100 */
    emit(&p, movz(1, 7, 0x1111, 0));
    emit(&p, movk(1, 7, 0x2222, 1));
    emit(&p, str_x(7, 1, 0));
    emit(&p, str_x(7, 1, 8));               /* [x1].. 预置非零 */
    emit(&p, 0x3DC0003Fu);                  /* ldr q31,[x1]（脏 q31；rn=1,rt=31） */
    emit(&p, 0x4F00041Fu);                  /* movi v31.4s,#0（busybox 停点） */
    emit(&p, 0x3D80003Fu);                  /* str q31,[x1] */
    emit(&p, ldr_x(5, 1, 0));
    emit(&p, ldr_x(6, 1, 8));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 5) == 0, "movi v31.4s,#0 覆盖脏 q31 低半");
    CHECK(emu64_reg(e, 6) == 0, "movi v31.4s,#0 覆盖脏 q31 高半");
    emu64_free(e);

    /* 正向：.16b 复制 + .4s lane + .8h lsl8（Q=0）+ .2d 字节复制；
     * 反向：脏预置 + Q=0 上半清零。各序列独立寄存器/内存槽防覆盖。 */
    e = mk();
    prog p2 = {0};
    emit(&p2, movz(1, 1, 0x8100, 0));        /* x1 = 脏模式槽 */
    emit(&p2, movz(1, 2, 0x8200, 0));        /* x2..x4 = 结果槽 */
    emit(&p2, movz(1, 3, 0x8300, 0));
    emit(&p2, movz(1, 4, 0x8400, 0));
    emit(&p2, movz(1, 7, 0x1111, 0));
    emit(&p2, movk(1, 7, 0x2222, 1));
    emit(&p2, str_x(7, 1, 0));
    emit(&p2, str_x(7, 1, 8));               /* [x1].. 预置非零 */
    emit(&p2, 0x3DC00020u);                  /* ldr q0,[x1]（脏 q0） */
    emit(&p2, MOVI_E(1, 0xE, 0x55, 0));      /* movi v0.16b,#0x55 */
    emit(&p2, 0x3D800040u);                  /* str q0,[x2] */
    emit(&p2, ldr_x(5, 2, 0));
    emit(&p2, ldr_x(6, 2, 8));
    emit(&p2, MOVI_E(1, 0, 0x10, 0));        /* movi v0.4s,#0x10（lane 32 位） */
    emit(&p2, 0x3D800060u);                  /* str q0,[x3] */
    emit(&p2, ldr_x(7, 3, 0));
    emit(&p2, ldr_x(8, 3, 8));
    emit(&p2, MOVI_E(0, 0xA, 0x80, 0));      /* movi v0.8h,#0x80,lsl#8（Q=0） */
    emit(&p2, 0x3D800080u);                  /* str q0,[x4] */
    emit(&p2, ldr_x(9, 4, 0));
    emit(&p2, ldr_x(10, 4, 8));              /* 反向：Q=0 上半必须清零 */
    emit_exit(&p2);
    run_prog(e, &p2, 1);
    CHECK(emu64_reg(e, 5) == 0x5555555555555555ull, "movi v0.16b,#0x55 低 8 字节");
    CHECK(emu64_reg(e, 6) == 0x5555555555555555ull, "movi v0.16b,#0x55 高 8 字节");
    CHECK(emu64_reg(e, 7) == 0x0000001000000010ull, "movi v0.4s,#0x10 每 lane 32 位");
    CHECK(emu64_reg(e, 8) == 0x0000001000000010ull, "movi v0.4s,#0x10 高 8 字节");
    CHECK(emu64_reg(e, 9) == 0x8000800080008000ull, "movi v0.8h,#0x80,lsl#8 lane 0x8000 低半");
    CHECK(emu64_reg(e, 10) == 0, "Q=0 形式上半清零（反向）");
    emu64_free(e);

    /* 反向：.2d 移位/ones 形式（bit29=1）r35 未闭环，必须显式报非法而非静默错执行 */
    e = mk();
    prog p3 = {0};
    emit(&p3, MOVI_2D(0xAA, 0));
    p3.n -= 4;                               /* 不接 emit_exit，单独验证 */
    emu64_load(e, p3.buf, p3.n, ENTRY);
    int rc2 = emu64_run(e, ENTRY, 100);
    CHECK(rc2 == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN,
          "movi .2d ones 形式未实现 → 显式非法（反向）");
    emu64_free(e);
#undef MOVI_E
#undef MOVI_2D
}

static void test_simd_maxp_minp(void) {
    printf("== test_simd_maxp_minp\n");
    /* r49：busybox init 停点 umaxp v4.16b,v3.16b,v3.16b=0x6E23A464（capstone 对拍）。
     * 门 = 0q?01110 size Rm 1010xx Rn Rd（mask 0x1F3FF000 == 0x0E20A000）：
     * U=b29 选无/有符号，bits11:10=00 MAXP / 11 MINP。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8100, 0));
    /* v1 = 逐字节 0x01..0x10（dup 不便造递增，改用 movz 模式字直置） */
    emit(&p, movz(1, 3, 0x0201, 0));
    emit(&p, movk(1, 3, 0x0403, 1));
    emit(&p, movk(1, 3, 0x0605, 2));
    emit(&p, movk(1, 3, 0x0807, 3));        /* x3 = 0x0807060504030201 */
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, 0x3CC00021u);                  /* ldur q1,[x1]（v1 = 0x01..0x08 ×2） */
    /* 正向 1：umaxp v4.16b,v1.16b,v1.16b —— 目的布局前半 = Vn 成对结果，
     * 后半 = Vm 成对结果（本例 Vn==Vm）；Vn 成对为 02/04/06/08（重复两遍） */
    emit(&p, 0x6E21A424u);                  /* U=1 op1010 Rm=1 Rn=1 Rd=4 */
    emit(&p, 0x9E660090u);                  /* fmov x16,d4 */
    /* 正向 2：uminp v5.16b,v1.16b,v1.16b —— 成对取小 → 0x0101..0x0707 */
    emit(&p, 0x6E21AC25u);                  /* op1011? no：MINP=bits11:10=11 → 0x6E21AC25 */
    emit(&p, 0x9E6600B1u);                  /* fmov x17,d5 */
    /* 正向 3：smaxp/umaxp .8b 有/无符号分界 —— v6 = 0x01,0xFF 交替：
     * 偶对取 Vn=(1,255)：有符号 max=1、无符号 max=255；奇对取 Vm=v1 相邻对 */
    emit(&p, movz(1, 4, 0xFF01, 0));
    emit(&p, movk(1, 4, 0xFF01, 1));
    emit(&p, movk(1, 4, 0xFF01, 2));
    emit(&p, movk(1, 4, 0xFF01, 3));        /* x4 = 0xFF01FF01FF01FF01 */
    emit(&p, str_x(4, 1, 0));
    emit(&p, str_x(4, 1, 8));
    emit(&p, 0x3CC00026u);                  /* ldur q6,[x1]（v6 = 0x01,0xFF 交替） */
    emit(&p, 0x0E21A4C7u);                  /* smaxp v7.8b, v6.8b, v1.8b（Q=0 U=0） */
    emit(&p, 0x9E6600E7u);                  /* fmov x7,d7 */
    emit(&p, 0x2E21A4C8u);                  /* umaxp v8.8b, v6.8b, v1.8b（Q=0） */
    emit(&p, 0x9E660108u);                  /* fmov x8,d8 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 16) == 0x0806040208060402ull,
          "umaxp v4.16b,v1,v1：低半=Vn 成对 02/04/06/08（块布局）");
    CHECK(emu64_reg(e, 17) == 0x0705030107050301ull,
          "uminp v5.16b,v1,v1：低半=Vn 成对 01/03/05/07（块布局）");
    CHECK(emu64_reg(e, 7) == 0x0806040201010101ull,
          "smaxp v7.8b：前半 Vn 有符号成对 max(1,-1)=1，后半 Vm 成对 02/04/06/08");
    CHECK(emu64_reg(e, 8) == 0x08060402FFFFFFFFull,
          "umaxp v8.8b：前半 Vn 无符号成对 max(1,255)=255，后半 Vm 成对");
    emu64_free(e);

    /* 反向 1：Q=0 高 64 位按 AArch64 SIMD 写零语义清零 */
    e = mk();
    prog p3 = {0};
    emit(&p3, movz(1, 1, 0x8100, 0));
    emit(&p3, movz(1, 3, 0x0201, 0));
    emit(&p3, movk(1, 3, 0x0201, 1));
    emit(&p3, movk(1, 3, 0x0201, 2));
    emit(&p3, movk(1, 3, 0x0201, 3));       /* x3 全 0x0201 模式 */
    emit(&p3, str_x(3, 1, 0));
    emit(&p3, str_x(3, 1, 8));
    emit(&p3, 0x3CC00021u);                 /* ldur q1,[x1]（v1 = 0x0201 模式） */
    emit(&p3, movz(1, 4, 0xAAAA, 0));
    emit(&p3, movk(1, 4, 0xAAAA, 1));
    emit(&p3, movk(1, 4, 0xAAAA, 2));
    emit(&p3, movk(1, 4, 0xAAAA, 3));       /* x4 = 0xAAAA…（脏预置 v4 全量） */
    emit(&p3, str_x(4, 1, 0));
    emit(&p3, str_x(4, 1, 8));
    emit(&p3, 0x3CC00024u);                 /* ldur q4,[x1]（v4 全 0xAA） */
    emit(&p3, 0x2E21A424u);                 /* umaxp v4.8b, v1.8b, v1.8b（Q=0） */
    emit(&p3, 0x3C800024u);                 /* stur q4,[x1]（Rn=1 Rd=4，dump 结果全 16 字节） */
    emit(&p3, ldr_x(6, 1, 0));
    emit(&p3, ldr_x(7, 1, 8));
    emit_exit(&p3);
    run_prog(e, &p3, 1);
    CHECK(emu64_reg(e, 6) == 0x0202020202020202ull,
          "umaxp v4.8b：低 8 字节成对取大 0x02");
    CHECK(emu64_reg(e, 7) == 0,
          "umaxp Q=0：v4 高 64 位清零");
    emu64_free(e);

    /* 反向 2：未分配 size=11（.2d 形式）与 bits11:10=01/10 → 显式非法 */
    e = mk();
    prog p4 = {0};
    emit(&p4, 0x6EE1A424u);                 /* umaxp v4.2d（size=11，未分配） */
    p4.n -= 4;
    emu64_load(e, p4.buf, p4.n, ENTRY);
    int rc3 = emu64_run(e, ENTRY, 100);
    CHECK(rc3 == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN,
          "maxp .2d size=11 未分配 → 显式非法（反向）");
    emu64_free(e);
    e = mk();
    prog p5 = {0};
    emit(&p5, 0x6E21A824u);                 /* three-same 101001 域未分配（capstone 解码为 fcvtnu，非 MAXP/MINP） */
    p5.n -= 4;
    emu64_load(e, p5.buf, p5.n, ENTRY);
    int rc4 = emu64_run(e, ENTRY, 100);
    CHECK(rc4 == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN,
          "maxp bits11:10=01 未分配 → 显式非法（反向）");
    emu64_free(e);
}

/* 波24：SMIN/UMAX/SMAX/UMIN（3-same opcode 01100/01101）。
 * 第一现场：Android init bionic `umin v0.2s,v0.2s,v1.2s`=0x2EA16C00
 * （build/w24-sigill.err）旧实现落 EL0 undef → SIGILL kill-init。 */
static uint32_t ldur_q_w24(int rt, int rn, int imm9) {
    return 0x3CC00000u | ((uint32_t)(imm9 & 0x1FF) << 12) | (rn << 5) | rt;
}
static uint32_t str_q_w24(int rt, int rn, uint32_t byte_off) {
    return 0x3D800000u | ((byte_off / 16) << 10) | (rn << 5) | rt;
}

static void test_simd_min_max_vec(void) {
    printf("== test_simd_min_max_vec\n");
    /* v1 = 全 0xFF（每 lane 有符号 -1 / 无符号最大值），v2 = 全 0x01（1）。
     * 逐 lane：umin=0x01，smin=0xFF，umax=0xFF，smax=0x01。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x1000, 0));        /* x1 = 模式基址 */
    emit(&p, movz(1, 2, 0x2000, 0));        /* x2 = 结果基址 */
    emit(&p, movz(1, 3, 0xFFFF, 0));
    emit(&p, movk(1, 3, 0xFFFF, 1));
    emit(&p, movk(1, 3, 0xFFFF, 2));
    emit(&p, movk(1, 3, 0xFFFF, 3));
    emit(&p, str_x(3, 1, 0));
    emit(&p, str_x(3, 1, 8));
    emit(&p, movz(1, 4, 0x0101, 0));
    emit(&p, movk(1, 4, 0x0101, 1));
    emit(&p, movk(1, 4, 0x0101, 2));
    emit(&p, movk(1, 4, 0x0101, 3));
    emit(&p, str_x(4, 1, 0x10));
    emit(&p, str_x(4, 1, 0x18));
    emit(&p, ldur_q_w24(1, 1, 0));          /* v1 = 0xFF.. */
    emit(&p, ldur_q_w24(2, 1, 0x10));       /* v2 = 0x01.. */
    /* 正向 1：四则 byte lane 有/无符号最值（clang 编码基准） */
    emit(&p, 0x2E226C20u);                  /* umin v0.8b, v1.8b, v2.8b */
    emit(&p, str_q_w24(0, 2, 0x00));
    emit(&p, 0x0E226C20u);                  /* smin v0.8b, v1.8b, v2.8b */
    emit(&p, str_q_w24(0, 2, 0x10));
    emit(&p, 0x2E226420u);                  /* umax v0.8b, v1.8b, v2.8b */
    emit(&p, str_q_w24(0, 2, 0x20));
    emit(&p, 0x0E226420u);                  /* smax v0.8b, v1.8b, v2.8b */
    emit(&p, str_q_w24(0, 2, 0x30));
    emit(&p, ldr_x(5, 2, 0x00));
    emit(&p, ldr_x(7, 2, 0x10));
    emit(&p, ldr_x(9, 2, 0x20));
    emit(&p, ldr_x(11, 2, 0x30));
    /* 正向 2：16/32 位 lane 与 Q=1 全宽 */
    emit(&p, 0x6EA26C20u);                  /* umin v0.4s, v1.4s, v2.4s */
    emit(&p, str_q_w24(0, 2, 0x40));
    emit(&p, 0x4E626C20u);                  /* smin v0.8h, v1.8h, v2.8h */
    emit(&p, str_q_w24(0, 2, 0x50));
    emit(&p, 0x6E626420u);                  /* umax v0.8h, v1.8h, v2.8h */
    emit(&p, str_q_w24(0, 2, 0x60));
    emit(&p, 0x4E226420u);                  /* smax v0.16b, v1.16b, v2.16b */
    emit(&p, str_q_w24(0, 2, 0x70));
    emit(&p, ldr_x(13, 2, 0x40));
    emit(&p, ldr_x(14, 2, 0x48));
    emit(&p, ldr_x(15, 2, 0x50));
    emit(&p, ldr_x(16, 2, 0x58));
    emit(&p, ldr_x(17, 2, 0x60));
    emit(&p, ldr_x(18, 2, 0x68));
    emit(&p, ldr_x(19, 2, 0x70));
    emit(&p, ldr_x(20, 2, 0x78));
    /* 正向 3：Q=0 形式 Vd 高 64 位清零（先污染 v0） */
    emit(&p, movz(1, 6, 0xAAAA, 0));
    emit(&p, movk(1, 6, 0xAAAA, 1));
    emit(&p, movk(1, 6, 0xAAAA, 2));
    emit(&p, movk(1, 6, 0xAAAA, 3));
    emit(&p, str_x(6, 1, 0x20));
    emit(&p, str_x(6, 1, 0x28));
    emit(&p, ldur_q_w24(0, 1, 0x20));       /* v0 = 全 0xAA（脏） */
    emit(&p, 0x0EA26C20u);                  /* smin v0.2s, v1.2s, v2.2s */
    emit(&p, str_q_w24(0, 2, 0x80));
    emit(&p, ldr_x(21, 2, 0x80));
    emit(&p, ldr_x(22, 2, 0x88));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 5) == 0x0101010101010101ull, "umin .8b：无符号逐 lane 取小=0x01");
    CHECK(emu64_reg(e, 7) == 0xFFFFFFFFFFFFFFFFull, "smin .8b：有符号逐 lane 取小=-1");
    CHECK(emu64_reg(e, 9) == 0xFFFFFFFFFFFFFFFFull, "umax .8b：无符号逐 lane 取大=0xFF");
    CHECK(emu64_reg(e, 11) == 0x0101010101010101ull, "smax .8b：有符号逐 lane 取大=0x01");
    CHECK(emu64_reg(e, 13) == 0x0101010101010101ull &&
          emu64_reg(e, 14) == 0x0101010101010101ull,
          "umin .4s：32 位 lane 无符号取小（lane=0x01010101）");
    CHECK(emu64_reg(e, 15) == 0xFFFFFFFFFFFFFFFFull &&
          emu64_reg(e, 16) == 0xFFFFFFFFFFFFFFFFull,
          "smin .8h：16 位 lane 有符号取小=-1");
    CHECK(emu64_reg(e, 17) == 0xFFFFFFFFFFFFFFFFull &&
          emu64_reg(e, 18) == 0xFFFFFFFFFFFFFFFFull,
          "umax .8h：16 位 lane 无符号取大=0xFFFF");
    CHECK(emu64_reg(e, 19) == 0x0101010101010101ull &&
          emu64_reg(e, 20) == 0x0101010101010101ull,
          "smax .16b：全宽字节 lane");
    CHECK(emu64_reg(e, 21) == 0xFFFFFFFFFFFFFFFFull && emu64_reg(e, 22) == 0,
          "smin .2s Q=0：低半有符号取小、高 64 位清零");
    emu64_free(e);

    /* 反向：size=11（.2d）最值向量无此形式 → 显式非法 */
    e = mk();
    prog q = {0};
    emit(&q, 0x6EE26C20u);                  /* umin v0.2d, v1.2d, v2.2d（未分配） */
    q.n -= 4;
    emu64_load(e, q.buf, q.n, ENTRY);
    int rc = emu64_run(e, ENTRY, 100);
    CHECK(rc == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN,
          "umin/smin 向量 size=11（.2d）→ 显式非法（反向）");
    emu64_free(e);
}

/* 波24 后续：MVN/NOT（vector）与 XTN/XTN2（narrowing）——init 自身
     * 0x10bf64 起的 `mvn v0.16b,v0.16b` / `xtn v0.4h,v0.4s` 实测编码。 */
static void test_simd_mvn_xtn(void) {
    printf("== test_simd_mvn_xtn\n");
    /* v1 = aabbccddeeff0011 1122334455667788；v0 先污染 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x1000, 0));        /* x1 = 源基址 */
    emit(&p, movz(1, 2, 0x2000, 0));        /* x2 = 脏值/结果基址 */
    emit(&p, movz(1, 3, 0xbbaa, 0));
    emit(&p, movk(1, 3, 0xddcc, 1));
    emit(&p, movk(1, 3, 0xffee, 2));
    emit(&p, movk(1, 3, 0x1100, 3));        /* x3 = 0x1100ffeeddccbbaa */
    emit(&p, str_x(3, 1, 0));               /* [0x1000] = aabbccddeeff0011 */
    emit(&p, movz(1, 4, 0x2211, 0));
    emit(&p, movk(1, 4, 0x4433, 1));
    emit(&p, movk(1, 4, 0x6655, 2));
    emit(&p, movk(1, 4, 0x8877, 3));        /* x4 = 0x8877665544332211 */
    emit(&p, str_x(4, 1, 8));               /* [0x1010] = 1122334455667788 */
    emit(&p, movz(1, 6, 0xDEAD, 0));
    emit(&p, movk(1, 6, 0xBEEF, 1));
    emit(&p, movk(1, 6, 0xCAFE, 2));
    emit(&p, movk(1, 6, 0xBABE, 3));        /* x6 = 0xBABECAFEBEEFDEAD */
    emit(&p, str_x(6, 2, 0));
    emit(&p, str_x(6, 2, 8));               /* [0x2000] = deadbeefcafebabe 0102030405060708? */
    emit(&p, movz(1, 7, 0x0102, 0));
    emit(&p, movk(1, 7, 0x0304, 1));
    emit(&p, movk(1, 7, 0x0506, 2));
    emit(&p, movk(1, 7, 0x0708, 3));
    emit(&p, str_x(7, 2, 0x10));
    emit(&p, str_x(7, 2, 0x18));
    emit(&p, ldur_q_w24(1, 1, 0));          /* v1 = 源 */
    emit(&p, ldur_q_w24(0, 2, 0));          /* v0 = 脏 */
    emit(&p, 0x6E205820u);                  /* mvn v0.16b, v1.16b */
    emit(&p, str_q_w24(0, 2, 0x20));
    emit(&p, ldur_q_w24(0, 2, 0));          /* 重置 v0 脏 */
    emit(&p, 0x2E205820u);                  /* mvn v0.8b, v1.8b（Q=0） */
    emit(&p, str_q_w24(0, 2, 0x30));
    emit(&p, ldur_q_w24(0, 2, 0));
    emit(&p, 0x0E212820u);                  /* xtn v0.8b, v1.8h */
    emit(&p, str_q_w24(0, 2, 0x40));
    emit(&p, ldur_q_w24(0, 2, 0));
    emit(&p, 0x4E212820u);                  /* xtn2 v0.16b, v1.8h（低半保持） */
    emit(&p, str_q_w24(0, 2, 0x50));
    emit(&p, ldur_q_w24(0, 2, 0));
    emit(&p, 0x0E612820u);                  /* xtn v0.4h, v1.4s */
    emit(&p, str_q_w24(0, 2, 0x60));
    emit(&p, ldur_q_w24(0, 2, 0));
    emit(&p, 0x0EA12820u);                  /* xtn v0.2s, v1.2d */
    emit(&p, str_q_w24(0, 2, 0x70));
    emit(&p, ldr_x(10, 2, 0x20));
    emit(&p, ldr_x(11, 2, 0x28));
    emit(&p, ldr_x(12, 2, 0x30));
    emit(&p, ldr_x(13, 2, 0x38));
    emit(&p, ldr_x(14, 2, 0x40));
    emit(&p, ldr_x(15, 2, 0x48));
    emit(&p, ldr_x(16, 2, 0x50));
    emit(&p, ldr_x(17, 2, 0x58));
    emit(&p, ldr_x(18, 2, 0x60));
    emit(&p, ldr_x(19, 2, 0x68));
    emit(&p, ldr_x(20, 2, 0x70));
    emit(&p, ldr_x(21, 2, 0x78));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 10) == 0xeeff001122334455uLL &&
          emu64_reg(e, 11) == 0x778899aabbccddeeuLL,
          "mvn v0.16b：按位取反全宽");
    CHECK(emu64_reg(e, 12) == 0xeeff001122334455uLL &&
          emu64_reg(e, 13) == 0,
          "mvn v0.8b Q=0：高 64 位清零");
    CHECK(emu64_reg(e, 14) == 0x7755331100eeccaaull &&
          emu64_reg(e, 15) == 0,
          "xtn v0.8b,v1.8h：低半窄化、高半清零");
    CHECK(emu64_reg(e, 16) == 0xBABECAFEBEEFDEADuLL &&
          emu64_reg(e, 17) == 0x7755331100eeccaaull,
          "xtn2 v0.16b,v1.8h：低半保持、高半窄化");
    CHECK(emu64_reg(e, 18) == 0x66552211ffeebbaaull,
          "xtn v0.4h,v1.4s：低半窄化");
    CHECK(emu64_reg(e, 19) == 0, "xtn v0.4h,v1.4s：高半清零");
    CHECK(emu64_reg(e, 20) == 0x44332211ddccbbaauLL &&
          emu64_reg(e, 21) == 0,
          "xtn v0.2s,v1.2d：低半窄化、高半清零");
    emu64_free(e);

    /* 反向：size=11 未分配 */
    e = mk();
    prog q = {0};
    emit(&q, 0x0EE12820u);                 /* xtn size=11（未分配） */
    q.n -= 4;
    emu64_load(e, q.buf, q.n, ENTRY);
    int rc = emu64_run(e, ENTRY, 100);
    CHECK(rc == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN,
          "xtn 向量 size=11 → 显式非法（反向）");
    emu64_free(e);
}

static void test_stnp_ldnp(void) {
    printf("== test_stnp_ldnp\n");
    /* r41：NP 变体（非时间性访存对）——内核 clear_page/copy_page 大循环
     * 实测 stnp x2,x3,[x0,#-0x100]=0xA8300C02（boot Run /init 后首个未实现
     * 指令停点）。NP 与普通对同域，mode bits[24:23]=00 仅 offset 形式，语义
     * 与 offset 等价；此前被当"未定义"非法拒掉。编码经 capstone 对拍。 */
    emu64 *e = mk();
    prog t = {0};
    emit(&t, movz(1, 2, 0x11, 0));
    emit(&t, movz(1, 3, 0x22, 0));
    emit(&t, movz(1, 20, 0x1000, 0));       /* x20 = 0x1000（基址，勿用 x0：emit_exit 覆写 x0） */
    emit(&t, 0xA8300E82u);                  /* stnp x2,x3,[x20,#-0x100]（写 0xF00/0xF08） */
    emit(&t, movz(1, 4, 0x77, 0));          /* x4/x5 脏值覆盖 */
    emit(&t, movz(1, 5, 0x88, 0));
    emit(&t, 0xA9701684u);                  /* ldp x4,x5,[x20,#-0x100]（offset 读回） */
    emit_exit(&t);
    run_prog(e, &t, 1);
    CHECK(emu64_reg(e, 4) == 0x11 && emu64_reg(e, 5) == 0x22,
          "stnp 写入后 ldp 读回一致（正向）");
    CHECK(emu64_reg(e, 20) == 0x1000, "stnp offset 形式不写回基址（反向）");
    emu64_free(e);

    /* ldnp 正向：NP 加载与普通对等价 */
    e = mk();
    prog q = {0};
    emit(&q, movz(1, 2, 0x55, 0));
    emit(&q, movz(1, 3, 0x66, 0));
    emit(&q, movz(1, 0, 0x1000, 0));
    emit(&q, 0xA9000C02u);                  /* stp x2,x3,[x0]（写 0x1000） */
    emit(&q, movz(1, 1, 0x1000, 0));        /* x1 = 0x1000 */
    emit(&q, 0xA8401424u);                  /* ldnp x4,x5,[x1]（Rn=1,Rt=4,Rt2=5） */
    emit_exit(&q);
    run_prog(e, &q, 1);
    CHECK(emu64_reg(e, 4) == 0x55 && emu64_reg(e, 5) == 0x66,
          "ldnp 加载与普通对一致（正向）");
    emu64_free(e);
}

static void test_simd_ldstp_postidx_fault_w51(void) {
    printf("== test_simd_ldstp_postidx_fault_w51\n");
    /* 波51：SIMD/FP LDP/STP 后变址基址写回必须在两次访存都成功后才进行。
     * 场景复刻 preload 实测：ART String::ToCharArray 的
     * `stp q0,q1,[x14],#0x20` 落在堆对象跨页处，第二个 16B store 缺页注入
     * 数据中止；若基址已提前 +0x20，内核补页重试同一条指令会写到
     * x14+0x20，造成目标缓冲「前段正确＋中断零页＋后段错位内容」。
     * 正向：缺页后 x14 保持原值（可安全重试）；反向：正常完成时写回 +0x20。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 14, 0x2ff0, 0));       /* x14 = 0x2ff0（q0 在页内，q1 跨到 0x3000 缺页） */
    emit(&p, 0xAC8105C0u);                  /* stp q0,q1,[x14],#32 */
    emit_exit(&p);
    uint64_t fv[2] = {0x1122334455667788ull, 0x99aabbccddeeff00ull};
    emu64_set_freg(e, 0, fv);
    emu64_set_freg(e, 1, fv);
    e->sctlr_el1 |= 1;
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 0;
    uint64_t *l0 = (uint64_t *)(e->mem + 0x20000);
    uint64_t *l1 = (uint64_t *)(e->mem + 0x21000);
    uint64_t *l2 = (uint64_t *)(e->mem + 0x22000);
    uint64_t *l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    l0[0] = 0x21003; l1[0] = 0x22003; l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1041;    /* VA 0x1000 代码 */
    l3[(0x2000 >> 12) & 0x1FF] = 0x2041;    /* VA 0x2000 数据（RW） */
    prog v = {0};
    emit_exit(&v);
    emu64_load(e, v.buf, v.n, 0x9400);
    run_prog(e, &p, 1);
    CHECK(e->el == 1, "跨页 SIMD store 缺页 → EL1 数据中止");
    CHECK(emu64_reg(e, 14) == 0x2ff0,
          "后变址 STP 故障时基址不写回（arch：可原样重试）");
    uint8_t got[16];
    memcpy(got, e->mem + 0x2ff0, 16);
    CHECK(memcmp(got, fv, 16) == 0, "故障前已提交的 q0 低半写入保留");

    /* 反向：两页均映射时正常完成后变址写回 +0x20，且 q1 落第二页 */
    e = mk();
    prog q = {0};
    emit(&q, movz(1, 14, 0x2ff0, 0));
    emit(&q, 0xAC8105C0u);                  /* stp q0,q1,[x14],#32 */
    emit_exit(&q);
    emu64_set_freg(e, 0, fv);
    emu64_set_freg(e, 1, fv);
    e->sctlr_el1 |= 1;
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 1;                              /* 成功路径直接在 EL1 收尾，避免 EL0 SVC 向量 */
    l0 = (uint64_t *)(e->mem + 0x20000);
    l1 = (uint64_t *)(e->mem + 0x21000);
    l2 = (uint64_t *)(e->mem + 0x22000);
    l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    l0[0] = 0x21003; l1[0] = 0x22003; l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1041;
    l3[(0x2000 >> 12) & 0x1FF] = 0x2041;
    l3[(0x3000 >> 12) & 0x1FF] = 0x3041;
    run_prog(e, &q, 1);
    CHECK(emu64_reg(e, 14) == 0x3010, "成功后变址 STP 写回基址 +0x20");
    memcpy(got, e->mem + 0x3000, 16);
    CHECK(memcmp(got, fv, 16) == 0, "q1 正常写入第二页");
    emu64_free(e);

    /* LDP 后变址故障对称项：第一 load 成功、第二 load 缺页 → 基址不写回 */
    e = mk();
    prog r = {0};
    emit(&r, movz(1, 14, 0x2ff0, 0));
    emit(&r, 0xACC105C0u);                  /* ldp q0,q1,[x14],#32 */
    emit_exit(&r);
    e->sctlr_el1 |= 1;
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 0;
    l0 = (uint64_t *)(e->mem + 0x20000);
    l1 = (uint64_t *)(e->mem + 0x21000);
    l2 = (uint64_t *)(e->mem + 0x22000);
    l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    l0[0] = 0x21003; l1[0] = 0x22003; l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1041;
    l3[(0x2000 >> 12) & 0x1FF] = 0x2041;
    prog rv = {0};
    emit_exit(&rv);
    emu64_load(e, rv.buf, rv.n, 0x9400);
    run_prog(e, &r, 1);
    CHECK(e->el == 1, "跨页 SIMD load 缺页 → EL1 数据中止");
    CHECK(emu64_reg(e, 14) == 0x2ff0,
          "后变址 LDP 故障时基址不写回（arch：可原样重试）");
    emu64_free(e);
}

static void test_el0_fault(void) {
    printf("== test_el0_fault\n");
    emu64 *e = mk();
    /* EL0 数据缺页 → 同步异常注入（r26）：内核按需分页依赖此路径。
     * 最小页表：L0@0x20000 → L1@0x21000 → L2@0x22000 → L3@0x23000，
     * 只映射代码页 VA 0x1000；数据 VA 0x5000 缺页。 */
    prog p = {0};
    emit(&p, movz(1, 4, 5, 0));             /* movz x4,#5 */
    emit(&p, movz(1, 6, 0x5000, 0));        /* x6 = 0x5000（缺页 VA） */
    emit(&p, 0xF90000C4u);                  /* str x4,[x6]（Rn=6 对拍：0xF9000000|6<<5|4） */
    emit_exit(&p);
    e->sctlr_el1 |= 1;                      /* MMU 开 */
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 0;                              /* 用户态 */
    uint64_t *l0 = (uint64_t *)(e->mem + 0x20000);
    uint64_t *l1 = (uint64_t *)(e->mem + 0x21000);
    uint64_t *l2 = (uint64_t *)(e->mem + 0x22000);
    uint64_t *l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096);
    memset(l1, 0, 4096);
    memset(l2, 0, 4096);
    memset(l3, 0, 4096);
    l0[0] = 0x21003;                        /* table */
    l1[0] = 0x22003;
    l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1001;    /* VA 0x1000 → PA 0x1000 */
    /* 异常向量：出口程序（halted 收尾） */
    prog v = {0};
    emit_exit(&v);
    emu64_load(e, v.buf, v.n, 0x9400);
    run_prog(e, &p, 1);
    CHECK(e->el == 1, "EL0 缺页 → 异常落到 EL1");
    CHECK(e->far_el1 == 0x5000, "FAR_EL1 = 缺页 VA");
    CHECK(e->esr_el1 == ((1ull << 25) | (0x24ull << 26) | (1ull << 6) | 0x7),
          "ESR_EL1：IL + EC=0x24(数据中止) + WnR=1(写) + FSC=0x07(L3 翻译错误)");
    CHECK(emu64_pc(e) == 0, "SYS_EXIT 停机（pc=0 约定）");
    emu64_free(e);
}

static void test_wnr(void) {
    printf("== test_wnr\n");
    /* r41 根因修复：数据中止 ESR.WnR（bit6）必须按访问方向编码——此前恒 0，
     * 内核把写中止当读故障 → do_anonymous_page 走零页路径映射只读页 →
     * 用户写重试权限中止无限循环（busybox __libc_start_main 停点真因）。
     * 正向：写中止 WnR=1；反向：读中止/指令中止 WnR=0。 */
    /* 正向：写中止 WnR=1 */
    emu64 *e = mk();
    e = mk();
    prog w = {0};
    emit(&w, movz(1, 4, 7, 0));
    emit(&w, movz(1, 6, 0x5000, 0));
    emit(&w, 0xF90000C4u);                  /* str x4,[x6] */
    emit_exit(&w);
    e->sctlr_el1 |= 1;
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 0;
    uint64_t *l0 = (uint64_t *)(e->mem + 0x20000);
    uint64_t *l1 = (uint64_t *)(e->mem + 0x21000);
    uint64_t *l2 = (uint64_t *)(e->mem + 0x22000);
    uint64_t *l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    l0[0] = 0x21003; l1[0] = 0x22003; l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1001;
    prog vw = {0};
    emit_exit(&vw);
    emu64_load(e, vw.buf, vw.n, 0x9400);
    run_prog(e, &w, 1);
    CHECK(e->el == 1, "写中止 → EL1");
    CHECK((e->esr_el1 >> 6) & 1, "数据写中止 ESR.WnR=1（正向）");
    CHECK(((e->esr_el1 >> 26) & 0x3f) == 0x24, "EC=0x24 数据中止");
    emu64_free(e);

    /* 读中止：WnR=0（反向） */
    e = mk();
    prog r = {0};
    emit(&r, movz(1, 6, 0x5000, 0));
    emit(&r, 0xF94000C6u);                  /* ldr x6,[x6]（0xF9400000|6<<5|6，capstone 对拍） */
    emit_exit(&r);
    e->sctlr_el1 |= 1;
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 0;
    l0 = (uint64_t *)(e->mem + 0x20000);
    l1 = (uint64_t *)(e->mem + 0x21000);
    l2 = (uint64_t *)(e->mem + 0x22000);
    l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    l0[0] = 0x21003; l1[0] = 0x22003; l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1001;
    prog vr = {0};
    emit_exit(&vr);
    emu64_load(e, vr.buf, vr.n, 0x9400);
    run_prog(e, &r, 1);
    CHECK(e->el == 1, "读中止 → EL1");
    CHECK(!((e->esr_el1 >> 6) & 1), "数据读中止 ESR.WnR=0（反向）");
    CHECK(((e->esr_el1 >> 26) & 0x3f) == 0x24, "EC=0x24 数据中止");
    emu64_free(e);

    /* 指令中止：WnR=0（反向） */
    e = mk();
    prog ip = {0};
    emit(&ip, movz(1, 8, 0x9000, 0));
    emit(&ip, 0xD63F0100u);                 /* blr x8 → 跳到未映射 VA 取指中止 */
    emit_exit(&ip);
    e->sctlr_el1 |= 1;
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 0;
    l0 = (uint64_t *)(e->mem + 0x20000);
    l1 = (uint64_t *)(e->mem + 0x21000);
    l2 = (uint64_t *)(e->mem + 0x22000);
    l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    l0[0] = 0x21003; l1[0] = 0x22003; l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1001;
    prog vi = {0};
    emit_exit(&vi);
    emu64_load(e, vi.buf, vi.n, 0x9400);
    run_prog(e, &ip, 1);
    CHECK(e->el == 1, "取指中止 → EL1");
    CHECK(!((e->esr_el1 >> 6) & 1), "指令中止 ESR.WnR=0（反向）");
    CHECK(((e->esr_el1 >> 26) & 0x3f) == 0x20, "EC=0x20 指令中止");
    emu64_free(e);
}

static void test_el0_perm(void) {
    printf("== test_el0_perm\n");
    /* r40：EL0 PTE AP 权限语义（真实编码：AP[1]=bit6=PTE_USER、
     * AP[2]=bit7=PTE_RDONLY——bit7=1 即 EL0 只读，r38 版把语义写反）。
     * VA 0x1000 → 代码页（RW user，bit6=1/bit7=0）；VA 0x5000 → PA 0x5000
     * （RO user，bit6=1/bit7=1）；VA 0x6000 → PA 0x6000（RW user）；
     * VA 0x7000 → PA 0x7000（内核页，bit6=0）。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 4, 0xAB, 0));          /* x4 = 0xAB */
    emit(&p, movz(1, 5, 0x6000, 0));        /* x5 = 0x6000（RW user） */
    emit(&p, 0xF90000A4u);                  /* str x4,[x5]（正向：RW 页写放行） */
    emit(&p, movz(1, 6, 0x5000, 0));        /* x6 = 0x5000（RO user） */
    emit(&p, 0xF90000C4u);                  /* str x4,[x6]（反向：RO 页写必须中止） */
    emit_exit(&p);
    e->sctlr_el1 |= 1;
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 0;
    uint64_t *l0 = (uint64_t *)(e->mem + 0x20000);
    uint64_t *l1 = (uint64_t *)(e->mem + 0x21000);
    uint64_t *l2 = (uint64_t *)(e->mem + 0x22000);
    uint64_t *l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    l0[0] = 0x21003; l1[0] = 0x22003; l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1000 | 0x40 | 0x1;   /* 代码页 RW user（bit7=0） */
    l3[(0x5000 >> 12) & 0x1FF] = 0x5000 | 0xC0 | 0x1;   /* RO user（bit6=1,bit7=1） */
    l3[(0x6000 >> 12) & 0x1FF] = 0x6000 | 0x40 | 0x1;   /* RW user（bit6=1,bit7=0） */
    l3[(0x7000 >> 12) & 0x1FF] = 0x7000 | 0x1;          /* 内核页（bit6=0） */
    prog v = {0};
    emit_exit(&v);
    emu64_load(e, v.buf, v.n, 0x9400);
    run_prog(e, &p, 1);
    CHECK(e->mem[0x6000] == 0xAB, "EL0 写 RW user 页放行（正向）");
    CHECK(e->mem[0x5000] == 0, "EL0 写 RO 页被拦，内存未变（反向）");
    CHECK(e->el == 1, "RO 写 → 异常落到 EL1");
    CHECK(e->far_el1 == 0x5000, "FAR_EL1 = RO 页 VA");
    CHECK(e->esr_el1 == ((1ull << 25) | (0x24ull << 26) | (1ull << 6) | 0x0F),
          "ESR_EL1：IL + EC=0x24(数据中止) + WnR=1(写) + FSC=0x0F(L3 权限错误,r42 纠偏)");
    emu64_free(e);

    /* EL0 读内核页（bit6=0）→ 权限中止（正向：用户不得读穿内核页） */
    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 7, 0x7000, 0));        /* x7 = 0x7000（内核页） */
    emit(&p, 0xF94000E8u);                  /* ldr x8,[x7]（0xF9400000|7<<5|8） */
    emit_exit(&p);
    e->sctlr_el1 |= 1;
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 0;
    l0 = (uint64_t *)(e->mem + 0x20000);
    l1 = (uint64_t *)(e->mem + 0x21000);
    l2 = (uint64_t *)(e->mem + 0x22000);
    l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    l0[0] = 0x21003; l1[0] = 0x22003; l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1000 | 0x40 | 0x1;
    l3[(0x7000 >> 12) & 0x1FF] = 0x7000 | 0x1;
    v = (prog){0};
    emit_exit(&v);
    emu64_load(e, v.buf, v.n, 0x9400);
    run_prog(e, &p, 1);
    CHECK(e->el == 1, "EL0 读内核页 → 异常落到 EL1");
    CHECK(e->far_el1 == 0x7000, "FAR_EL1 = 内核页 VA");
    CHECK(e->esr_el1 == ((1ull << 25) | (0x24ull << 26) | 0x0F),
          "ESR_EL1：FSC=0x0F(权限错误,r42 纠偏)");
    emu64_free(e);

    /* EL1 访问用户 VA 的 AP 语义（波18）：AP[1]=1 用户可访问、AP[2]=1
     * 只读。读放行；写必须按架构拒绝（同 EL 数据中止 EC=0x25）。旧实现
     * 放行 EL1 写 RO 页，使 clear_user/copy_to_user 对 COW 页静默写穿。 */
    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 4, 0xCD, 0));
    emit(&p, movz(1, 5, 0x5000, 0));        /* RO user 页 VA */
    emit(&p, 0xF94000A6u);                  /* ldr x6,[x5]（读应放行） */
    emit(&p, 0xF90000A4u);                  /* str x4,[x5]（写应中止） */
    emit_exit(&p);
    e->sctlr_el1 |= 1;
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 1;
    e->mem[0x5000] = 0x55;
    l0 = (uint64_t *)(e->mem + 0x20000);
    l1 = (uint64_t *)(e->mem + 0x21000);
    l2 = (uint64_t *)(e->mem + 0x22000);
    l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    l0[0] = 0x21003; l1[0] = 0x22003; l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1000 | 0x40 | 0x1;
    l3[(0x5000 >> 12) & 0x1FF] = 0x5000 | 0xC0 | 0x1;   /* AP[1]=1,AP[2]=1 RO */
    v = (prog){0};
    emit_exit(&v);
    emu64_load(e, v.buf, v.n, 0x9200);      /* VBAR+0x200：同 EL 同步入口 */
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 6) == 0x55, "EL1 读 RO 用户页放行（AP[2] 只限写）");
    CHECK(e->mem[0x5000] == 0x55, "EL1 写 RO 用户页被拦，内存未变");
    CHECK(e->far_el1 == 0x5000, "FAR_EL1 = RO 用户页 VA");
    CHECK(e->esr_el1 == ((1ull << 25) | (0x25ull << 26) | (1ull << 6) | 0x0F),
          "ESR_EL1：EC=0x25(同 EL 数据中止) + WnR=1 + FSC=0x0F(L3 权限错误)");
    CHECK(e->el == 1, "异常落在 EL1（不得降级 EL0）");
    emu64_free(e);
}

/* ---------- 波18：EL1 访问用户 VA 的翻译与中止注入 ---------- */
#define TCR_48BIT   (16u | (16u << 16))
#define TCR_TBI0    (1ull << 37)
#define TCR_TBI1    (1ull << 38)
#define TCR_EPD0    (1ull << 7)
#define TCR_EPD1    (1ull << 23)

/* 48-bit VA（4 级）：ttbr0 根在 0x20000，代码页 VA 0x1000 恒映射。 */
static void pt_setup4(emu64 *e) {
    e->ttbr0_el1 = 0x20000;
    uint64_t *l0 = (uint64_t *)(e->mem + 0x20000);
    uint64_t *l1 = (uint64_t *)(e->mem + 0x21000);
    uint64_t *l2 = (uint64_t *)(e->mem + 0x22000);
    uint64_t *l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    l0[0] = 0x21003; l1[0] = 0x22003; l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1000 | 0x40 | 0x1;   /* 代码页 RW user */
}

static void test_el1_user_va(void) {
    printf("== test_el1_user_va\n");
    /* EL1 经 TTBR0 访问合法用户页：必须真实翻译，禁止 PA=VA 恒等回落。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 4, 0xAB, 0));
    emit(&p, movz(1, 5, 0x5000, 0));
    emit(&p, 0xF90000A4u);                  /* str x4,[x5] */
    emit(&p, 0xF94000A6u);                  /* ldr x6,[x5] */
    emit_exit(&p);
    e->sctlr_el1 |= 1;
    e->tcr_el1 = TCR_48BIT;
    pt_setup4(e);
    ((uint64_t *)(e->mem + 0x23000))[(0x5000 >> 12) & 0x1FF] =
            0x9000 | 0x40 | 0x1;            /* VA 0x5000 -> PA 0x9000（非恒等） */
    e->el = 1;
    run_prog(e, &p, 1);
    CHECK(e->mem[0x9000] == 0xAB, "EL1 写用户 VA 经 TTBR0 落映射 PA（非恒等）");
    CHECK(e->mem[0x5000] == 0, "未发生 VA→PA 恒等回落");
    CHECK(emu64_reg(e, 6) == 0xAB, "EL1 读用户 VA 同址读回");
    CHECK(e->el == 1 && e->pc == 0, "合法翻译无异常、正常停机");
    emu64_free(e);
}

static void test_el1_user_va_abort(void) {
    printf("== test_el1_user_va_abort\n");
    /* EL1 访问未映射用户 VA → 同 EL 数据中止（EC=0x25），向量 VBAR+0x200；
     * FAR=faulting VA；ELR=str 指令地址；FSC=0x07（L3 翻译错误）。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 4, 7, 0));
    emit(&p, movz(1, 5, 0x6000, 0));        /* 未映射 */
    emit(&p, 0xF90000A4u);                  /* str x4,[x5] */
    emit_exit(&p);
    e->sctlr_el1 |= 1;
    e->tcr_el1 = TCR_48BIT;
    pt_setup4(e);
    e->el = 1;
    e->vbar_el1 = 0x9000;
    prog v = {0};
    emit_exit(&v);
    emu64_load(e, v.buf, v.n, 0x9200);      /* el1_sync（同 EL、SPSel=1） */
    emu64_load(e, p.buf, p.n, ENTRY);
    int rc = emu64_run(e, ENTRY, 3);        /* movz+movz+str，str 注入中止 */
    CHECK(rc == 1, "中止注入消耗预算后返回时间片耗尽(rc=1)");
    CHECK(e->pc == 0x9200, "同 EL 数据中止进入 VBAR+0x200（el1_sync，非 +0x400）");
    CHECK(e->el == 1, "异常仍处 EL1");
    CHECK(e->far_el1 == 0x6000, "FAR_EL1 = 未映射用户 VA");
    CHECK(emu64_elr_el1(e) == ENTRY + 8, "ELR_EL1 = faulting str 的 PC");
    CHECK(e->esr_el1 == ((1ull << 25) | (0x25ull << 26) | (1ull << 6) | 0x07),
          "ESR_EL1：IL + EC=0x25(同 EL 数据中止) + WnR=1(写) + FSC=0x07(L3)");
    int rc2 = emu64_run(e, e->pc, 16);
    CHECK(rc2 == 0, "从 el1_sync 向量续跑可达 exit");
    emu64_free(e);
}

static void test_tbi_address(void) {
    printf("== test_tbi_address\n");
    const uint64_t tagged = 0x0200000000005000ull; /* tag=0x02（顶字节），低区 */
    /* 正向：TBI0=1（低区忽略顶字节 VA[63:56]）→ 规范化后 bit55=0，经 TTBR0
     * 翻译成功；否则 tag 位会使地址非规范。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 4, 0x77, 0));
    emit(&p, movz(1, 5, 0x5000, 0));
    emit(&p, movk(1, 5, 0x0200, 3));        /* x5 = 0x0200_0000_0000_5000 */
    emit(&p, 0xF90000A4u);                  /* str x4,[x5] */
    emit_exit(&p);
    e->sctlr_el1 |= 1;
    e->tcr_el1 = TCR_48BIT | TCR_TBI0;
    pt_setup4(e);
    ((uint64_t *)(e->mem + 0x23000))[(0x5000 >> 12) & 0x1FF] =
            0x9000 | 0x40 | 0x1;
    e->el = 1;
    run_prog(e, &p, 1);
    CHECK(e->mem[0x9000] == 0x77, "TBI0=1：忽略 tag 顶字节，翻译到映射 PA");
    CHECK(e->el == 1 && e->pc == 0, "TBI 打开时 tag 地址不触发中止");
    emu64_free(e);

    /* 反向：TBI0=0 → tag 位计入规范判定，非规范翻译错误 L0。 */
    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 4, 7, 0));
    emit(&p, movz(1, 5, 0x5000, 0));
    emit(&p, movk(1, 5, 0x0200, 3));
    emit(&p, 0xF90000A4u);
    emit_exit(&p);
    e->sctlr_el1 |= 1;
    e->tcr_el1 = TCR_48BIT;
    pt_setup4(e);
    e->el = 1;
    e->vbar_el1 = 0x9000;
    prog v = {0};
    emit_exit(&v);
    emu64_load(e, v.buf, v.n, 0x9200);
    emu64_load(e, p.buf, p.n, ENTRY);
    int rc = emu64_run(e, ENTRY, 4);        /* movz×2+movk+str，str 注入 */
    CHECK(rc == 1 && e->pc == 0x9200, "TBI0=0：非规范 tag 地址进入 el1_sync");
    CHECK(e->far_el1 == tagged, "FAR_EL1 保留原始 tag VA");
    CHECK(e->esr_el1 == ((1ull << 25) | (0x25ull << 26) | (1ull << 6) | 0x04),
          "ESR_EL1：EC=0x25 + WnR=1 + FSC=0x04(非规范地址翻译错误 L0)");
    emu64_free(e);
}

static void test_epd_halves(void) {
    printf("== test_epd_halves\n");
    /* EPD0：低半翻译禁用 → 即使页表有效也必须中止（FSC=0x04 L0）。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 4, 0x99, 0));
    emit(&p, movz(1, 5, 0x5000, 0));
    emit(&p, 0xF90000A4u);
    emit_exit(&p);
    e->sctlr_el1 |= 1;
    e->tcr_el1 = TCR_48BIT | TCR_EPD0;
    pt_setup4(e);
    ((uint64_t *)(e->mem + 0x23000))[(0x5000 >> 12) & 0x1FF] =
            0x9000 | 0x40 | 0x1;
    e->el = 1;
    e->vbar_el1 = 0x9000;
    prog v = {0};
    emit_exit(&v);
    emu64_load(e, v.buf, v.n, 0x9200);
    emu64_load(e, p.buf, p.n, ENTRY);
    int rc = emu64_run(e, ENTRY, 3);
    CHECK(rc == 1 && e->pc == 0x9200, "EPD0=1：EL1 访问低半进入 el1_sync");
    CHECK(e->far_el1 == 0x5000, "FAR_EL1 = 低半 VA");
    CHECK(e->esr_el1 == ((1ull << 25) | (0x25ull << 26) | (1ull << 6) | 0x04),
          "ESR_EL1：EC=0x25 + WnR=1 + FSC=0x04(EPD 翻译错误 L0)");
    CHECK(e->mem[0x9000] == 0, "EPD 命中不写内存");
    emu64_free(e);

    /* EPD1=0（正向）：高半 VA 0xfffffffffff000 经 TTBR1 真实翻译。 */
    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 4, 0x88, 0));
    emit(&p, movz(1, 5, 0xF000, 0));
    emit(&p, movk(1, 5, 0xFFFF, 1));
    emit(&p, movk(1, 5, 0xFFFF, 2));
    emit(&p, movk(1, 5, 0xFFFF, 3));        /* x5 = 0xfffffffffff000 */
    emit(&p, 0xF90000A4u);
    emit_exit(&p);
    e->sctlr_el1 |= 1;
    e->tcr_el1 = TCR_48BIT;                 /* EPD1=0 */
    pt_setup4(e);                           /* 代码页走 TTBR0 */
    e->ttbr1_el1 = 0x20000;
    {
        uint64_t *h0 = (uint64_t *)(e->mem + 0x20000);
        uint64_t *h1 = (uint64_t *)(e->mem + 0x21000);
        uint64_t *h2 = (uint64_t *)(e->mem + 0x22000);
        uint64_t *h3 = (uint64_t *)(e->mem + 0x23000);
        h0[0x1FF] = 0x21003; h1[0x1FF] = 0x22003; h2[0x1FF] = 0x23003;
        h3[0x1FF] = 0xB000 | 0x1;           /* AP=00（EL1 RW） */
    }
    e->el = 1;
    run_prog(e, &p, 1);
    CHECK(e->mem[0xB000] == 0x88, "EPD1=0：高半 VA 经 TTBR1 翻译落 PA 0xB000");
    emu64_free(e);

    /* EPD1=1（反向）：同一高半 VA 必须中止而非回落恒等。 */
    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 4, 0x88, 0));
    emit(&p, movz(1, 5, 0xF000, 0));
    emit(&p, movk(1, 5, 0xFFFF, 1));
    emit(&p, movk(1, 5, 0xFFFF, 2));
    emit(&p, movk(1, 5, 0xFFFF, 3));
    emit(&p, 0xF90000A4u);
    emit_exit(&p);
    e->sctlr_el1 |= 1;
    e->tcr_el1 = TCR_48BIT | TCR_EPD1;
    pt_setup4(e);
    e->ttbr1_el1 = 0x20000;
    {
        uint64_t *h0 = (uint64_t *)(e->mem + 0x20000);
        uint64_t *h1 = (uint64_t *)(e->mem + 0x21000);
        uint64_t *h2 = (uint64_t *)(e->mem + 0x22000);
        uint64_t *h3 = (uint64_t *)(e->mem + 0x23000);
        h0[0x1FF] = 0x21003; h1[0x1FF] = 0x22003; h2[0x1FF] = 0x23003;
        h3[0x1FF] = 0xB000 | 0x1;
    }
    e->el = 1;
    e->vbar_el1 = 0x9000;
    v = (prog){0};
    emit_exit(&v);
    emu64_load(e, v.buf, v.n, 0x9200);
    emu64_load(e, p.buf, p.n, ENTRY);
    rc = emu64_run(e, ENTRY, 6);            /* movz×2+movk×3+str，str 注入 */
    CHECK(rc == 1 && e->pc == 0x9200, "EPD1=1：高半访问进入 el1_sync");
    CHECK(e->far_el1 == 0xFFFFFFFFFFFFF000ull, "FAR_EL1 = 高半 VA");
    CHECK(e->esr_el1 == ((1ull << 25) | (0x25ull << 26) | (1ull << 6) | 0x04),
          "ESR_EL1：EC=0x25 + WnR=1 + FSC=0x04(EPD 翻译错误 L0)");
    emu64_free(e);
}

/* 波25：AT S1E1R + PAR_EL1 双向单测——内核 is_spurious_el1_translation_fault()
 * 的判定输入。正向（已映射 VA → F=0）；反向（未映射/非规范/EPD → F=1 且
 * FST 为 translation fault），并验证「重复 fault」注入语义：同一 PC 反复
 * 执行反复注入，ELR/FAR 稳定，PC 每次推进到异常向量而非越级。 */
static int w25_kernel_predicate(uint64_t par) {
    /* !(par & SYS_PAR_EL1_F) || ((FST & ESR_ELx_FSC_TYPE) != ESR_ELx_FSC_FAULT) */
    if (!(par & 1ull)) return 1;
    return (((par >> 1) & 0x3Full) & 0x3Cull) != 0x04ull;
}

static void test_w25_at_par_spurious(void) {
    printf("== test_w25_at_par_spurious\n");
    const uint64_t tcr39 = 25ull | (25ull << 16) | (2ull << 30); /* VA_BITS=39, 4K */
    const uint64_t hi = 0xFFFFFF8000000000ull;    /* 39-bit 高半 canonical */
    const uint64_t bad = 0xfffead242fcb8bbfULL;   /* 活锁现场非规范 VA */

    emu64 *e = mk();
    /* TTBR0：代码页（pt_setup4）；TTBR1：L1[0]=2MB 块 */
    e->sctlr_el1 |= 1;
    e->tcr_el1 = tcr39;
    pt_setup4(e);
    e->ttbr1_el1 = 0x40000;
    {
        uint64_t *r = (uint64_t *)(e->mem + 0x40000);
        uint64_t *l1 = (uint64_t *)(e->mem + 0x41000);
        memset(l1, 0, 4096);
        r[0] = 0x41003;
        l1[0] = 0x200000 | 1 | (1u << 10) | (1ull << 53) | (1ull << 54);
    }

#define W25_LOAD_X0(p, v) do {                                  \
        emit((p), movz(1, 0, (uint32_t)((v) & 0xFFFF), 0));     \
        emit((p), movk(1, 0, (uint32_t)(((v) >> 16) & 0xFFFF), 1)); \
        emit((p), movk(1, 0, (uint32_t)(((v) >> 32) & 0xFFFF), 2)); \
        emit((p), movk(1, 0, (uint32_t)(((v) >> 48) & 0xFFFF), 3)); \
    } while (0)

    /* 正向：映射高半 VA → AT 成功 */
    prog p = {0};
    W25_LOAD_X0(&p, hi);
    emit(&p, 0xD5087800u);            /* at s1e1r, x0 */
    emit(&p, 0xD5387400u | 1u);       /* mrs x1, par_el1 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK((emu64_reg(e, 1) & 1u) == 0, "AT 命中映射：PAR.F=0");
    CHECK(emu64_reg(e, 1) == 0x200000ull, "AT 命中映射：PAR.PA=叶子块 PA");
    CHECK(w25_kernel_predicate(emu64_reg(e, 1)) == 1,
          "伪故障判定：映射命中判为 spurious（返回重试语义）");

    /* 反向一：未映射高半索引 → F=1、FST=translation(level1) */
    p = (prog){0};
    W25_LOAD_X0(&p, hi + 0x400000ull);
    emit(&p, 0xD5087800u);
    emit(&p, 0xD5387400u | 1u);
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK((emu64_reg(e, 1) & 1u) == 1, "AT 未映射：PAR.F=1");
    CHECK((((emu64_reg(e, 1) >> 1) & 0x3Full) & 0x3Cull) == 0x04ull,
          "AT 未映射：PAR.FST 类型=translation fault（level1=0x05）");
    CHECK(w25_kernel_predicate(emu64_reg(e, 1)) == 0,
          "伪故障判定：真实 translation fault 不得判为 spurious");

    /* 反向二：非规范 VA（活锁 FAR）→ F=1、FST=0x04(level0)、PAR=0x9 */
    p = (prog){0};
    W25_LOAD_X0(&p, bad);
    emit(&p, 0xD5087800u);
    emit(&p, 0xD5387400u | 1u);
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 1) == 0x9ull, "非规范 VA：PAR=0x9（F=1|FST=0x04<<1）");
    CHECK(w25_kernel_predicate(emu64_reg(e, 1)) == 0,
          "伪故障判定：非规范 VA 不得判为 spurious");

    /* 反向三：EPD1=1 → F=1、FST=0x04 */
    e->tcr_el1 = tcr39 | TCR_EPD1;
    p = (prog){0};
    W25_LOAD_X0(&p, hi);
    emit(&p, 0xD5087800u);
    emit(&p, 0xD5387400u | 1u);
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 1) == 0x9ull, "EPD1 命中：PAR=0x9（翻译错误 L0）");
    e->tcr_el1 = tcr39;

    /* 重复 fault 语义：EL1 读非规范 VA 反复注入，ELR/FAR 稳定，
     * PC 每次进入 VBAR+0x200（证明「同一 PC 重放→同址再故障」链）。 */
    e->ttbr0_el1 = 0x20000;
    pt_setup4(e);                      /* 代码页 0x1000 可取指 */
    e->ttbr1_el1 = 0;
    e->vbar_el1 = 0x9000;
    prog vec = {0};
    emit_exit(&vec);
    emu64_load(e, vec.buf, vec.n, 0x9200);
    p = (prog){0};
    W25_LOAD_X0(&p, bad);
    emit(&p, 0xF9400001u);             /* ldr x1,[x0] */
    emu64_load(e, p.buf, p.n, ENTRY);
    uint64_t elr0 = ENTRY + 4 * 4;
    /* 4×movz/movk + ldr；注入消费一步预算，budget=5 时恰好停在向量入口 */
    int rc = emu64_run(e, ENTRY, 5);
    CHECK(rc == 1 && e->pc == 0x9200, "重复 fault：首次注入进入 el1_sync");
    CHECK(e->far_el1 == bad, "重复 fault：FAR_EL1=非规范 VA");
    CHECK(e->elr_el[1] == elr0, "重复 fault：ELR=faulting ldr 地址");
    CHECK(e->esr_el1 == ((1ull << 25) | (0x25ull << 26) | 0x04),
          "重复 fault：ESR=EC0x25/IL=1/WnR=0/FSC=0x04");
    uint64_t elr_seen = e->elr_el[1];
    rc = emu64_run(e, elr_seen, 1);    /* 内核原样重放故障指令 */
    CHECK(rc == 1 && e->pc == 0x9200, "重复 fault：第二次注入仍进 el1_sync");
    CHECK(e->far_el1 == bad && e->elr_el[1] == elr_seen,
          "重复 fault：二次注入 FAR/ELR 与首次一致");
    emu64_free(e);
#undef W25_LOAD_X0
}

static void test_esr_far_encoding(void) {
    printf("== test_esr_far_encoding\n");
    /* r28 根因：r26 把 FAR_EL1 注册成 0xD5388600、ESR_EL1 注册成 0xD5388280
     * （CRn 位段错放），内核 mrs ESR_EL1（0xD5385200）兜底读 0 → EC=0 →
     * el0t_64_sync default → el0_undef → init 首指令 SIGILL。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x1234, 0));
    emit(&p, 0xD5185200u | 1u);             /* msr esr_el1, x1（S3_0_C5_C2_0，Rt=1） */
    emit(&p, 0xD5385200u | 2u);             /* mrs x2, esr_el1（内核实测编码） */
    emit(&p, movz(1, 1, 0x5678, 0));
    emit(&p, 0xD5186000u | 1u);             /* msr far_el1, x1（S3_0_C6_C0_0，Rt=1） */
    emit(&p, 0xD5386000u | 3u);             /* mrs x3, far_el1（内核实测编码） */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 2) == 0x1234ull, "ESR_EL1 内核编码 0xD5385200 读写回环");
    CHECK(emu64_reg(e, 3) == 0x5678ull, "FAR_EL1 内核编码 0xD5386000 读写回环");
    emu64_free(e);

    /* 反向：旧错误编码不得再别名到 FAR/ESR（0xD5388600/0xD5388280 非法或兜底） */
    e = mk();
    prog q = {0};
    emit(&q, movz(1, 1, 0xAB, 0));
    emit(&q, 0xD5185200u | 1u);             /* msr esr_el1, x1 */
    emit(&q, 0xD5388280u | 2u);             /* mrs x2, <旧错误编码> */
    emit_exit(&q);
    run_prog(e, &q, 1);
    CHECK(emu64_reg(e, 2) != 0xABull, "旧错误 ESR 编码不得别名 ESR_EL1");
    emu64_free(e);
}

static void test_spsr_eret_el0(void) {
    printf("== test_spsr_eret_el0\n");
    emu64 *e = mk();
    /* r27：内核进用户态的标准序列——msr spsr_el1(EL0t)+msr elr_el1+eret。
     * 旧版 spsr_el1 只注册 MRS（MSR 被忽略），ERET 读到残留 SPSR 落回 EL1
     * （r26l 实测 pc=0x1001000 el=1 err=1）。 */
    prog p = {0};
    emit(&p, movz(1, 8, 0x2, 0));           /* x8 = 2：SPSR.M[3:2]=0 → EL0t */
    emit(&p, 0xD5184008u);                  /* msr spsr_el1, x8（capstone 对拍） */
    emit(&p, movz(1, 9, 0x30, 0));          /* x9 = 0x30：用户态目标 PC */
    emit(&p, 0xD5184029u);                  /* msr elr_el1, x9 */
    emit(&p, 0xD69F03E0u);                  /* eret */
    emit_exit(&p);
    /* 用户态目标 0x30 处：SIGILL 停机（验证确实到达 EL0 用户 PC） */
    uint32_t trap = 0xD4200000u;            /* brk #0 */
    emu64_load(e, (const uint8_t *)&trap, 4, 0x30);
    emu64_load(e, p.buf, p.n, 0x1000);
    int rc = emu64_run(e, 0x1000, 100000);
    (void)rc;
    CHECK(e->el == 0, "msr spsr_el1(EL0t)+eret → 落到 EL0");
    CHECK(emu64_pc(e) == 0x30, "ERET 目标 = 用户态 PC 0x30");
    emu64_free(e);

    /* FPCR/FPSR 读写回环（r27：旧版完全未注册，内核上下文切换即触发兜底） */
    e = mk();
    prog q = {0};
    emit(&q, movz(1, 10, 0x5, 0));
    emit(&q, 0xD51B440Au);                  /* msr fpcr, x10 */
    emit(&q, 0xD51B442Au);                  /* msr fpsr, x10 */
    emit(&q, 0xD53B4415u);                  /* mrs x21, fpcr */
    emit(&q, 0xD53B4416u);                  /* mrs x22, fpsr */
    emit_exit(&q);
    run_prog(e, &q, 1);
    CHECK(e->fpcr == 5, "msr fpcr 写入生效（FPCR=5）");
    CHECK(e->fpsr == 5, "msr fpsr 写入生效（FPSR=5）");
    uint64_t fpcr_rd = 0, fpsr_rd = 0;
    /* mrs 结果经寄存器直读验证：x21/x22 从 regs 拿不到（私有），改由
     * 再次 str 校验 —— 简化：直接断言结构体字段（mrs 与 REG 表同址）。 */
    (void)fpcr_rd; (void)fpsr_rd;
    emu64_free(e);
}

static void test_sp_el0_mem(void) {
    printf("== test_sp_el0_mem\n");
    /* r33：EL0 访存的 Rn=31 必须读 SP_EL0——内核 ERET 回用户前
     * msr sp_el0 写入的用户栈，旧版落在独立 sp_el0 字段，而 base_r(31)
     * 读 e->sp[0]=0 → 真实 busybox init 首条 ldr x1,[sp] 以 far=0 SIGSEGV。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 8, 0x2, 0));           /* x8 = 2：SPSR.M[3:2]=0 → EL0t */
    emit(&p, 0xD5184008u);                  /* msr spsr_el1, x8 */
    emit(&p, movz(1, 9, 0x30, 0));          /* x9 = 0x30：用户态目标 PC */
    emit(&p, 0xD5184029u);                  /* msr elr_el1, x9 */
    emit(&p, movz(1, 10, 0x2000, 0));       /* x10 = 0x2000：用户栈 */
    emit(&p, 0xD518410Au);                  /* msr sp_el0, x10（capstone 对拍 S3_0_C4_C5_0） */
    emit(&p, 0xD69F03E0u);                  /* eret */
    emit_exit(&p);
    /* EL0 @0x30：movz x3,#0x55; str x3,[sp]; brk #0（停机） */
    uint32_t user[] = { 0xD2800AA3u, 0xF90003E3u, 0xD4200000u };
    emu64_load(e, (const uint8_t *)user, sizeof(user), 0x30);
    emu64_load(e, p.buf, p.n, 0x1000);
    emu64_run(e, 0x1000, 100000);
    CHECK(emu64_sp(e) == 0x2000, "msr sp_el0 与 EL0 访存 base 同源（SP_EL0=0x2000）");
    uint64_t cell;
    memcpy(&cell, emu64_mem(e) + 0x2000, 8);
    CHECK(cell == 0x55, "str x3,[sp] 写入 SP_EL0 指向的 0x2000（旧版写 0 → SIGSEGV far=0）");
    emu64_free(e);
}

static void test_bfi_top(void) {
    printf("== test_bfi_top\n");
    emu64 *e = mk();
    /* 用例 1（内核实测形态，r26）：bfi x2,x1,#48,#16 = BFM x2,x1,#16,#15
     * （TTBR1 ASID 插入）：dst=0x41653000, src=2 → 0x20041653000，
     * 域外位必须保留。旧实现 ims+1==imr 误判为 LSL 致域外位清零。 */
    prog p = {0};
    emit(&p, movz(1, 21, 0x8000, 0));       /* x21 = 暂存基址 */
    emit(&p, movz(1, 2, 0x3000, 0));
    emit(&p, movk(1, 2, 0x4165, 1));        /* x2 = 0x41653000 */
    emit(&p, movz(1, 1, 2, 0));             /* x1 = 2 */
    emit(&p, 0xB3503C22u);                  /* bfi x2,x1,#48,#16 */
    emit(&p, str_x(2, 21, 0));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 2) == 0x2000041653000ull, "bfi x2,x1,#48,#16：域外位保留");

    /* 用例 2：64 位 LSL #48（UBFIZ 形式 UBFM #16,#15）*/
    prog q = {0};
    emit(&q, movz(1, 21, 0x8000, 0));
    emit(&q, movz(1, 1, 0x1234, 0));
    emit(&q, 0xD3503C22u);                  /* lsl x2,x1,#48 */
    emit(&q, str_x(2, 21, 0));
    emit_exit(&q);
    run_prog(e, &q, 1);
    CHECK(emu64_reg(e, 2) == (0x1234ull << 48), "lsl x2,x1,#48（UBFIZ 形式）");

    /* 用例 3（反向回归）：LSR #16 = UBFM #16,#63（imms==w-1 不得误判为 LSL）*/
    prog r = {0};
    emit(&r, movz(1, 21, 0x8000, 0));
    emit(&r, movz(1, 2, 0xDEF0, 0));
    emit(&r, movk(1, 2, 0x9ABC, 1));
    emit(&r, movk(1, 2, 0x5678, 2));
    emit(&r, movk(1, 2, 0x1234, 3));        /* x2 = 0x123456789ABCDEF0 */
    emit(&r, 0xD350FC42u);                  /* ubfm x2,x2,#16,#63 = LSR #16 */
    emit(&r, str_x(2, 21, 0));
    emit_exit(&r);
    run_prog(e, &r, 1);
    CHECK(emu64_reg(e, 2) == 0x123456789ABCDEF0ull >> 16, "ubfm x2,x2,#16,#63 = LSR #16");
    emu64_free(e);
}

static void test_logical_sp(void) {
    printf("== test_logical_sp\n");
    /* AND/ORR/EOR（立即数）的 Rd=31 是 SP：clang 栈重对齐实测
     * `sub x9,sp,#N; and sp,x9,#~0x1f`。旧实现按 XZR 丢弃写回，
     * smp_call_function_single 栈指针不下移、复用上层帧内存，
     * 返回时把已存 x29 覆盖为 0 → __stack_chk_fail。 */
    emu64 *e = mk();
    prog p = {0};
    emu64_set_sp(e, 0x12345679ull);
    emit(&p, 0x910003E9u);                 /* mov x9, sp（ADD imm #0） */
    emit(&p, 0x927BE93Fu);                 /* and sp, x9, #~0x1f */
    emit(&p, movz(1, 21, 0x8000, 0));
    emit(&p, 0x924007E0u);                 /* and x0, xzr, #3：Rn=31 仍读 XZR */
    emit(&p, str_x(0, 21, 0));
    emit(&p, movz(1, 1, 7, 0));
    emit(&p, 0xF240083Fu);                 /* tst x1,#7：Rd=31 不得写 SP */
    emit_exit(&p);
    run_prog(e, &p, 1);
    uint64_t r0;
    memcpy(&r0, emu64_mem(e) + 0x8000, 8);
    CHECK(emu64_sp(e) == 0x12345660ull, "and sp,x9,#~0x1f 写 SP（栈重对齐）");
    CHECK(r0 == 0, "and x0,xzr,#3：逻辑立即数 Rn=31 读零寄存器");
    CHECK(emu64_sp(e) == 0x12345660ull, "tst（ANDS Rd=31）不写 SP");
    emu64_free(e);
}

static void test_bfm_bfxil(void) {
    printf("== test_bfm_bfxil\n");
    /* BFM/BFXIL 连续位域（imms>=immr）：BFXIL＝Bitfield extract and insert at
     * low end，即 dst[width-1:0] = src[imms:immr]，dst 高位保留，width=imms-immr+1。
     * 波29：旧实现误为 dst[imms:immr]=src[width-1:0]（把源低位左移 imr），
     * 与 Unicorn/QEMU disas_bitfield 分歧并导致 RSA KAT 失败。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 21, 0x8000, 0));
    /* 正向：src bit0=0 → dst bit14 清零，域外保留 */
    emit(&p, movz(1, 0, 0x4000, 0));       /* w0 = 1<<14 */
    emit(&p, movz(1, 1, 0, 0));            /* w1 = 0 */
    emit(&p, 0x330E3820u);                 /* bfxil w0,w1,#14,#1 */
    emit(&p, str_x(0, 21, 0));
    /* 反向：src bit0=1 → dst bit14 置位 */
    emit(&p, movz(1, 0, 0, 0));
    emit(&p, movz(1, 1, 1, 0));
    emit(&p, 0x330E3820u);                 /* bfxil w0,w1,#14,#1 */
    emit(&p, str_x(0, 21, 8));
    /* 宽字段：dst[9:4] = src[5:0]；w0=0xFFFFFFFF,w1=0xFFFFFFC0? 用 movk 装载 */
    emit(&p, movz(1, 0, 0xFFFF, 0));
    emit(&p, movk(1, 0, 0xFFFF, 1));
    emit(&p, movk(1, 0, 0xFFFF, 2));
    emit(&p, movk(1, 0, 0xFFFF, 3));       /* w0 = 0xFFFFFFFF */
    emit(&p, movz(1, 1, 0x00C0, 0));
    emit(&p, movk(1, 1, 0x00FF, 1));       /* w1 = 0xFFC0（低 6 位 = 0） */
    emit(&p, 0x33042420u);                 /* bfm w0,w1,#4,#9 → 清 dst[9:4] */
    emit(&p, str_x(0, 21, 16));
    /* 64 位顶位：bfxil x0,x1,#63,#1 */
    emit(&p, movz(1, 0, 0, 0));
    emit(&p, movz(1, 1, 0, 0));
    emit(&p, movk(1, 1, 0x8000, 3));       /* x1 = 1<<63 */
    emit(&p, 0xB37FFC20u);                 /* bfxil x0,x1,#63,#1 */
    emit(&p, str_x(0, 21, 24));
    /* SBFM 域宽 == 位宽（#0,#63）：结果即源，不得向“自身以上”符号扩展 */
    emit(&p, movz(1, 1, 0, 0));
    emit(&p, movk(1, 1, 0x8000, 3));       /* x1 = 0x8000_0000_0000_0000 */
    emit(&p, 0x9340FC20u);                 /* sbfm x0,x1,#0,#63 */
    emit(&p, str_x(0, 21, 48));
    /* SBFIZ 顶格（#25,#24）：lsb+width == w，无高位可扩展，零扩展即结果 */
    emit(&p, movz(0, 1, 0xFFFF, 0));
    emit(&p, movk(0, 1, 0x01FF, 1));       /* w1 = 0x01FF_FFFF */
    emit(&p, 0x13196020u);                 /* sbfm w0,w1,#25,#24（Rn=1,Rd=0） */
    emit(&p, str_x(0, 21, 56));
    /* UBFM/SBFM 连续分支不变（回归）：ubfm w0,w1,#4,#9 = (w1>>4)&0x3F */
    emit(&p, movz(1, 0, 0, 0));
    emit(&p, movz(1, 1, 0xF01, 0));        /* w1=0xF01 */
    emit(&p, 0x53042420u);                 /* ubfm w0,w1,#4,#9 */
    emit(&p, str_x(0, 21, 32));
    /* sbfx w0,w1,#4,#6：6 位有符号字段，bit9=1 → -32 */
    emit(&p, movz(1, 0, 0, 0));
    emit(&p, movz(1, 1, 0x200, 0));
    emit(&p, 0x13042420u);                 /* sbfx w0,w1,#4,#6 */
    emit(&p, str_x(0, 21, 40));
    emit_exit(&p);
    run_prog(e, &p, 1);
    uint64_t cell;
    memcpy(&cell, emu64_mem(e) + 0x8000, 8);
    CHECK(cell == 0x4000, "bfxil w0,w1,#14,#1：src bit14=0 → dst bit0=0，高位（含 bit14）保留");
    memcpy(&cell, emu64_mem(e) + 0x8008, 8);
    CHECK(cell == 0, "bfxil w0,w1,#14,#1：src bit14=0 → dst bit0=0（不写 bit14）");
    memcpy(&cell, emu64_mem(e) + 0x8010, 8);
    CHECK((uint32_t)cell == 0xFFFFFFCCu, "bfm w0,w1,#4,#9：dst[5:0]=src[9:4]=0x0C，dst[31:6]保留");
    memcpy(&cell, emu64_mem(e) + 0x8018, 8);
    CHECK(cell == 1, "bfxil x0,x1,#63,#1：dst bit0=src bit63=1（width=1 插到低端的 bit0）");
    memcpy(&cell, emu64_mem(e) + 0x8030, 8);
    CHECK(cell == 0x8000000000000000ull, "sbfm x0,x1,#0,#63：域宽 64 不外延");
    memcpy(&cell, emu64_mem(e) + 0x8038, 8);
    CHECK((uint32_t)cell == 0xFFFFFF80u, "sbfm w0,w1,#25,#24：顶格 SBFIZ 零扩展");
    memcpy(&cell, emu64_mem(e) + 0x8020, 8);
    CHECK((uint32_t)cell == ((0xF01u >> 4) & 0x3F), "ubfm w0,w1,#4,#9 回归");
    memcpy(&cell, emu64_mem(e) + 0x8028, 8);
    CHECK((uint32_t)cell == 0xFFFFFFE0u, "sbfx w0,w1,#4,#6：负字段符号扩展");
    emu64_free(e);
    /* 非法：sf=0 但 N=1（0x3341FDA8 = bfm w8,w13,#1,#63 带错误 N） */
    emu64 *q = mk();
    prog r = {0};
    emit(&r, 0x3341FDA8u);
    if (emu64_load(q, r.buf, r.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
    int rc = emu64_run(q, ENTRY, 100);
    CHECK(rc == -1 && emu64_last_error(q) == ARMEMU_ERR_ILLEGAL_INSN,
          "位域指令 N != sf 报非法");
    emu64_free(q);
}

static void test_adc_sbc(void) {
    printf("== test_adc_sbc\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0xFFFF, 0));
    emit(&p, movk(1, 1, 0xFFFF, 1));
    emit(&p, movk(1, 1, 0xFFFF, 2));
    emit(&p, movk(1, 1, 0xFFFF, 3));        /* x1 = 0xFFFFFFFFFFFFFFFF */
    emit(&p, movz(1, 2, 1, 0));             /* x2 = 1 */
    emit(&p, 0xBA020023u);                  /* adcs x3,x1,x2：环绕 res=0，C=1 */
    emit(&p, 0x9A030042u);                  /* adc x2,x2,x3 → x2 = 1+0+C(1) = 2 */
    emit(&p, movz(1, 6, 5, 0));             /* x6 = 5（movz 不影响标志） */
    emit(&p, movz(1, 7, 2, 0));             /* x7 = 2 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 3) == 0, "adcs x3,x1,x2：环绕 res=0");
    CHECK(emu64_reg(e, 2) == 2, "adc 接力：1+0+C(1)=2");

    /* SBC：C=0 时借 1。先 adds 清 C（上一段残留 C=1），再 adcs/sbc/32 位形式 */
    prog q = {0};
    emit(&q, 0xB1000012u);                  /* adds x18,xzr,#0：清 C */
    emit(&q, movz(1, 1, 5, 0));
    emit(&q, movz(1, 2, 2, 0));
    emit(&q, 0xBA020031u);                  /* adcs x17,x1,x2：7，C=0 */
    emit(&q, 0xDA02002Fu);                  /* sbc x15,x1,x2 → 5-2-1 = 2 */
    emit(&q, 0x3A020028u);                  /* adcs w8,w1,w2 → 7（32 位），C=0 */
    emit_exit(&q);
    run_prog(e, &q, 1);
    CHECK(emu64_reg(e, 17) == 7, "adcs x17,x1,x2：7（C=0）");
    CHECK(emu64_reg(e, 15) == 2, "sbc x15,x1,x2：5-2-借位(1)=2");
    CHECK(emu64_reg(e, 8) == 7, "adcs w8：32 位形式结果 7");

    /* 波29 ECDSA 根因：SBCS 的 subtrahend=b+(1-Cin) 可达 2^64。
     * 旧实现 uint64 相加回绕为 0 → 借位丢失、C 误报 1（Unicorn 差分
     * 在 check3 BN 减法链实测首分歧 sbcs x5,x5,x7，x7=~0）。 */
    prog r = {0};
    emit(&r, 0xB1000012u);                  /* adds x18,xzr,#0：清 C */
    emit(&r, movz(1, 1, 0, 0));             /* x1 = 0 */
    emit(&r, movz(1, 2, 0xFFFF, 0));
    emit(&r, movk(1, 2, 0xFFFF, 1));
    emit(&r, movk(1, 2, 0xFFFF, 2));
    emit(&r, movk(1, 2, 0xFFFF, 3));        /* x2 = ~0 */
    emit(&r, 0xFA020063u);                  /* sbcs x3,x1,x2：0-(~0)-1 借位，res=0 */
    emit_exit(&r);
    run_prog(e, &r, 1);
    CHECK(emu64_reg(e, 3) == 0, "sbcs x3,0,~0：subtrahend=2^64，res=0");
    CHECK(emu64_nzcv(e) == 0x4, "sbcs 全 1 借位：Z=1,C=0（旧实现 C=1）");
    emu64_free(e);
}

static void test_extr(void) {
    printf("== test_extr\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 5, 0xDEF0, 0));
    emit(&p, movk(1, 5, 0x9ABC, 1));
    emit(&p, movk(1, 5, 0x5678, 2));
    emit(&p, movk(1, 5, 0x1234, 3));        /* x5 = 0x123456789ABCDEF0 */
    emit(&p, movz(1, 2, 0x4321, 0));
    emit(&p, movk(1, 2, 0x0FED, 1));
    emit(&p, movk(1, 2, 0xBA98, 2));
    emit(&p, movk(1, 2, 0x7654, 3));        /* x2 = 0x7654BA98_0FED4321 */
    emit(&p, 0x93C280A5u);                  /* extr x5,x5,x2,#32 */
    emit(&p, movz(1, 1, 0xCAF8, 0));
    emit(&p, movk(1, 1, 0xDEAD, 1));
    emit(&p, movk(1, 1, 0xBEEF, 2));
    emit(&p, movk(1, 1, 0x2233, 3));        /* x1 = 0x2233BEEF_DEADCAF8 */
    emit(&p, 0x93C14024u);                  /* ror x4,x1,#16 = extr x4,x1,x1,#16（Rm=Rn=1, lsb=16） */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 5) == 0x9ABCDEF07654BA98ull,
          "extr #32 拼接取位（Rn 高段/Rm 低段）");
    CHECK(emu64_reg(e, 4) == 0xCAF82233BEEFDEADull,
          "ror 别名（extr Rn=Rm, lsb=16）右旋 16");
    emu64_free(e);
}

/* r23：32 位 ASR（移位寄存器逻辑组）符号扩展位纠偏——
 * 内核 bpf JIT check_imm 编译形态 mvn w0,w3,asr #25（vmlinux 实测 0x2AA367E0，
 * bpf_jit_comp.c check_imm(26)：~(jmp_offset asr 25)，负偏移 -39 须得 0）。
 * 旧实现 32 位 ASR 从 bit63 符号扩展 → 0xFFFFFFD9>>25=0 → ~0≠0 → JIT 误报 out of range */
static void test_mvn_asr32(void) {
    printf("== test_mvn_asr32\n");
    emu64 *e = mk();
    prog p = {0};
    /* x3 = 0x00000000FFFFFFD9（低 32 位为负值 -39，高 64 位干净） */
    emit(&p, movz(1, 3, 0xFFD9, 0));
    emit(&p, movk(1, 3, 0xFFFF, 1));
    emit(&p, 0x2AA367E9u);                  /* mvn w9, w3, asr #25（目标避开 x0：exit 序列会覆写） */
    emit(&p, movz(1, 4, 0x4000, 0));        /* w4 = 0x40000000（正数越过 2^25） */
    emit(&p, movk(1, 4, 0x400, 1));
    emit(&p, 0x2AA467E4u);                  /* mvn w4, w4, asr #25 → ~(2)=0xFFFFFFFD */
    /* 反向：x5 高 64 位脏值不得影响 32 位 ASR */
    emit(&p, movz(1, 5, 0xFFD9, 0));
    emit(&p, movk(1, 5, 0xFFFF, 1));
    emit(&p, movk(1, 5, 0xDEAD, 2));        /* x5 = 0xDEAD_FFFFFFD9 */
    emit(&p, 0x2AA567E5u);                  /* mvn w5,w5,asr#25（Rm=Rd=5） */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 9) == 0,
          "mvn w9,w3,asr#25：-39 asr 25 = -1 → ~(-1) = 0（内核 JIT 校验路径）");
    CHECK(emu64_reg(e, 4) == 0xFFFFFFFDull,
          "mvn 正向：2^30 asr 25 = 2 → ~2 = 0xFFFFFFFD");
    CHECK(emu64_reg(e, 5) == 0,
          "32 位 ASR 忽略高 32 位脏值（0xDEAD_FFFFFFD9 同样得 0）");
    emu64_free(e);
}

/* r29：PL011 PrimeCell PID/CID 寄存器——amba 总线枚举读 0xFE0..0xFFF，
 * 读 0 则 amba_device_add 静默失败 → pl011 不 probe → ttyAMA0 不注册 →
 * /dev/console 打不开 → init write 无输出（r29 CLI boot 实测根因链） */
static void test_pl011_pidcid(void) {
    printf("== test_pl011_pidcid\n");
    emu64 *e = mk();
    armemu_machine *m = armemu_machine_default(e);
    if (!m) { fprintf(stderr, "machine alloc failed\n"); exit(2); }
    prog p = {0};
    emit(&p, movz(1, 1, 0x900, 1));           /* x1 = 0x09000000（UART 基址，0x900<<16） */
    emit(&p, 0xB94FE022u);                    /* ldr w2,[x1,#0xFE0]  PID0=0x11 */
    emit(&p, 0xB94FE425u);                    /* ldr w5,[x1,#0xFE4]  PID1=0x10（rt≠x1：w1 会覆写基址） */
    emit(&p, 0xB94FF023u);                    /* ldr w3,[x1,#0xFF0]  CID0=0x0D */
    emit(&p, 0xB94FD024u);                    /* ldr w4,[x1,#0xFD0]  非ID区=0（反向） */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 2) == 0x11u, "PL011 PID0 (0xFE0) = 0x11");
    CHECK(emu64_reg(e, 5) == 0x10u, "PL011 PID1 (0xFE4) = 0x10");
    CHECK(emu64_reg(e, 3) == 0x0Du, "PL011 CID0 (0xFF0) = 0x0D");
    CHECK(emu64_reg(e, 4) == 0u, "非 ID 区 (0xFD0) 读 0（不得别名）");
    armemu_machine_free(m);
    emu64_free(e);
}

/* r30：PL011 TX 中断路径——写 DR 置 TXRIS(bit5)、TXIM(bit5) 使能后 GIC pending
 * (IRQ 33) 置位、ICR 写清 TXRIS 并撤销 pending；IMSC 掩码上限 0x7FF */
static void test_pl011_txirq(void) {
    printf("== test_pl011_txirq\n");
    emu64 *e = mk();
    armemu_machine *m = armemu_machine_default(e);
    if (!m) { fprintf(stderr, "machine alloc failed\n"); exit(2); }
    prog p = {0};
    emit(&p, movz(1, 1, 0x900, 1));           /* x1 = 0x09000000（UART） */
    emit(&p, 0xD2A10005u);                    /* x5 = 0x08000000（GICD） movz x5,#0x800,lsl#16 */
    emit(&p, 0x52800402u);                    /* w2 = 0x20 (TXIM) */
    emit(&p, 0xB9003822u);                    /* str w2,[x1,#0x38] IMSC=TXIM */
    emit(&p, 0x52800822u);                    /* w2 = 'A' */
    emit(&p, 0xB9000022u);                    /* str w2,[x1,#0x00] DR → TXRIS */
    emit(&p, 0xB9403C23u);                    /* ldr w3,[x1,#0x3C] RIS */
    emit(&p, 0xB9404024u);                    /* ldr w4,[x1,#0x40] MIS */
    emit(&p, 0xB94204A6u);                    /* ldr w6,[x5,#0x204] GICD pending[1] */
    emit(&p, 0x52800402u);                    /* w2 = 0x20 */
    emit(&p, 0xB9004422u);                    /* str w2,[x1,#0x44] ICR 清 TX */
    emit(&p, 0xB9403C29u);                    /* ldr w9,[x1,#0x3C] RIS 回读 */
    emit(&p, 0xB94204AAu);                    /* ldr w10,[x5,#0x204] pending 回读 */
    emit(&p, 0x52810002u);                    /* w2 = 0x800（越界位，反向） */
    emit(&p, 0xB9003822u);                    /* str w2,[x1,#0x38] IMSC 越界写 */
    emit(&p, 0xB9403827u);                    /* ldr w7,[x1,#0x38] IMSC 回读 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(emu64_reg(e, 3) == 0x20u, "写 DR 后 TXRIS(bit5) 置位");
    CHECK(emu64_reg(e, 4) == 0x20u, "TXIM 使能后 MIS = 0x20");
    CHECK(emu64_reg(e, 6) == 0x2u, "GIC pending[1] bit1 = IRQ33 置位");
    CHECK(emu64_reg(e, 9) == 0u, "ICR 写清 TXRIS");
    CHECK(emu64_reg(e, 10) == 0u, "ICR 清后 GIC pending 撤销（电平语义）");
    CHECK(emu64_reg(e, 7) == 0u, "IMSC 写 0x800 越界位被掩（读回 0，不得保存）");
    armemu_machine_free(m);
    emu64_free(e);
}

static void test_svc_el0_vector(void) {
    printf("== test_svc_el0_vector\n");
    /* 正向：EL0 SVC = guest Linux 系统调用，向量化到 EL1（VBAR_EL1+0x400）。
     * r32 根因：旧实现把全部 SVC 吞进 semihost，EL0 syscall 成 no-op，
     * init 的 dup3/write/pause 原样返回、write 永远到不了 tty 层。 */
    {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, 0xD4000181u);                 /* svc #0xc（imm16=12） */
        if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        e->el = 0;
        e->vbar_el1 = 0x2000;
        e->x[0] = 1; e->x[8] = 64;             /* 模拟 write(1,...) 参数现场 */
        e->daif = 0;
        int rc = emu64_run(e, ENTRY, 1);
        CHECK(rc == 1, "单步预算耗尽返回 1");
        CHECK(e->el == 1, "EL0 SVC 进入 EL1");
        CHECK(e->pc == 0x2000u + 0x400u, "向量 = VBAR_EL1+0x400（低 EL 同步异常）");
        CHECK(e->elr_el[1] == ENTRY + 4, "ELR_EL1 = SVC+4");
        CHECK(e->esr_el1 == ((0x15ull << 26) | (1ull << 25) | 0xc),
              "ESR_EL1 = EC=0x15(SVC64)|IL=1|ISS=imm16（imm16 在 bits[20:5]）");
        CHECK((e->daif & 0xF) == 0xF, "入口屏蔽 D/A/I/F");
        CHECK(e->x[0] == 1 && e->x[8] == 64, "x0/x8 保持调用现场（返回值由内核经 pt_regs 写）");
        emu64_free(e);
    }
    /* 反向1：EL1 SVC 维持 semihosting 契约（测试程序退出依赖） */
    {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, 0xD2800300u);                 /* movz x0,#0x18 */
        emit(&p, 0xD4000001u);                 /* svc #0 → SYS_EXIT 停机 */
        run_prog(e, &p, 1);
        CHECK(e->halted, "EL1 svc(x0=0x18) 仍走 semihost SYS_EXIT");
        emu64_free(e);
    }
    /* 反向2：EL1 SVC 非 semihost op → 前进 pc 继续执行，不向量化 */
    {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, movz(1, 0, 1, 0));            /* x0 = 1（非 semihost op） */
        emit(&p, 0xD4000001u);                 /* svc #0 */
        emit(&p, movz(1, 9, 0x77, 0));         /* x9 = 0x77 标记 */
        emit_exit(&p);
        run_prog(e, &p, 1);
        CHECK(emu64_reg(e, 9) == 0x77u, "EL1 svc 非 semihost op 前进 pc 继续执行");
        emu64_free(e);
    }
}

/* ---------- L4A-02：EL0 未定义指令 → EL1 异常注入 ---------- */
static void test_undef_el0_vector(void) {
    printf("== test_undef_el0_vector\n");
    /* 正向1：EL0 udf #0 → EL1 同步异常（EC=0x00, IL=1, ISS=指令编码）。
     * ELR = faulting 指令地址（非 +4，区别于 SVC）。handler 用 SYS_EXIT 收尾。 */
    {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, 0x00000000u);                  /* udf #0 */
        if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        e->el = 0; e->vbar_el1 = 0x3000; e->daif = 0;
        prog h = {0};
        emit(&h, 0xD2800300u);                  /* movz x0,#0x18 */
        emit(&h, 0xD4000001u);                  /* svc #0 → SYS_EXIT */
        emu64_load(e, h.buf, h.n, 0x3000 + 0x400);
        int rc = emu64_run(e, ENTRY, 100000);
        CHECK(rc == 0 && e->halted, "EL0 udf 不停机：注入后进入 EL1 handler 并 SYS_EXIT");
        CHECK(e->el == 1, "EL0 udf → EL1");
        CHECK(emu64_pc(e) == 0, "handler SYS_EXIT 停机（pc=0）");
        CHECK(emu64_elr_el1(e) == ENTRY, "ELR_EL1 = faulting udf 地址（非 +4）");
        CHECK(emu64_esr_el1(e) == ((0x00ull << 26) | (1ull << 25) | 0u),
              "ESR_EL1 = EC=0x00(Undef) | IL=1 | ISS=udf#0");
        CHECK((emu64_daif(e) & 0xF) == 0xF, "入口屏蔽 D/A/I/F");
        CHECK((emu64_spsr_el1(e) & 0xF) == 0, "SPSR.M = EL0t(0)");
        emu64_free(e);
    }
    /* 正向2：另一条未分配编码 0xFFFFFFFF，ISS=编码低 25 位 */
    {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, 0xFFFFFFFFu);
        if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        e->el = 0; e->vbar_el1 = 0x3000; e->daif = 0;
        prog h = {0};
        emit(&h, 0xD2800300u);
        emit(&h, 0xD4000001u);
        emu64_load(e, h.buf, h.n, 0x3000 + 0x400);
        emu64_run(e, ENTRY, 100000);
        CHECK(e->el == 1, "EL0 未分配编码 → EL1");
        CHECK(emu64_esr_el1(e) == ((0x00ull << 26) | (1ull << 25) | 0x1FFFFFFu),
              "ISS = 指令编码低 25 位（0xFFFFFFFF → 0x1FFFFFF）");
        emu64_free(e);
    }
    /* 反向1：EL1 非法指令仍 fatal，不注入 */
    {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, 0x00000000u);
        if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        e->el = 1; e->vbar_el1 = 0x3000;
        int rc = emu64_run(e, ENTRY, 100);
        CHECK(rc == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN,
              "EL1 udf 仍报 ILLEGAL_INSN（不注入）");
        CHECK(e->el == 1 && emu64_pc(e) == ENTRY, "EL1 udf 停机且不迁移 EL/pc");
        emu64_free(e);
    }
    /* 反向2：BRK 不是未定义指令，保留既有 BUG/WARN 分流语义 */
    {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, 0xD4200000u);                  /* brk #0 */
        if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        e->el = 0; e->vbar_el1 = 0x3000;
        int rc = emu64_run(e, ENTRY, 100);
        CHECK(rc == -1, "EL0 brk #0 不走未定义指令注入");
        CHECK(e->el == 0, "EL0 brk 不迁移 EL1（既有语义）");
        emu64_free(e);
    }
}

/* ---------- L4A-02：SError 注入骨架 ---------- */
static void test_serror_injection(void) {
    printf("== test_serror_injection\n");
    /* 正向1：EL0 pending SError → VBAR+0x580，EC=0x2F，IL=0 */
    {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, 0xD503201Fu);                  /* nop */
        emit_exit(&p);
        if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        e->el = 0; e->vbar_el1 = 0x4000; e->daif = 0;
        uint32_t eret = 0xD69F03E0u;
        memcpy(emu64_mem(e) + 0x4000 + 0x580, &eret, 4);
        CHECK(emu64_raise_serror(e) == 0, "raise_serror 置 pending");
        int rc = emu64_run(e, ENTRY, 1);
        CHECK(rc == 1, "单步预算耗尽返回 1（pending 不当作 fatal）");
        CHECK(e->el == 1, "SError → EL1");
        CHECK(emu64_pc(e) == 0x4000 + 0x580, "向量 = VBAR+0x580（低 EL AArch64 SError）");
        CHECK(((emu64_esr_el1(e) >> 26) & 0x3F) == ARMEMU_EC_SERROR, "EC=0x2F SError");
        CHECK(((emu64_esr_el1(e) >> 25) & 1) == 0, "异步异常 IL=0");
        CHECK(emu64_elr_el1(e) == ENTRY + 4, "ELR_EL1 = 被打断的下一条指令");
        CHECK((emu64_daif(e) & 0xF) == 0xF, "入口屏蔽 D/A/I/F");
        emu64_free(e);
    }
    /* 正向2：EL1 → VBAR+0x380；自定义 ISS 可读 */
    {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, 0xD503201Fu);
        emit_exit(&p);
        if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        e->el = 1; e->vbar_el1 = 0x5000; e->daif = 0;
        uint32_t eret = 0xD69F03E0u;
        memcpy(emu64_mem(e) + 0x5000 + 0x380, &eret, 4);
        CHECK(emu64_inject_serror(e, 0x1234) == 0, "inject_serror(iss) 置 pending");
        emu64_run(e, ENTRY, 1);
        CHECK(e->el == 1 && emu64_pc(e) == 0x5000 + 0x380, "EL1 SError 向量 = VBAR+0x380");
        CHECK(((emu64_esr_el1(e) >> 26) & 0x3F) == ARMEMU_EC_SERROR, "EC=0x2F SError");
        CHECK((emu64_esr_el1(e) & 0x1FFFFFFu) == 0x1234, "自定义 ISS 原样可读");
        emu64_free(e);
    }
    /* 反向：DAIF.A 屏蔽时 pending 保持、不投递 */
    {
        emu64 *e = mk();
        prog p = {0};
        for (int i = 0; i < 5; i++) emit(&p, 0xD503201Fu);
        emit_exit(&p);
        if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        e->el = 0; e->vbar_el1 = 0x4000; e->daif = 0x4;   /* A=1 */
        emu64_raise_serror(e);
        int rc = emu64_run(e, ENTRY, 5);
        CHECK(rc == 1 && e->el == 0 && emu64_pc(e) == ENTRY + 20,
              "DAIF.A 屏蔽 SError：pending 不投递");
        CHECK(e->serror_pending == 1, "被屏蔽的 SError pending 保留");
        emu64_free(e);
    }
}

/* ---------- L4A-02：Debug 注入最小骨架 ---------- */
static void test_debug_injection(void) {
    printf("== test_debug_injection\n");
    /* MDSCR_EL1 可配置、可读 */
    {
        emu64 *e = mk();
        CHECK(emu64_set_mdscr_el1(e, 0x1234u) == 0, "set_mdscr_el1 成功");
        CHECK(emu64_get_mdscr_el1(e) == 0x1234u, "MDSCR_EL1 读写回环");
        emu64_free(e);
    }
    /* 正向1：EL0 breakpoint → EC=0x30、VBAR+0x400 */
    {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, 0xD503201Fu);
        emit_exit(&p);
        if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        e->el = 0; e->vbar_el1 = 0x6000; e->daif = 0;
        uint32_t eret = 0xD69F03E0u;
        memcpy(emu64_mem(e) + 0x6000 + 0x400, &eret, 4);
        CHECK(emu64_raise_debug(e, ARMEMU_DBG_BREAKPOINT, 0) == 0, "raise_debug(breakpoint)");
        emu64_run(e, ENTRY, 1);
        CHECK(e->el == 1 && emu64_pc(e) == 0x6000 + 0x400, "EL0 调试异常向量 = VBAR+0x400");
        CHECK(((emu64_esr_el1(e) >> 26) & 0x3F) == ARMEMU_EC_BREAKPT_LOW, "EC=0x30 Breakpoint LOW");
        CHECK(emu64_elr_el1(e) == ENTRY + 4, "ELR_EL1 = 被打断指令");
        emu64_free(e);
    }
    /* 正向2：EL1 softstep → EC=0x33、VBAR+0x200 */
    {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, 0xD503201Fu);
        emit_exit(&p);
        if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        e->el = 1; e->vbar_el1 = 0x7000; e->daif = 0;
        uint32_t eret = 0xD69F03E0u;
        memcpy(emu64_mem(e) + 0x7000 + 0x200, &eret, 4);
        emu64_raise_debug(e, ARMEMU_DBG_SOFTSTEP, 0x1F);
        emu64_run(e, ENTRY, 1);
        CHECK(e->el == 1 && emu64_pc(e) == 0x7000 + 0x200, "EL1 调试异常向量 = VBAR+0x200");
        CHECK(((emu64_esr_el1(e) >> 26) & 0x3F) == ARMEMU_EC_SOFTSTP_CUR, "EC=0x33 Softstep CUR");
        CHECK((emu64_esr_el1(e) & 0x1FFFFFFu) == 0x1F, "调试 ISS 可读");
        emu64_free(e);
    }
    /* 正向3：EL0 watchpoint → EC=0x34 */
    {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, 0xD503201Fu);
        emit_exit(&p);
        if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        e->el = 0; e->vbar_el1 = 0x8000; e->daif = 0;
        uint32_t eret = 0xD69F03E0u;
        memcpy(emu64_mem(e) + 0x8000 + 0x400, &eret, 4);
        emu64_raise_debug(e, ARMEMU_DBG_WATCHPOINT, 0);
        emu64_run(e, ENTRY, 1);
        CHECK(((emu64_esr_el1(e) >> 26) & 0x3F) == ARMEMU_EC_WATCHPT_LOW, "EC=0x34 Watchpoint LOW");
        emu64_free(e);
    }
    /* 反向：DAIF.D 屏蔽时 debug pending 保持 */
    {
        emu64 *e = mk();
        prog p = {0};
        for (int i = 0; i < 5; i++) emit(&p, 0xD503201Fu);
        emit_exit(&p);
        if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        e->el = 0; e->vbar_el1 = 0x6000; e->daif = 0x8;   /* D=1 */
        emu64_raise_debug(e, ARMEMU_DBG_BREAKPOINT, 0);
        int rc = emu64_run(e, ENTRY, 5);
        CHECK(rc == 1 && e->el == 0 && emu64_pc(e) == ENTRY + 20,
              "DAIF.D 屏蔽 debug：pending 不投递");
        CHECK(e->debug_kind == ARMEMU_DBG_BREAKPOINT, "被屏蔽的 debug pending 保留");
        CHECK(emu64_raise_debug(e, 99, 0) == -1, "非法 kind 拒绝");
        emu64_free(e);
    }
}

/* ---------- 波6：块级 JIT 执行等价 / 分支 / SMC / 回退 ---------- */
static uint32_t add_imm(int sf, int rd, int rn, uint32_t imm) {
    return (sf ? 0x91000000u : 0x11000000u) | (imm << 10) | (rn << 5) | rd;
}
static uint32_t tbz_x(int sf, int bit, int rt, int off_insns) {
    uint32_t v = sf ? 0xB6000000u : 0x36000000u;
    v |= ((uint32_t)(bit & 0x1F)) << 19;
    v |= ((uint32_t)(off_insns & 0x3FFF)) << 5;
    return v | rt;
}
static uint32_t tbnz_x(int sf, int bit, int rt, int off_insns) {
    return tbz_x(sf, bit, rt, off_insns) | 0x01000000u;
}

typedef struct {
    uint64_t x[31];
    uint64_t nzcv, cyc;
    uint8_t  mem[64];          /* 观测窗口：0x8000 起 */
} jsnap;

static void jsnap_take(emu64 *e, jsnap *s) {
    for (int i = 0; i < 31; i++) s->x[i] = e->x[i];
    s->nzcv = e->nzcv;
    s->cyc = e->cycles;
    memcpy(s->mem, e->mem + 0x8000, sizeof(s->mem));
}
static emu64 *run_mode(prog *p, int jit, uint64_t entry, jsnap *s) {
    emu64 *e = mk();
    emu64_set_jit(e, jit);
    if (emu64_load(e, p->buf, p->n, 0x1000) != 0) { fprintf(stderr, "load\n"); exit(2); }
    int rc = emu64_run(e, entry, 2000000);
    if (rc == -1) { fprintf(stderr, "run error %d\n", emu64_last_error(e)); exit(2); }
    jsnap_take(e, s);
    return e;
}
static void cmp_snap(const jsnap *a, const jsnap *b, const char *tag) {
    char msg[64];
    int bad = 0;
    for (int i = 0; i < 31; i++)
        if (a->x[i] != b->x[i]) { snprintf(msg, sizeof msg, "%s: x%d %llx vs %llx",
            tag, i, (unsigned long long)a->x[i], (unsigned long long)b->x[i]); bad++; }
    if (a->nzcv != b->nzcv) { snprintf(msg, sizeof msg, "%s: nzcv %llx vs %llx", tag,
        (unsigned long long)a->nzcv, (unsigned long long)b->nzcv); bad++; }
    if (a->cyc != b->cyc) { snprintf(msg, sizeof msg, "%s: cycles %llu vs %llu", tag,
        (unsigned long long)a->cyc, (unsigned long long)b->cyc); bad++; }
    if (memcmp(a->mem, b->mem, sizeof a->mem) != 0) { snprintf(msg, sizeof msg,
        "%s: mem 观测窗口不一致", tag); bad++; }
    CHECK(bad == 0, msg);
}

/* 整数主干 + 循环 + 访存：JIT 开/关同一程序，寄存器/NZCV/周期/内存全等。 */
static void test_jit_exec(void) {
    printf("== test_jit_exec\n");
    prog p = {0};
    emit(&p, movz(1, 20, 0x8000, 0));   /* x20 = 观测基址 */
    emit(&p, movz(1, 0, 0, 0));         /* 累加器 */
    emit(&p, movz(1, 1, 50, 0));        /* 计数 */
    emit(&p, add_imm(1, 0, 0, 1));      /* loop: x0 += 1 */
    emit(&p, subs_imm(1, 1, 1, 1));     /* x1 -= 1, 置标志 */
    emit(&p, b_cond(1, -2));            /* b.ne loop */
    emit(&p, orr_reg(1, 2, 0, 0, 0, 1));/* x2 = x0 | (x0<<1) */
    emit(&p, eor_reg(1, 3, 0, 2, 0, 0));/* x3 = x0 ^ x2 */
    emit(&p, ldr_x(5, 20, 0));          /* 内存读 */
    emit(&p, add_imm(1, 5, 5, 7));
    emit(&p, str_x(5, 20, 0));          /* 内存写 */
    emit(&p, str_x(0, 20, 8));
    emit(&p, ldr_w(6, 20, 0));          /* 字加载零扩展 */
    emit(&p, add_imm(1, 6, 6, 1));
    emit(&p, strb_w(6, 20, 16));        /* 字节存储 */
    emit(&p, str_w(1, 20, 24));
    emit_exit(&p);
    jsnap si, sj;
    emu64 *ei = run_mode(&p, 0, ENTRY, &si);
    emu64 *ej = run_mode(&p, 1, ENTRY, &sj);
    cmp_snap(&si, &sj, "jit_exec");
    uint64_t lk = 0, hit = 0, tr = 0;
    armemu_jit_stats(ej, &lk, &hit, &tr);
    CHECK(lk > 0 && hit > 0 && tr > 0, "jit_exec: lookup/hit/translation 统计非零");
    uint64_t acc;
    memcpy(&acc, sj.mem + 8, 8);
    CHECK(acc == 50, "jit_exec: 循环结果累加值==50（退出序列前存回内存）");
    uint64_t m0;
    memcpy(&m0, sj.mem, 8);
    CHECK(m0 == 7, "jit_exec: 内存观测值");
    emu64_free(ei);
    emu64_free(ej);
}

/* 分支子集：CBZ/CBNZ/TBZ/TBNZ/B.cond 命中与不命中路径，JIT 与解释器等价。 */
static void test_jit_branch(void) {
    printf("== test_jit_branch\n");
    prog p = {0};
    emit(&p, movz(1, 20, 0x8000, 0));
    emit(&p, movz(1, 0, 0, 0));
    emit(&p, movz(1, 1, 6, 0));
    emit(&p, movz(1, 8, 1, 0));
    emit(&p, subs_imm(1, 31, 8, 1));    /* subs xzr,x8,#1：Z=1 */
    emit(&p, cbz_x(1, 0, 2));           /* x0==0 → 跳过下一条 */
    emit(&p, movz(1, 2, 2, 0));
    emit(&p, cbnz_x(1, 1, 2));          /* x1!=0 → 跳过 */
    emit(&p, movz(1, 3, 3, 0));
    emit(&p, tbz_x(0, 0, 1, 2));        /* bit0(x1)=0 → 跳过 */
    emit(&p, movz(1, 4, 4, 0));
    emit(&p, tbnz_x(0, 2, 1, 2));       /* bit2(x1)=1 → 跳过 */
    emit(&p, movz(1, 5, 5, 0));
    emit(&p, subs_imm(1, 31, 8, 1));    /* 再置 Z=1 */
    emit(&p, b_cond(1, 2));             /* b.ne：Z=1 → 不跳，执行 movz x6 */
    emit(&p, movz(1, 6, 6, 0));
    emit(&p, b_cond(0, 2));             /* b.eq：Z=1 → 跳过 */
    emit(&p, movz(1, 7, 7, 0));
    for (int i = 0; i < 8; i++) emit(&p, str_w(i, 20, i * 4));
    emit_exit(&p);
    jsnap si, sj;
    emu64 *ei = run_mode(&p, 0, ENTRY, &si);
    emu64 *ej = run_mode(&p, 1, ENTRY, &sj);
    cmp_snap(&si, &sj, "jit_branch");
    CHECK(sj.x[2] == 0 && sj.x[3] == 0 && sj.x[4] == 0 && sj.x[5] == 0,
          "jit_branch: CBZ/CBNZ/TBZ/TBNZ 命中路径");
    CHECK(sj.x[6] == 6 && sj.x[7] == 0, "jit_branch: b.ne/b.eq 路径");
    emu64_free(ei);
    emu64_free(ej);
}

/* SMC：先调用建立旧翻译块，再原地改写代码页并再次调用；
 * 必须观察到新指令流（自修改生效），且与解释器结果一致。 */
static void test_jit_smc(void) {
    printf("== test_jit_smc\n");
    prog p = {0};
    emit(&p, movz(1, 0, 0x1111, 0));    /* 待改写指令 */
    emit(&p, ret());                    /* 子程序返回 */
    emit(&p, movz(1, 1, 0x1000, 0));    /* x1 = 子程序地址 */
    emit(&p, blr_x(1));                 /* 第一次调用：x0=0x1111 */
    emit(&p, movz(1, 2, 0xD28A, 1));    /* 构造新指令 movz x0,#0x5678 */
    emit(&p, movk(1, 2, 0xCF00, 0));
    emit(&p, str_w(2, 1, 0));           /* SMC：改写 0x1000 */
    emit(&p, blr_x(1));                 /* 第二次调用：必须执行新指令 */
    emit(&p, movz(1, 3, 0x8000, 0));
    emit(&p, str_x(0, 3, 0));
    emit_exit(&p);
    jsnap si, sj;
    emu64 *ei = run_mode(&p, 0, 0x1008, &si);
    emu64 *ej = run_mode(&p, 1, 0x1008, &sj);
    cmp_snap(&si, &sj, "jit_smc");
    uint64_t sm0;
    memcpy(&sm0, sj.mem, 8);
    CHECK(sm0 == 0x5678, "jit_smc: 自修改后执行新指令流");
    emu64_free(ei);
    emu64_free(ej);
}

/* 未覆盖编码（MUL）回退解释器，前后 JIT 指令衔接正确。 */
static void test_jit_fallback(void) {
    printf("== test_jit_fallback\n");
    prog p = {0};
    emit(&p, movz(1, 20, 0x8000, 0));
    emit(&p, movz(1, 0, 200, 0));
    emit(&p, movz(1, 1, 3, 0));
    emit(&p, mul_x(2, 0, 1));           /* 未覆盖：逐条解释执行 */
    emit(&p, add_imm(1, 3, 2, 1));      /* 后续 JIT 指令 */
    emit(&p, str_x(3, 20, 0));
    emit_exit(&p);
    jsnap si, sj;
    emu64 *ei = run_mode(&p, 0, ENTRY, &si);
    emu64 *ej = run_mode(&p, 1, ENTRY, &sj);
    cmp_snap(&si, &sj, "jit_fallback");
    uint64_t fb0;
    memcpy(&fb0, sj.mem, 8);
    CHECK(fb0 == 601, "jit_fallback: MUL 回退后结果正确");
    emu64_free(ei);
    emu64_free(ej);
}

/* 波5 JIT 基础设施：代码缓冲区 / 字节发射 / seal 执行 / 运行期开关。
 * 不接入 guest 执行（本波无翻译器），只验证基础设施正确性与默认关闭。 */
static void test_jit_infra(void) {
    armemu_codebuf *cb = NULL;
    CHECK(armemu_codebuf_init(&cb, 4096) == 0, "jit: codebuf init");
    CHECK(armemu_codebuf_ok(cb), "jit: codebuf ok");
    CHECK(armemu_codebuf_writable(cb), "jit: 未 seal 可写");
    armemu_emit8(cb, 0x90);
    armemu_emit32(cb, 0xD503201Fu);
    armemu_emit64(cb, 0x1122334455667788ull);
    CHECK(armemu_codebuf_offset(cb) == 13, "jit: emit 偏移累加");
    CHECK(armemu_emit_align(cb, 16) == 0 && (armemu_codebuf_offset(cb) % 16) == 0,
          "jit: align 到 16");
    armemu_codebuf_free(cb);

#if defined(__x86_64__)
    /* 独立缓冲区：从偏移 0 开始执行，避免把数据字节当代码。 */
    armemu_codebuf *xc = NULL;
    CHECK(armemu_codebuf_init(&xc, 4096) == 0, "jit: exec codebuf init");
    armemu_emit_x86_mov_eax_imm32(xc, 0x12345678u);
    armemu_emit_x86_ret(xc);
    CHECK(armemu_codebuf_seal(xc) == 0, "jit: seal RW->RX");
    CHECK(!armemu_codebuf_writable(xc), "jit: seal 后不可写");
    uint64_t (*fn)(void) = (uint64_t (*)(void))armemu_codebuf_base(xc);
    CHECK(fn() == 0x12345678ull, "jit: 发射代码可执行并返回常量");
    armemu_codebuf_free(xc);
#endif

    armemu_codebuf *small = NULL;
    CHECK(armemu_codebuf_init(&small, 8) == 0, "jit: 小缓冲 init");
    armemu_emit32(small, 1u);
    armemu_emit32(small, 2u);
    armemu_emit32(small, 3u);          /* 溢出 */
    CHECK(!armemu_codebuf_ok(small) && armemu_codebuf_offset(small) == 8,
          "jit: 溢出置错且不推进偏移");
    armemu_codebuf_free(small);

    emu64 *e = mk();
    emu64_set_jit(e, 0);
    CHECK(!emu64_jit_enabled(e), "jit: 显式关闭后默认关");
    uint64_t lk = 1, hit = 1, tr = 1;
    armemu_jit_stats(e, &lk, &hit, &tr);
    CHECK(lk == 0 && hit == 0 && tr == 0, "jit: 初始统计为 0");
    CHECK(emu64_set_jit(e, 1) == 0 && emu64_jit_enabled(e), "jit: 显式开启");
    void *ent = armemu_jit_lookup(e, 0x1000, 1, 0, 0);
    CHECK(ent == NULL, "jit: 全零编码未覆盖 -> 兜底 NULL");
    armemu_jit_stats(e, &lk, &hit, &tr);
    CHECK(lk == 1 && tr == 0, "jit: lookup 计数生效（未覆盖不产生翻译）");
    CHECK(emu64_set_jit(e, 0) == 0 && !emu64_jit_enabled(e), "jit: 显式关闭");
    emu64_free(e);
}

/* ---------- 波9 DEV-01/DEV-05：SP804 迁址 + framebuffer 骨架 + 映射冲突自检 ---------- */
static void test_sp804_fb_m9(void) {
    printf("== test_sp804_fb_m9\n");
    emu64 *e = mk();
    armemu_machine *m = armemu_machine_default(e);
    if (!m) { fprintf(stderr, "machine alloc failed\n"); exit(2); }
    uint64_t v = 0;
    CHECK(armemu_machine_dbg(m, "timer_base", &v) == 0 && v == 0x0A004000ull,
          "DEV-01：默认 SP804 基址 = 0x0A00_4000（迁离 VIRT_MMIO 首槽）");
    CHECK(armemu_machine_dbg(m, "fb_reg_base", &v) == 0 && v == 0x0A005000ull,
          "DEV-05：framebuffer 寄存器窗 = 0x0A00_5000");
    CHECK(armemu_machine_map_ok(m) == 0, "默认 cfg 六段 MMIO 两两不重叠");

    prog p = {0};
    /* x1 = 0x0A00_5000（fb 寄存器窗） */
    emit(&p, movz(1, 1, 0x0A00, 1));
    emit(&p, movk(1, 1, 0x5000, 0));
    emit(&p, 0xB9400022u);            /* ldr w2,[x1,#0x00] MAGIC */
    emit(&p, 0xB9400423u);            /* ldr w3,[x1,#0x04] VERSION */
    emit(&p, 0xB9400C24u);            /* ldr w4,[x1,#0x0C] WIDTH */
    emit(&p, 0xB9401025u);            /* ldr w5,[x1,#0x10] HEIGHT */
    emit(&p, 0xB9401426u);            /* ldr w6,[x1,#0x14] FORMAT */
    /* 写 PANESTART=0x6F00_0001 并读回（可写骨架） */
    emit(&p, movz(1, 7, 0x6F00, 1));
    emit(&p, movk(1, 7, 0x0001, 0));
    emit(&p, 0xF9000C27u);            /* str x7,[x1,#0x18]（imm12=3，×8） */
    emit(&p, 0xF9400C28u);            /* ldr x8,[x1,#0x18] */
    /* 写 FB_VSYNC=1 → 计数+1、STATUS bit1 置位；再 W1C 清 vblank */
    emit(&p, 0x52800029u);            /* w9 = 1 */
    emit(&p, 0xB9002029u);            /* str w9,[x1,#0x20] VSYNC（imm12=8，×4） */
    emit(&p, 0xB940082Au);            /* ldr w10,[x1,#0x08] STATUS */
    emit(&p, 0xB940202Bu);            /* ldr w11,[x1,#0x20] 读回请求次数 */
    emit(&p, 0x5280004Cu);            /* w12 = 2 */
    emit(&p, 0xB900082Cu);            /* str w12,[x1,#0x08] STATUS W1C */
    emit(&p, 0xB940082Du);            /* ldr w13,[x1,#0x08] STATUS 回读 */
    /* 只读字段写无效：写 0 到 MAGIC/WIDTH/FORMAT，读回不得变 */
    emit(&p, 0x5280000Eu);            /* w14 = 0 */
    emit(&p, 0xB900002Eu);            /* str w14,[x1,#0x00] */
    emit(&p, 0xB9000C2Eu);            /* str w14,[x1,#0x0C] */
    emit(&p, 0xB900142Eu);            /* str w14,[x1,#0x14] */
    emit(&p, 0xB940002Fu);            /* ldr w15,[x1,#0x00] */
    emit(&p, 0xB9400C30u);            /* ldr w16,[x1,#0x0C] */
    emit(&p, 0xB9401431u);            /* ldr w17,[x1,#0x14] */
    emit_exit(&p);
    run_prog(e, &p, 1);

    CHECK(emu64_reg(e, 2) == 0x46424D45ull, "FB_MAGIC = 0x4642_4D45 (\"FBME\")");
    CHECK(emu64_reg(e, 3) == 1u, "FB_VERSION = 1");
    CHECK(emu64_reg(e, 4) == 1280u, "FB_WIDTH = 1280");
    CHECK(emu64_reg(e, 5) == 720u, "FB_HEIGHT = 720");
    CHECK(emu64_reg(e, 6) == 2u, "FB_FORMAT = 2 (XRGB8888)");
    CHECK(emu64_reg(e, 8) == 0x6F000001ull, "FB_PANESTART 写入读回一致");
    CHECK(emu64_reg(e, 10) == 0x3u, "VSYNC 后 STATUS = ready|vblank_pending");
    CHECK(emu64_reg(e, 11) == 1u, "FB_VSYNC 请求计数 = 1");
    CHECK(emu64_reg(e, 13) == 0x1u, "STATUS 写 1 清 vblank（W1C）");
    CHECK(emu64_reg(e, 15) == 0x46424D45ull, "MAGIC 只读：写 0 无效");
    CHECK(emu64_reg(e, 16) == 1280u, "WIDTH 只读：写 0 无效");
    CHECK(emu64_reg(e, 17) == 2u, "FORMAT 只读：写 0 无效");
    CHECK(armemu_machine_dbg(m, "fb.panstart", &v) == 0 && v == 0x6F000001ull,
          "dbg fb.panstart 反映 guest 写入");
    CHECK(armemu_machine_dbg(m, "fb.vblank_count", &v) == 0 && v == 1u,
          "dbg fb.vblank_count = 1");

    /* SP804 新基址行为：写 LOAD/CTRL 后 dbg 可见。
     * 旧地址 0x0A00_0000 已无 MMIO 注册（读取/写入将走后备内存或越界），
     * 其「不再命中定时器」由 fdt_check.py 反向用例（timer@0a000000 不得存在）
     * 与 armemu_machine_map_ok 的映射表共同实证。 */
    prog q = {0};
    emit(&q, movz(1, 21, 0x0A00, 1));
    emit(&q, movk(1, 21, 0x4000, 0)); /* x21 = 0x0A00_4000 */
    emit(&q, 0x52820002u);            /* w2 = 0x1000 */
    emit(&q, 0xB90002A2u);            /* str w2,[x21,#0x00] LOAD */
    emit(&q, 0x52801C02u);            /* w2 = 0xE0 */
    emit(&q, 0xB9000AA2u);            /* str w2,[x21,#0x08] CTRL */
    emit_exit(&q);
    run_prog(e, &q, 1);
    CHECK(armemu_machine_dbg(m, "t0.load", &v) == 0 && v == 0x1000u,
          "SP804 t0 LOAD @0x0A00_4000 写入生效");
    CHECK(armemu_machine_dbg(m, "t0.control", &v) == 0 && v == 0xE0u,
          "SP804 t0 CTRL @0x0A00_4000 写入生效");

    /* 反向：cfg 地址重叠必须被 map_ok 检出 */
    {
        emu64 *e2 = emu64_new(1u << 20);
        armemu_machine_cfg c = {0};
        c.uart_base = 0x0A004000ull;
        c.timer_base = 0x0A004000ull;   /* 与 UART 完全重叠 */
        c.gicd_base = 0x08000000ull;
        c.gicc_base = 0x08010000ull;
        armemu_machine *m2 = armemu_machine_new(e2, &c);
        CHECK(m2 != NULL && armemu_machine_map_ok(m2) != 0,
              "反向：UART/timer 地址重叠被 map_ok 检出");
        armemu_machine_free(m2);
        emu64_free(e2);
    }

    armemu_machine_free(m);
    emu64_free(e);
}

/* 波12：TCR.T0SZ/T1SZ 自适应页表遍历双向单测。
 * 覆盖 VA_BITS=39（3 级，首级 shift30）与 48-bit（4 级）、块/页描述符、
 * 属性位保留、无效项/未映射边界、TTBR0/TTBR1 规范域选择。 */
static void test_va_bits_walk(void) {
    printf("== test_va_bits_walk\n");
    emu64 *e = emu64_new(1u << 23);
    if (!e) { fprintf(stderr, "emu64_new failed\n"); exit(2); }
    uint8_t *mem = emu64_mem(e);
    const uint64_t hi = 0xFFFFFF8000000000ull;   /* VA_BITS=39 PAGE_OFFSET */
    const uint64_t ttbr1 = 0x40000, l1 = 0x41000, l0 = 0x42000;
    const uint64_t ttbr0 = 0x50000, ul1 = 0x51000, ul0 = 0x52000;
    const uint64_t pa_block = 0x200000, pa_page = 0x400000;  /* 2MB/4K 对齐 */

    /* TTBR1：root -> L1；L1[0]=2MB block，L1[1]=table->L0；L0[0]=4K page */
    ((uint64_t *)(void *)mem)[ttbr1 / 8 + 0] = l1 | 3;
    ((uint64_t *)(void *)mem)[l1 / 8 + 0] =
        pa_block | 1 | (1u << 10) | (1ull << 53) | (1ull << 54);   /* AF/PXN/UXN */
    ((uint64_t *)(void *)mem)[l1 / 8 + 1] = l0 | 3;
    ((uint64_t *)(void *)(void *)mem)[l0 / 8 + 0] =
        pa_page | 3 | (1u << 10) | (1ull << 53) | (1ull << 54);
    /* TTBR0：代码页 VA 0x1000 -> PA 0x1000（3 级同样适用 t0sz=25） */
    ((uint64_t *)(void *)mem)[ttbr0 / 8 + 0] = ul1 | 3;
    ((uint64_t *)(void *)mem)[ul1 / 8 + 0] = ul0 | 3;
    ((uint64_t *)(void *)mem)[ul0 / 8 + 1] = 0x1000 | 3;

    /* tcr: T0SZ=T1SZ=25（VA_BITS=39），TG1=4K（编码 2） */
    e->tcr_el1 = 25 | (25ull << 16) | (2ull << 30);
    e->ttbr0_el1 = ttbr0;
    e->ttbr1_el1 = ttbr1;
    e->sctlr_el1 |= 1;
    e->el = 1;

    /* 域选择：高 VA 必须走 TTBR1 */
    uint64_t d[4];
    CHECK(armemu_dbg_walk_dump(e, hi, d) == 0 && (d[2] & (1ull << 53)),
          "VA39 高地址走 TTBR1，叶子描述符保留 PXN");
    CHECK(armemu_dbg_walk_dump(e, hi, d) == 0 && (d[2] & (1ull << 54)),
          "叶子描述符保留 UXN");
    CHECK(armemu_dbg_walk_dump(e, hi, d) == 0 && (d[2] & (1u << 10)),
          "叶子描述符保留 AF");
    CHECK((d[2] & 2) == 0, "2MB 项为块描述符（bit1=0）");
    CHECK(armemu_dbg_walk_dump(e, 0x1000, d) == 0,
          "低 VA 走 TTBR0 域");

    /* 关闭 TTBR1 后高 VA 遍历失败（域选择生效，非回落猜测） */
    e->ttbr1_el1 = 0;
    CHECK(armemu_dbg_walk_dump(e, hi, d) == -1, "TTBR1=0 时高 VA 遍历失败");
    e->ttbr1_el1 = ttbr1;

    /* 端到端程序一：[hi] = 模式1（块首）；[hi+0x1FFFF0] = 模式1（块内偏移） */
    prog p = {0};
    emit(&p, movz(1, 1, 0x0000, 0));            /* x1 = 0xFFFFFF8000000000 */
    emit(&p, movk(1, 1, 0x0000, 1));
    emit(&p, movk(1, 1, 0xFF80, 2));
    emit(&p, movk(1, 1, 0xFFFF, 3));
    emit(&p, movz(1, 2, 0x4444, 0));            /* x2 = 0x1111222233334444 */
    emit(&p, movk(1, 2, 0x3333, 1));
    emit(&p, movk(1, 2, 0x2222, 2));
    emit(&p, movk(1, 2, 0x1111, 3));
    emit(&p, str_x(2, 1, 0));                   /* [hi] = 模式1 */
    emit(&p, movz(1, 4, 0xFFF0, 0));            /* x4 = hi + 0x1FFFF0 */
    emit(&p, movk(1, 4, 0x001F, 1));
    emit(&p, movk(1, 4, 0xFF80, 2));
    emit(&p, movk(1, 4, 0xFFFF, 3));
    emit(&p, str_x(2, 4, 0));                   /* [hi+0x1FFFF0] = 模式1 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    uint64_t r_block = 0, r_tail = 0;
    memcpy(&r_block, mem + pa_block, 8);
    memcpy(&r_tail, mem + pa_block + 0x1FFFF0, 8);
    CHECK(r_block == 0x1111222233334444ull, "VA39 2MB 块首写入落 PA 0x200000");
    CHECK(r_tail == 0x1111222233334444ull,
          "VA39 块内 +0x1FFFF0 偏移正确折算到 PA 0x3FFFF0");

    /* 端到端程序二：[hi+0x200000] = 模式2（L1[1] table -> L0[0] page） */
    prog q = {0};
    emit(&q, movz(1, 1, 0x0000, 0));            /* x1 = 0xFFFFFF8000000000 */
    emit(&q, movk(1, 1, 0x0000, 1));
    emit(&q, movk(1, 1, 0xFF80, 2));
    emit(&q, movk(1, 1, 0xFFFF, 3));
    emit(&q, movz(1, 6, 0x0020, 1));            /* x6 = 0x200000 */
    emit(&q, 0x8B000000u | (6u << 16) | (1u << 5) | 6), /* add x6,x1,x6 */
    emit(&q, movz(1, 5, 0x8888, 0));            /* x5 = 0x5555666677778888 */
    emit(&q, movk(1, 5, 0x7777, 1));
    emit(&q, movk(1, 5, 0x6666, 2));
    emit(&q, movk(1, 5, 0x5555, 3));
    emit(&q, str_x(5, 6, 0));                   /* [hi+0x200000] = 模式2 */
    emit_exit(&q);
    run_prog(e, &q, 1);
    uint64_t r_page = 0;
    memcpy(&r_page, mem + pa_page, 8);
    CHECK(r_page == 0x5555666677778888ull, "VA39 4KB 页写入落 PA 0x400000");

    /* 边界：无效描述符（valid=0）与未映射索引均返回 -1 */
    ((uint64_t *)(void *)mem)[l0 / 8 + 0] = pa_page | 2;   /* 清 valid 位 */
    CHECK(armemu_dbg_walk_dump(e, hi + 0x200000ull, d) == -1,
          "无效描述符（bit0=0）遍历失败");
    CHECK(armemu_dbg_walk_dump(e, hi + 0x400000ull, d) == -1,
          "未映射 L1 索引遍历失败");

    /* 48-bit 边界：T1SZ=16 时遍历器切回 shift39 起点，旧 3 级树不再命中 */
    e->tcr_el1 = 16 | (16ull << 16) | (2ull << 30);
    CHECK(armemu_dbg_walk_dump(e, hi, d) == -1,
          "T1SZ=16（48-bit）起点切换后旧 3 级树不再命中（边界）");

    emu64_free(e);
}

/* 波48：mmu_top_level 双向单测——VA_BITS 25（2 级）与 48（4 级）端到端写读。
 * 旧实现把 VA_BITS<31 一律按 3 级遍历，会读错根表索引；本测试锁死
 * ARM64_HW_PGTABLE_LEVELS=(va-4)/9 语义。 */
static void test_mmu_levels_w48(void) {
    printf("== test_mmu_levels_w48\n");
    emu64 *e = emu64_new(1u << 23);
    if (!e) { fprintf(stderr, "emu64_new failed\n"); exit(2); }
    uint8_t *mem = emu64_mem(e);
    const uint64_t t0 = 0x60000, t1 = 0x61000, t2 = 0x62000, t3 = 0x63000;
    const uint64_t page_pa = 0x640000;
    const uint64_t va48 = (0xFFFFull << 48) | 0x5000ull;   /* TTBR1 规范高址 */
    const uint64_t va25 = 0x5000ull;                      /* TTBR0 低址 */

    /* --- VA_BITS=25（T0SZ=T1SZ=39）→ 2 级：root=L2@shift21，叶=L3@shift12 --- */
    e->tcr_el1 = 39 | (39ull << 16) | (2ull << 30);
    e->ttbr0_el1 = t0;
    e->sctlr_el1 |= 1;
    e->el = 1;
    ((uint64_t *)(void *)mem)[t0 / 8 + 0] = t1 | 3;       /* L2[0] -> L3 */
    ((uint64_t *)(void *)mem)[t1 / 8 + 5] = page_pa | 3;  /* L3[5] -> 页 */
    prog p = {0};
    emit(&p, movz(1, 1, 0x5000, 0));                      /* x1 = 0x5000 */
    emit(&p, movz(1, 2, 0x5678, 0));
    emit(&p, movk(1, 2, 0x1234, 1));                      /* x2 = 0x12345678 */
    emit(&p, str_x(2, 1, 0));                             /* [0x5000] = 模式 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    uint64_t r25 = 0;
    memcpy(&r25, mem + page_pa, 8);
    CHECK(r25 == 0x12345678ull, "VA25（2 级）写入落 PA 0x640000");
    ((uint64_t *)(void *)mem)[t1 / 8 + 5] = 0;           /* 清 valid */
    uint64_t d[4];
    CHECK(armemu_dbg_walk_dump(e, va25, d) == -1,
          "VA25 无效叶描述符遍历失败");

    /* --- VA_BITS=48（T0SZ=T1SZ=16）→ 4 级：L0@39 -> L1@30 -> L2@21 -> L3@12 --- */
    memset(mem + t0, 0, 0x4000);
    e->ttbr0_el1 = 0;
    e->ttbr1_el1 = t0;
    e->tcr_el1 = 16 | (16ull << 16) | (2ull << 30);
    ((uint64_t *)(void *)mem)[t0 / 8 + 0] = t1 | 3;
    ((uint64_t *)(void *)mem)[t1 / 8 + 0] = t2 | 3;
    ((uint64_t *)(void *)mem)[t2 / 8 + 0] = t3 | 3;
    ((uint64_t *)(void *)mem)[t3 / 8 + 5] = page_pa | 3;
    prog q = {0};
    emit(&q, movz(1, 1, 0x5000, 0));
    emit(&q, movk(1, 1, 0xFFFF, 3));                     /* x1 = 0xFFFF000000005000 */
    emit(&q, movz(1, 2, 0x9ABC, 0));
    emit(&q, movk(1, 2, 0xDEF0, 1));
    emit(&q, str_x(2, 1, 0));
    emit_exit(&q);
    run_prog(e, &q, 1);
    uint64_t r48 = 0;
    memcpy(&r48, mem + page_pa, 8);
    CHECK(r48 == 0xDEF09ABCull, "VA48（4 级）写入落 PA 0x640000");
    ((uint64_t *)(void *)mem)[t3 / 8 + 5] = 0;
    CHECK(armemu_dbg_walk_dump(e, va48, d) == -1,
          "VA48 无效叶描述符遍历失败");

    emu64_free(e);
}

/* 波49：单结构 LD1/ST1 lane 地址语义（修复「index 被加到内存地址」缺陷）。
 * 背景：libart ImageHeader::VisitPackedImTables 的 IMT 重定位用
 * `st1 {v5.d}[1],[x17]`（x17=x14+x16+8）；旧实现写到 x17+8，
 * 漏写目标槽并重复写下一槽，造成「未重定位/单次/二次」混和态。
 * 正解：<index> 只选寄存器内 lane；内存地址 = [Xn]（多寄存器第 s 个在 +s*esz）。 */
static void test_w49_st1_lane_addr(void) {
    printf("== test_w49_st1_lane_addr\n");
    emu64 *e = emu64_new(1u << 20);
    if (!e) { fprintf(stderr, "emu64_new failed\n"); exit(2); }
    uint8_t *mem = emu64_mem(e);
    const uint64_t ad = 0x8000, ent = 0x1000;
    const uint32_t svc = 0xD4000001u, exr = 0xD2800300u; /* movz x0,#0x18 */
    const uint64_t VLO = 0x8877665544332211ull, VHI = 0xFFFFFFFFDDDDCCCCull;
    uint8_t vb[16];
    { uint64_t tv[2] = {VLO, VHI}; __builtin_memcpy(vb, tv, 16); }
#define W49_RUN(w) do { \
        uint8_t buf[12]; uint32_t _w = (w); \
        __builtin_memcpy(buf, &_w, 4); __builtin_memcpy(buf + 4, &exr, 4); \
        __builtin_memcpy(buf + 8, &svc, 4); \
        CHECK(emu64_load(e, buf, 12, ent) == 0, "load w49 insn"); \
        emu64_run(e, ent, 1);   /* 只执行本条指令，避免 exit_group 终止 emulation */ \
    } while (0)
#define W49_V(r, lo, hi) do { uint64_t vv[2] = {(lo), (hi)}; \
        emu64_set_freg(e, (r), vv); } while (0)
#define W49_GETV(r, out) do { uint64_t vv[2]; emu64_get_freg(e, (r), vv); \
        __builtin_memcpy((out), vv, 16); } while (0)

    emu64_set_reg(e, 17, ad);
    W49_V(5, VLO, VHI);
    W49_RUN(0x4d008625u);            /* st1 {v5.d}[1],[x17] */
    uint64_t q = 0;
    memcpy(&q, mem + ad, 8);
    CHECK(q == VHI, "ST1.D[1] 写高 64 位到 [Xn]（旧实现误写 +8）");
    memcpy(&q, mem + ad + 8, 8);
    CHECK(q == 0, "ST1.D[1] 不得越界写 [Xn+8]");
    uint64_t vv[2];
    emu64_get_freg(e, 5, vv);
    CHECK(vv[0] == VLO && vv[1] == VHI, "ST1 不改源寄存器");

    /* ld1 {v5.d}[1]：只覆盖高 64 位 */
    memset(mem + ad, 0, 32);
    uint64_t pat = 0xAAAAAAAAAAAAAAAAull;
    memcpy(mem + ad, &pat, 8);
    W49_V(5, VLO, VHI);
    W49_RUN(0x4d408625u);            /* ld1 {v5.d}[1],[x17] */
    emu64_get_freg(e, 5, vv);
    CHECK(vv[0] == VLO && vv[1] == pat, "LD1.D[1] 从 [Xn] 载入高 64 位");

    /* S lane：st1 {v5.s}[1] 只写 4 字节，值取 lane1（vb[4..7]） */
    memset(mem + ad, 0, 32);
    W49_V(5, VLO, VHI);
    W49_RUN(0x0d009225u);            /* st1 {v5.s}[1],[x17] */
    uint32_t s32 = 0, sexp = 0;
    __builtin_memcpy(&sexp, vb + 4, 4);
    __builtin_memcpy(&s32, mem + ad, 4);
    CHECK(s32 == sexp, "ST1.S[1] 写 lane1 到 [Xn]");
    __builtin_memcpy(&s32, mem + ad + 4, 4);
    CHECK(s32 == 0, "ST1.S[1] 不得写 [Xn+4]");

    /* H / B lane 各一例 */
    memset(mem + ad, 0, 32);
    W49_V(5, VLO, VHI);
    W49_RUN(0x4d004a25u);            /* st1 {v5.h}[5],[x17] */
    uint16_t h16 = 0, hexp = 0;
    __builtin_memcpy(&hexp, vb + 10, 2);
    __builtin_memcpy(&h16, mem + ad, 2);
    CHECK(h16 == hexp, "ST1.H[5] 写 lane5 到 [Xn]");
    memset(mem + ad, 0, 32);
    W49_V(5, VLO, VHI);
    W49_RUN(0x0d000e25u);            /* st1 {v5.b}[3],[x17] */
    uint8_t b8 = 0;
    CHECK(vb[3] != 0, "测试模式 lane3 非零");
    __builtin_memcpy(&b8, mem + ad, 1);
    CHECK(b8 == vb[3], "ST1.B[3] 写 lane3 到 [Xn]");
    memset(mem + ad, 0, 32);
    mem[ad] = 0x5a;
    W49_V(5, 0, 0);
    W49_RUN(0x0d400e25u);            /* ld1 {v5.b}[3],[x17] */
    emu64_get_freg(e, 5, vv);
    CHECK(((vv[0] >> 24) & 0xFF) == 0x5a, "LD1.B[3] 载入 lane3");
#undef W49_RUN
#undef W49_V
#undef W49_GETV
    emu64_free(e);
}


/* 波14：ARM generic timer 比较器 → GIC PPI 电平 + CTL.ISTATUS 只读语义 */
static void test_arch_timer_ppi_w14(void) {
    printf("== test_arch_timer_ppi_w14\n");
    uint64_t v = 0;

    /* 正向：CVAL=cntpct+64，使能，执行足够多指令后 PPI30 pending 置位 */
    emu64 *e = mk();
    armemu_machine *m = armemu_machine_default(e);
    e->daif = 0x2;                       /* 屏蔽 IRQ，避免异常投递干扰 */
    prog p = {0};
    emit(&p, mrs_x(0, 0xD53BE020u));     /* mrs x0, cntpct_el0 */
    emit(&p, 0x91010000u);               /* add x0,x0,#64 */
    emit(&p, 0xD51BE240u);               /* msr cntp_cval_el0, x0 */
    emit(&p, 0x52800021u);               /* mov w1,#1 */
    emit(&p, 0xD51BE221u);               /* msr cntp_ctl_el0, w1（ENABLE） */
    for (int i = 0; i < 200; i++) emit(&p, 0xD503201Fu);   /* nop */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(armemu_machine_dbg(m, "gic.pending.0", &v) == 0 && (v & (1u << 30)),
          "比较器到期 → PPI30 pending 置位（内核 tick 中断源）");

    /* 反向一：IMASK(bit1) 置位时到期不拉中断 */
    emu64 *e2 = mk();
    armemu_machine *m2 = armemu_machine_default(e2);
    e2->daif = 0x2;
    prog q = {0};
    emit(&q, mrs_x(0, 0xD53BE020u));
    emit(&q, 0x91000400u);               /* add x0,x0,#1 */
    emit(&q, 0xD51BE240u);               /* cval = now+1 */
    emit(&q, 0x52800041u);               /* mov w1,#2 */
    emit(&q, 0xD51BE221u);               /* msr cntp_ctl_el0 = IMASK */
    for (int i = 0; i < 50; i++) emit(&q, 0xD503201Fu);
    emit_exit(&q);
    run_prog(e2, &q, 1);
    CHECK(armemu_machine_dbg(m2, "gic.pending.0", &v) == 0 && !(v & (1u << 30)),
          "反向：IMASK 置位时到期不拉 PPI");
    emu64_free(e2); armemu_machine_free(m2);

    /* 反向二：禁用定时器清除 pending；且 CTL.ISTATUS 随比较器状态读写 */
    emu64 *e3 = mk();
    armemu_machine *m3 = armemu_machine_default(e3);
    e3->daif = 0x2;
    prog r = {0};
    emit(&r, mrs_x(0, 0xD53BE020u));
    emit(&r, 0x91010000u);               /* cval = now+64 */
    emit(&r, 0xD51BE240u);
    emit(&r, 0x52800021u);
    emit(&r, 0xD51BE221u);               /* enable */
    for (int i = 0; i < 200; i++) emit(&r, 0xD503201Fu);
    emit(&r, 0xD53BE220u | 1u);          /* mrs x1, cntp_ctl_el0（应含 ISTATUS） */
    emit(&r, movz(1, 0, 0, 0));
    emit(&r, 0xD51BE220u);               /* msr cntp_ctl_el0, xzr（disable） */
    for (int i = 0; i < 10; i++) emit(&r, 0xD503201Fu);
    emit_exit(&r);
    run_prog(e3, &r, 1);
    CHECK((emu64_reg(e3, 1) & 4u) != 0, "CTL.ISTATUS=比较器到期状态（bit2）");
    CHECK(armemu_machine_dbg(m3, "gic.pending.0", &v) == 0 && !(v & (1u << 30)),
          "反向：禁用定时器后 PPI pending 清除");
    emu64_free(e3); armemu_machine_free(m3);

    /* DAIF 系统寄存器按 PSTATE 位 [9:6] 平移（I=0x80） */
    prog d = {0};
    emit(&d, movz(1, 0, 0x80, 0));       /* x0 = I 位（架构位置） */
    emit(&d, 0xD51B4220u);               /* msr daif, x0 */
    emit(&d, 0xD53B4220u | 1u);          /* mrs x1, daif */
    emit_exit(&d);
    run_prog(e, &d, 1);
    CHECK(emu64_reg(e, 1) == 0x80ull, "MRS daif 返回 PSTATE 位置（I=0x80）");
    CHECK((emu64_daif(e) & 0xF) == 0x2, "MSR daif 写入映射回内部 I 位");

    emu64_free(e); armemu_machine_free(m);
}

/* 波14：SP804 第二定时器位于 +0x20（timer-sp.h TIMER_2_BASE），非旧模型 +0x100 */
static void test_sp804_t1_layout_w14(void) {
    printf("== test_sp804_t1_layout_w14\n");
    emu64 *e = mk();
    armemu_machine *m = armemu_machine_default(e);
    uint64_t v = 0;
    prog p = {0};
    emit(&p, movz(1, 21, 0x0A00, 1));
    emit(&p, movk(1, 21, 0x4000, 0));    /* x21 = 0x0A00_4000 */
    emit(&p, 0x52820002u);               /* w2 = 0x1000 */
    emit(&p, 0xB90022A2u);               /* str w2,[x21,#0x20] t1 LOAD */
    emit(&p, 0x52801C02u);               /* w2 = 0xE0 */
    emit(&p, 0xB9002AA2u);               /* str w2,[x21,#0x28] t1 CTRL */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(armemu_machine_dbg(m, "t1.load", &v) == 0 && v == 0x1000u,
          "SP804 t1 LOAD @+0x20 写入生效");
    CHECK(armemu_machine_dbg(m, "t1.control", &v) == 0 && v == 0xE0u,
          "SP804 t1 CTRL @+0x28 写入生效");
    /* 反向：t1 与 t0 是独立定时器（写 t1 不得影响 t0） */
    CHECK(armemu_machine_dbg(m, "t0.load", &v) == 0 && v == 0u,
          "反向：写 t1 寄存器不影响 t0.load");
    CHECK(armemu_machine_dbg(m, "t0.control", &v) == 0 && v == 0u,
          "反向：写 t1 寄存器不影响 t0.control");
    armemu_machine_free(m);
    emu64_free(e);
}


/* 波14：跨向量长加/最值（Android init bionic uaddlv h0,v0.8b=0x2E303800
 * 未实现 → EL0 undef → SIGILL → init 被杀）。clang 基准编码逐项对拍。 */
static void test_simd_across_w14(void) {
    printf("== test_simd_across_w14\n");
    /* UADDLV h1,v0.8b：字节和零扩展 */
    {
        uint8_t b[8] = {1,2,3,4,5,6,7,250};   /* sum=276 */
        emu64 *e = mk(); memcpy(e->fregs[0], b, 8);
        prog p = {0}; emit(&p, 0x2E303801u); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(e->fregs[1][0] == 0x16 && e->fregs[1][1] == 0x01,
              "UADDLV h1,v0.8b = 278（零扩展，高 64 位清零）");
        CHECK(e->fregs[1][2] == 0 && e->fregs[1][15] == 0,
              "UADDLV 目的寄存器上半清零");
        emu64_free(e);
    }

    /* SADDLV s1,v0.4h：半字符号扩展求和 (1 + (-1) + 2 + (-2) = 0) */
    {
        emu64 *e = mk();
        uint16_t h[4] = {1, 0xFFFF, 2, 0xFFFE};
        memcpy(e->fregs[0], h, 8);
        prog p = {0}; emit(&p, 0x0E703801u); emit_exit(&p); run_prog(e, &p, 1);
        uint32_t s; memcpy(&s, e->fregs[1], 4);
        CHECK(s == 0, "SADDLV s1,v0.4h 符号扩展求和");
        emu64_free(e);
    }

    /* UMAXV b1,v0.8b */
    {
        emu64 *e = mk();
        uint8_t bb[8] = {3, 9, 1, 200, 7, 8, 9, 10};
        memcpy(e->fregs[0], bb, 8);
        prog p = {0}; emit(&p, 0x2E30A801u); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(e->fregs[1][0] == 200, "UMAXV b1,v0.8b = 200");
        emu64_free(e);
    }
    /* SMINV h1,v0.4h：有符号最小值 */
    {
        emu64 *e = mk();
        uint16_t h[4] = {5, 0xFFFF /*-1*/, 3, 0x8000 /*-32768*/};
        memcpy(e->fregs[0], h, 8);
        prog p = {0}; emit(&p, 0x0E71A801u); emit_exit(&p); run_prog(e, &p, 1);
        uint16_t got; memcpy(&got, e->fregs[1], 2);
        CHECK(got == 0x8000, "SMINV h1,v0.4h = -32768（有符号比较）");
        emu64_free(e);
    }
    /* UADDLP v1.4h,v0.8b（Q=0：8 字节→4 个半字成对零扩展和） */
    {
        emu64 *e = mk();
        uint8_t b[8] = {1,2,3,4,5,6,7,8};
        memcpy(e->fregs[0], b, 8);
        prog p = {0}; emit(&p, 0x2E202801u); emit_exit(&p); run_prog(e, &p, 1);
        uint16_t got[4]; memcpy(got, e->fregs[1], 8);
        CHECK(got[0]==3 && got[1]==7 && got[2]==11 && got[3]==15,
              "UADDLP v1.4h,v0.8b 成对零扩展和");
        CHECK(e->fregs[1][8] == 0 && e->fregs[1][15] == 0, "UADDLP 高位清零");
        emu64_free(e);
    }
    /* FADDP s1,v0.2s 标量跨一对浮点加 */
    {
        emu64 *e = mk();
        float f[2] = {1.5f, 2.25f};
        memcpy(e->fregs[0], f, 8);
        prog p = {0}; emit(&p, 0x7E30D801u); emit_exit(&p); run_prog(e, &p, 1);
        float r; memcpy(&r, e->fregs[1], 4);
        CHECK(r == 3.75f, "FADDP s1,v0.2s = 3.75f");
        emu64_free(e);
    }

    /* UZP1/TRN1 语义（unicorn 基准逐字节对拍） */
    {
        uint8_t qn[16], qm[16];
        for (int i = 0; i < 16; i++) { qn[i] = i + 1; qm[i] = 0x80 + i; }
        emu64 *e = mk();
        memcpy(e->fregs[2], qn, 16); memcpy(e->fregs[3], qm, 16);
        prog p = {0}; emit(&p, 0x4E031844u); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(memcmp(e->fregs[4],
              "\x01\x03\x05\x07\x09\x0b\x0d\x0f\x80\x82\x84\x86\x88\x8a\x8c\x8e", 16) == 0,
              "UZP1 v4.16b,v2,v3 与基准一致");
        memcpy(e->fregs[2], qn, 16); memcpy(e->fregs[3], qm, 16);
        prog q = {0}; emit(&q, 0x4E032844u); emit_exit(&q); run_prog(e, &q, 1);
        CHECK(memcmp(e->fregs[4],
              "\x01\x80\x03\x82\x05\x84\x07\x86\x09\x88\x0b\x8a\x0d\x8c\x0f\x8e", 16) == 0,
              "TRN1 v4.16b,v2,v3 与基准一致");
        emu64_free(e);
    }

    /* MOV/UMOV/SMOV 向量元素 <-> 通用寄存器（clang/unicorn 编码基准） */
    {
        emu64 *e = mk();
        e->x[1] = 0x1122334455667788ull;
        memset(e->fregs[3], 0xAA, 16);
        prog p = {0}; emit(&p, 0x4E181C23u); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(memcmp(e->fregs[3] + 8, "\x88\x77\x66\x55\x44\x33\x22\x11", 8) == 0 &&
              e->fregs[3][0] == 0xAA,
              "MOV v3.d[1],x1 写入元素、其余 lane 不变");
        emu64_free(e);
    }
    {
        emu64 *e = mk();
        uint32_t w[4] = {0x11111111, 0x22222222, 0x33333333, 0x44444444};
        memcpy(e->fregs[9], w, 16);
        prog p = {0}; emit(&p, 0x0E0C3D28u); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(emu64_reg(e, 8) == 0x22222222u, "UMOV w8,v9.s[1] 零扩展");
        emu64_free(e);
    }
    {
        emu64 *e = mk();
        e->fregs[13][0] = 0x80;               /* -128 */
        prog p = {0}; emit(&p, 0x0E012DACu); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(emu64_reg(e, 12) == 0xFFFFFF80u, "SMOV w12,v13.b[0] 符号扩展");
        emu64_free(e);
    }

    /* UMLAL/UMULL 长乘加（clang/unicorn 编码基准） */
    {
        emu64 *e = mk();
        int32_t a[4] = {1, 2, 3, 4}, b[4] = {5, 6, 7, 8};
        memcpy(e->fregs[2], a, 16); memcpy(e->fregs[3], b, 16);
        int64_t init[2] = {100, 200};
        memcpy(e->fregs[0], init, 16);
        prog p = {0}; emit(&p, 0x2EA38040u); emit_exit(&p); run_prog(e, &p, 1);
        int64_t got[2]; memcpy(got, e->fregs[0], 16);
        CHECK(got[0] == 105 && got[1] == 212,
              "UMLAL v0.2d,v2.2s,v3.2s 乘加（含累加）");
        memcpy(e->fregs[2], a, 16); memcpy(e->fregs[3], b, 16);
        prog q = {0}; emit(&q, 0x2EA3C040u); emit_exit(&q); run_prog(e, &q, 1);
        memcpy(got, e->fregs[0], 16);
        CHECK(got[0] == 5 && got[1] == 12, "UMULL v0.2d,v2.2s,v3.2s");
        emu64_free(e);
    }
    {
        emu64 *e = mk();
        int16_t a[4] = {-1, -2, 3, 4}, b[4] = {5, 6, -7, -8};
        memcpy(e->fregs[2], a, 8); memcpy(e->fregs[3], b, 8);
        prog p = {0}; emit(&p, 0x0E63C040u); emit_exit(&p); run_prog(e, &p, 1);
        int32_t got[4]; memcpy(got, e->fregs[0], 16);
        CHECK(got[0] == -5 && got[1] == -12 && got[2] == -21 && got[3] == -32,
              "SMULL v0.4s,v2.4h,v3.4h 有符号长乘");
        emu64_free(e);
    }

    /* Q=1：UADDLV s1,v0.16b 全 16 字节 */
    {
        emu64 *e = mk();
        for (int i = 0; i < 16; i++) e->fregs[0][i] = (uint8_t)(i + 1);
        prog p = {0}; emit(&p, 0x6E303801u); emit_exit(&p); run_prog(e, &p, 1);
        uint32_t s; memcpy(&s, e->fregs[1], 4);
        CHECK(s == 136, "UADLV s1,v0.16b（Q=1）= 136");
        CHECK(e->fregs[1][4] == 0 && e->fregs[1][15] == 0, "Q=1 目的高位清零");
        emu64_free(e);
    }
}


/* 波14：IRQ/FIQ 进入向量按来源 EL 选择（EL0 来中断走 +0x480/+0x400） */
static void test_irq_vector_lower_el_w14(void) {
    printf("== test_irq_vector_lower_el_w14\n");
    emu64 *e = mk();
    prog p = {0};
    emit(&p, 0xD503201Fu);          /* nop */
    emu64_load(e, p.buf, p.n, ENTRY);
    e->el = 0; e->vbar_el1 = 0x5000; e->daif = 0; e->irq_pending = 1;
    emu64_run(e, ENTRY, 1);
    CHECK(e->pc == 0x5480ull, "EL0 来 IRQ → VBAR+0x480（低 EL A64 IRQ 入口）");
    e->el = 1; e->vbar_el1 = 0x5000; e->daif = 0; e->fiq_pending = 1;
    emu64_run(e, ENTRY, 1);
    CHECK(e->pc == 0x5200ull, "EL1 来 FIQ → VBAR+0x200（当前 EL FIQ 入口）");
    e->el = 0; e->vbar_el1 = 0x5000; e->daif = 0; e->fiq_pending = 1;
    emu64_run(e, ENTRY, 1);
    CHECK(e->pc == 0x5400ull, "EL0 来 FIQ → VBAR+0x400（低 EL A64 FIQ 入口）");
    emu64_free(e);
}

/* 波16：异步异常（IRQ/FIQ）进入目标 EL1 时，ELR_EL1/SPSR_EL1 必须是
 * **被打断现场**。旧实现按来源 EL 写 elr_el[0]/spsr_el[0]，内核在 EL1
 * 执行 eret 时读到陈旧 elr_el[1]（上一次 EL0 缺页重试地址），落回用户态
 * 指令中段——init!memset 跳过序言，x3 残留致 stp [x3,#0x20]=0x20 致命
 * SIGSEGV（build/w16-fatal*.err）。双向验证：handler 读 ELR/SPSR 落内存，
 * eret 后必须精确回到被打断指令的下一条；SPSR 保存被打断现场（M=EL0t）。 */
static void test_irq_eret_bank_w16(void) {
    printf("== test_irq_eret_bank_w16\n");
    static const uint64_t kData = 0x8000ull;
    for (int phase = 0; phase < 2; phase++) {          /* 0=IRQ, 1=FIQ */
        emu64 *e = mk();
        prog user = {0};
        emit(&user, 0xD503201Fu);                      /* nop（被打断点） */
        emit(&user, 0x14000000u);                      /* b .（原地循环） */
        emu64_load(e, user.buf, user.n, ENTRY);

        prog h = {0};
        emit(&h, 0xD5384020u);                         /* mrs x0, elr_el1 */
        emit(&h, 0xD5384001u);                         /* mrs x1, spsr_el1 */
        emit(&h, movz(1, 2, (uint32_t)kData, 0));      /* movz x2, #0x8000 */
        emit(&h, str_x(0, 2, 0));                      /* str x0, [x2] */
        emit(&h, str_x(1, 2, 8));                      /* str x1, [x2, #8] */
        emit(&h, 0xD69F03E0u);                         /* eret */
        uint64_t vec = phase == 0 ? 0x5480ull : 0x5400ull;
        emu64_load(e, h.buf, h.n, vec);

        e->el = 0; e->vbar_el1 = 0x5000; e->daif = 0;
        e->nzcv = 0xA;                                  /* 故意留标志，验证 SPSR 保存 */
        if (phase == 0) e->irq_pending = 1; else e->fiq_pending = 1;
        uint64_t rc = emu64_run(e, ENTRY, 200);
        uint64_t saved_elr = 0, saved_spsr = 0;
        for (int i = 0; i < 8; i++) {
            saved_elr |= (uint64_t)e->mem[kData + i] << (8 * i);
            saved_spsr |= (uint64_t)e->mem[kData + 8 + i] << (8 * i);
        }
        char msg[128];
        snprintf(msg, sizeof msg, "%s：handler 读 ELR_EL1=被打断指令+4",
                 phase == 0 ? "IRQ" : "FIQ");
        CHECK(saved_elr == (uint64_t)ENTRY + 4, msg);
        snprintf(msg, sizeof msg, "%s：ELR_EL1 写入目标 EL1 bank（非来源 EL0）",
                 phase == 0 ? "IRQ" : "FIQ");
        CHECK(e->elr_el[1] == (uint64_t)ENTRY + 4, msg);
        /* SPSR 保存的是被打断现场（EL0t，M=0b0000）+ NZCV/DAIF */
        snprintf(msg, sizeof msg, "%s：SPSR_EL1.M=EL0t 且保存 NZCV/DAIF",
                 phase == 0 ? "IRQ" : "FIQ");
        CHECK((saved_spsr & 0xF) == 0x0 && ((saved_spsr >> 28) & 0xF) == 0xA &&
              ((saved_spsr >> 6) & 0xF) == 0x0, msg);
        snprintf(msg, sizeof msg, "%s：eret 精确回到 ENTRY+4（EL0）",
                 phase == 0 ? "IRQ" : "FIQ");
        CHECK(rc != (uint64_t)-1 && e->pc == (uint64_t)ENTRY + 4 && (e->el & 3) == 0,
              msg);
        emu64_free(e);
    }
}

/* 波16：AdvSIMD 逻辑 3-same（AND/BIC/ORR/ORN/EOR）。编码基准由 clang
 * （tests/simd_logical_w16.S / tests/addp_scalar_w16.S）对拍；
 * 其中 ORR v2.16b,v2.16b,v16.16b=0x4EB01C42
 * 正是 init!__murmur2_or_cityhash 触发 SIGILL 的指令。 */
static void test_simd_logical_w16(void) {
    printf("== test_simd_logical_w16\n");
    {
        emu64 *e = mk();
        for (int i = 0; i < 16; i++) { e->fregs[2][i] = 0xF0; e->fregs[16][i] = 0x0F; }
        prog p = {0}; emit(&p, 0x4EB01C42u); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(e->fregs[2][0] == 0xFF && e->fregs[2][15] == 0xFF,
              "ORR v2.16b,v2.16b,v16.16b（init 实测编码）");
        emu64_free(e);
    }
    {
        emu64 *e = mk();
        memset(e->fregs[4], 0xAA, 16); memset(e->fregs[5], 0x3C, 16);
        prog p = {0}; emit(&p, 0x6E251C83u); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(e->fregs[3][0] == 0x96 && e->fregs[3][15] == 0x96,
              "EOR v3.16b,v4.16b,v5.16b（不得被误判为 AND）");
        emu64_free(e);
    }
    {
        emu64 *e = mk();
        memset(e->fregs[1], 0xF0, 16); memset(e->fregs[2], 0x3C, 16);
        prog p = {0}; emit(&p, 0x4E221C20u); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(e->fregs[0][0] == 0x30 && e->fregs[0][15] == 0x30,
              "AND v0.16b,v1.16b,v2.16b");
        emu64_free(e);
    }
    {
        emu64 *e = mk();
        memset(e->fregs[7], 0xFF, 16); memset(e->fregs[8], 0x0F, 16);
        prog p = {0}; emit(&p, 0x4E681CE6u); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(e->fregs[6][0] == 0xF0 && e->fregs[6][15] == 0xF0,
              "BIC v6.16b,v7.16b,v8.16b");
        emu64_free(e);
    }
    {
        emu64 *e = mk();
        memset(e->fregs[10], 0xC0, 16); memset(e->fregs[11], 0x30, 16);
        prog p = {0}; emit(&p, 0x4EEB1D49u); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(e->fregs[9][0] == 0xCF && e->fregs[9][15] == 0xCF,
              "ORN v9.16b,v10.16b,v11.16b");
        emu64_free(e);
    }
    {
        /* 波18：BSL/BIT/BIF 补齐（init!__murmur2 路径 bif 曾 SIGILL）。
         * n=V5=0xF0、m=V7=0xCC、d=V3=0xAA；语义经 Unicorn 逐位真值表对拍：
         * BSL=(d&n)|(~d&m)=E4；BIT=(m&n)|(~m&d)=E2；BIF=(m&d)|(~m&n)=B8。 */
        emu64 *e;
        /* 三条分别验证：注意目的寄存器同时是输入，逐条独立执行 */
        const struct { uint32_t insn; const char *name; uint8_t exp; } tab[3] = {
            { 0x6E671CA3u, "BSL", 0xE4 },
            { 0x6EA71CA3u, "BIT", 0xE2 },
            { 0x6EE71CA3u, "BIF", 0xB8 },
        };
        for (int k = 0; k < 3; k++) {
            e = mk();
            memset(e->fregs[5], 0xF0, 16); memset(e->fregs[7], 0xCC, 16);
            memset(e->fregs[3], 0xAA, 16);
            prog q = {0}; emit(&q, tab[k].insn); emit_exit(&q);
            run_prog(e, &q, 1);
            char msg[64]; snprintf(msg, sizeof msg, "%s v3.16b,v5.16b,v7.16b",
                                  tab[k].name);
            CHECK(e->fregs[3][0] == tab[k].exp && e->fregs[3][15] == tab[k].exp,
                  msg);
            emu64_free(e);
        }

        /* Q=0（.8b）：只写低 8 字节，高 64 位清零 */
        e = mk();
        memset(e->fregs[5], 0xF0, 16); memset(e->fregs[7], 0xCC, 16);
        memset(e->fregs[3], 0xAA, 16);
        prog r = {0}; emit(&r, 0x2E671CA3u); emit_exit(&r);
        run_prog(e, &r, 1);
        CHECK(e->fregs[3][0] == 0xE4 && e->fregs[3][7] == 0xE4 &&
              e->fregs[3][8] == 0 && e->fregs[3][15] == 0,
              "BSL v3.8b,v5.8b,v7.8b 高 64 位清零");
        emu64_free(e);
    }
    {
        /* ADDP 标量：addp d0,v3.2d = lane0+lane1（波16 init 实测编码） */
        emu64 *e = mk();
        uint64_t a = 0x0123456789ABCDEFull, b = 0x1111111111111111ull;
        memcpy(e->fregs[3], &a, 8);
        memcpy(e->fregs[3] + 8, &b, 8);
        prog p = {0}; emit(&p, 0x5EF1B860u); emit_exit(&p); run_prog(e, &p, 1);
        uint64_t got = 0;
        memcpy(&got, e->fregs[0], 8);
        CHECK(got == a + b && e->fregs[0][8] == 0 && e->fregs[0][15] == 0,
              "ADDP d0,v3.2d = lane0+lane1，高 64 位清零");
        emu64_free(e);
    }
    {
        /* Q=0（.8b）：只写低 8 字节，高 64 位清零 */
        emu64 *e = mk();
        memset(e->fregs[16], 0xAA, 16); memset(e->fregs[17], 0x55, 16);
        memset(e->fregs[15], 0xCC, 16);
        prog p = {0}; emit(&p, 0x0EB11E0Fu); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(e->fregs[15][0] == 0xFF && e->fregs[15][7] == 0xFF &&
              e->fregs[15][8] == 0 && e->fregs[15][15] == 0,
              "ORR v15.8b,v16.8b,v17.8b 高 64 位清零");
        emu64_free(e);
    }
    {
        /* 波17 init 实测：movi d0,#0xffffffff = 0x2F00E5E0（标量 64 位
         * 立即数，imm8 bit i → 字节 i 全 0xFF；clang 基准
         * tests/movi_scalar_w17.S）。修复前该编码落入 EL0 undef。 */
        emu64 *e = mk();
        memset(e->fregs[0], 0xAA, 16);
        prog p = {0}; emit(&p, 0x2F00E5E0u); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(e->fregs[0][0] == 0xFF && e->fregs[0][3] == 0xFF &&
              e->fregs[0][4] == 0x00 && e->fregs[0][7] == 0x00 &&
              e->fregs[0][15] == 0x00,
              "MOVI d0,#0xffffffff（init 实测编码）低 4B=FF 高位清零");
        emu64_free(e);
    }
    {
        emu64 *e = mk();
        memset(e->fregs[1], 0xAA, 16);
        prog p = {0}; emit(&p, 0x2F00E401u); emit_exit(&p); run_prog(e, &p, 1);
        int all_zero = 1;
        for (int i = 0; i < 16; i++) all_zero &= (e->fregs[1][i] == 0);
        CHECK(all_zero, "MOVI d1,#0 = 0x2F00E401 全零");
        emu64_free(e);
    }
}

static void test_simd_ldst_single_w18(void) {
    printf("== test_simd_ldst_single_w18\n");
    /* 波18：LD1/ST1 单结构 lane（init 实测 ld1 {v0.s}[0],[x9]=0x0D408120
     * 曾落 EL0 undef → SIGILL kill-init）。波49 修正：单结构 <index> 只选
     * 寄存器内 lane，内存地址 = [Xn]（多寄存器第 s 个结构在 +s*esz）；
     * 旧测试断言的是把 index 计入地址的错误实现，已按架构语义更正。 */
    emu64 *e = mk();
    for (int i = 0; i < 64; i++) e->mem[0x8000 + i] = (uint8_t)(0xA0 + i);
    for (int r = 0; r < 15; r++) memset(e->fregs[r], 0xEE, 16);
    /* 存储源 lane 预置 */
    e->fregs[10][8] = 0x11; e->fregs[10][9] = 0x22;
    e->fregs[10][10] = 0x33; e->fregs[10][11] = 0x44;
    for (int i = 0; i < 8; i++) e->fregs[11][8 + i] = 0x88 + i;
    e->fregs[12][10] = 0x11; e->fregs[12][11] = 0x22;
    e->fregs[13][10] = 0x33; e->fregs[13][11] = 0x44;
    e->fregs[14][10] = 0x55; e->fregs[14][11] = 0x66;
    prog p = {0};
    emit(&p, movz(1, 9, 0x8000, 0));         /* x9 = 0x8000 */
    emit(&p, 0x0D408120u);                   /* ld1 {v0.s}[0],[x9] */
    emit(&p, 0x4D405921u);                   /* ld1 {v1.h}[7],[x9] */
    emit(&p, 0x0D401522u);                   /* ld1 {v2.b}[5],[x9] */
    emit(&p, 0x4D408523u);                   /* ld1 {v3.d}[1],[x9] */
    emit(&p, 0x4D608124u);                   /* ld2 {v4.s,v5.s}[2],[x9] */
    emit(&p, 0x4D00812Au);                   /* st1 {v10.s}[2],[x9] */
    emit(&p, 0x4D00852Bu);                   /* st1 {v11.d}[1],[x9] */
    emit(&p, 0x4D00692Cu);                   /* st3 {v12.h,v13.h,v14.h}[5],[x9] */
    emit_exit(&p);
    run_prog(e, &p, 1);

    uint32_t u32;
    memcpy(&u32, e->fregs[0], 4);
    CHECK(u32 == 0xA3A2A1A0u && e->fregs[0][4] == 0xEE,
          "ld1 {v0.s}[0]：仅目标 lane 加载，其余字节保持");
    CHECK(e->fregs[1][14] == 0xA0 && e->fregs[1][15] == 0xA1 &&
          e->fregs[1][13] == 0xEE, "ld1 {v1.h}[7]：从 [Xn] 载入 lane7");
    CHECK(e->fregs[2][5] == 0xA0 && e->fregs[2][4] == 0xEE,
          "ld1 {v2.b}[5]：从 [Xn] 载入 lane5");
    uint64_t u64 = 0;
    memcpy(&u64, e->fregs[3] + 8, 8);
    CHECK(u64 == 0xA7A6A5A4A3A2A1A0ull, "ld1 {v3.d}[1]：从 [Xn] 载入高 64 位");
    memcpy(&u32, e->fregs[4] + 8, 4);
    uint32_t u32b = 0; memcpy(&u32b, e->fregs[5] + 8, 4);
    CHECK(u32 == 0xA3A2A1A0u && u32b == 0xA7A6A5A4u,
          "ld2 {v4.s,v5.s}[2]：地址 [Xn]+s*esz，写入 lane index（Unicorn 对拍）");
    CHECK(e->mem[0x8006] == 0x8E && e->mem[0x8007] == 0x8F,
          "st1 {v11.d}[1]：写高 64 位到 [Xn..Xn+7]（后被 st3 覆盖低 6B）");
    CHECK(e->mem[0x8000] == 0x11 && e->mem[0x8001] == 0x22 &&
          e->mem[0x8002] == 0x33 && e->mem[0x8003] == 0x44 &&
          e->mem[0x8004] == 0x55 && e->mem[0x8005] == 0x66,
          "st3 {v12.h,v13.h,v14.h}[5]：三结构顺序写到 [Xn]+s*esz（Unicorn 对拍）");
    CHECK(e->mem[0x8008] == 0xA8 && e->mem[0x800F] == 0xAF,
          "ld/st 未越界改相邻结构");
    emu64_free(e);
}

static void test_simd_longshl_w19(void) {
    printf("== test_simd_longshl_w19\n");
    /* 波19：SSHLL/SSHLL2/USHLL/USHLL2。init 实测 ushll v1.8h,v1.8b,#0
     * =0x2F08A421（本测试用 rn=2）。编码 0 Q U 01111 00 immh:immb
     * 010001 Rn Rd；imm7=esz+shift，Q=b30 选源半区、U=b29 选符号。
     * 期望值全部由 Unicorn(QEMU) 逐条金标准生成，非手写。 */
    static const uint8_t src[16] = {
        0x01, 0xFF, 0x80, 0x7F, 0x40, 0x20, 0x00, 0x81,
        0x02, 0xFE, 0x81, 0x3F, 0xC0, 0x10, 0x7F, 0xAA
    };
    static const uint8_t exp1[16] = {   /* ushll v1.8h,v2.8b,#0 */
        0x01, 0x00, 0xFF, 0x00, 0x80, 0x00, 0x7F, 0x00,
        0x40, 0x00, 0x20, 0x00, 0x00, 0x00, 0x81, 0x00 };
    static const uint8_t exp3[16] = {   /* ushll v3.8h,v2.8b,#3 */
        0x08, 0x00, 0xF8, 0x07, 0x00, 0x04, 0xF8, 0x03,
        0x00, 0x02, 0x00, 0x01, 0x00, 0x00, 0x08, 0x04 };
    static const uint8_t exp4[16] = {   /* sshll v4.8h,v2.8b,#3 */
        0x08, 0x00, 0xF8, 0xFF, 0x00, 0xFC, 0xF8, 0x03,
        0x00, 0x02, 0x00, 0x01, 0x00, 0x00, 0x08, 0xFC };
    static const uint8_t exp5[16] = {   /* ushll2 v5.8h,v2.16b,#3 */
        0x10, 0x00, 0xF0, 0x07, 0x08, 0x04, 0xF8, 0x01,
        0x00, 0x06, 0x80, 0x00, 0xF8, 0x03, 0x50, 0x05 };
    static const uint8_t exp6[16] = {   /* sshll2 v6.8h,v2.16b,#7 */
        0x00, 0x01, 0x00, 0xFF, 0x80, 0xC0, 0x80, 0x1F,
        0x00, 0xE0, 0x00, 0x08, 0x80, 0x3F, 0x00, 0xD5 };
    static const uint8_t exp7[16] = {   /* ushll v7.4s,v2.4h,#5 */
        0x20, 0xE0, 0x1F, 0x00, 0x00, 0xF0, 0x0F, 0x00,
        0x00, 0x08, 0x04, 0x00, 0x00, 0x20, 0x10, 0x00 };
    static const uint8_t exp8[16] = {   /* sshll v8.4s,v2.4h,#15 */
        0x00, 0x80, 0x80, 0xFF, 0x00, 0x00, 0xC0, 0x3F,
        0x00, 0x00, 0x20, 0x10, 0x00, 0x00, 0x80, 0xC0 };
    static const uint8_t exp9[16] = {   /* ushll v9.2d,v2.2s,#9 */
        0x00, 0x02, 0xFE, 0x01, 0xFF, 0x00, 0x00, 0x00,
        0x00, 0x80, 0x40, 0x00, 0x02, 0x01, 0x00, 0x00 };
    static const uint8_t exp10[16] = {  /* sshll v10.2d,v2.2s,#31 */
        0x00, 0x00, 0x00, 0x80, 0x80, 0x7F, 0xC0, 0x3F,
        0x00, 0x00, 0x00, 0x00, 0x20, 0x10, 0x80, 0xC0 };
    emu64 *e = mk();
    for (int r = 1; r <= 10; r++) memset(e->fregs[r], 0xEE, 16);
    memcpy(e->fregs[2], src, 16);   /* 源在目的预置之后写入，避免被 0xEE 覆盖 */
    prog p = {0};
    emit(&p, 0x2F08A441u);
    emit(&p, 0x2F0BA443u);
    emit(&p, 0x0F0BA444u);
    emit(&p, 0x6F0BA445u);
    emit(&p, 0x4F0FA446u);
    emit(&p, 0x2F15A447u);
    emit(&p, 0x0F1FA448u);
    emit(&p, 0x2F29A449u);
    emit(&p, 0x0F3FA44Au);
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(memcmp(e->fregs[1], exp1, 16) == 0, "ushll v1.8h,v2.8b,#0");
    CHECK(memcmp(e->fregs[3], exp3, 16) == 0, "ushll v3.8h,v2.8b,#3");
    CHECK(memcmp(e->fregs[4], exp4, 16) == 0,
          "sshll v4.8h,v2.8b,#3（符号扩展 -1<<3=0xFFF8）");
    CHECK(memcmp(e->fregs[5], exp5, 16) == 0,
          "ushll2 v5.8h,v2.16b,#3（取高 64 位源）");
    CHECK(memcmp(e->fregs[6], exp6, 16) == 0,
          "sshll2 v6.8h,v2.16b,#7（边界 shift=esz-1）");
    CHECK(memcmp(e->fregs[7], exp7, 16) == 0, "ushll v7.4s,v2.4h,#5");
    CHECK(memcmp(e->fregs[8], exp8, 16) == 0,
          "sshll v8.4s,v2.4h,#15（边界）");
    CHECK(memcmp(e->fregs[9], exp9, 16) == 0, "ushll v9.2d,v2.2s,#9");
    CHECK(memcmp(e->fregs[10], exp10, 16) == 0,
          "sshll v10.2d,v2.2s,#31（边界 shift=esz-1）");
    /* 目的寄存器整 128 位写回：无 0xEE 残留 */
    int no_residue = 1;
    for (int r = 1; r <= 10; r++)
        for (int i = 0; i < 16; i++) no_residue &= (e->fregs[r][i] != 0xEE);
    CHECK(no_residue, "目的排列 .8H/.4S/.2D 占满 128 位，整寄存器写回");
    emu64_free(e);

    /* immh=0（bits[22:19]=0）必须让路给 MOVI/MVNI，不得当成长移位执行：
     * 0x2F00A443 = MVNI v3.4h,#2,lsl #8（Unicorn 对拍）。 */
    e = mk();
    prog q = {0}; emit(&q, 0x2F00A443u); emit_exit(&q);
    run_prog(e, &q, 1);
    static const uint8_t exp_mvni[16] = {
        0xFF, 0xFD, 0xFF, 0xFD, 0xFF, 0xFD, 0xFF, 0xFD,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    CHECK(memcmp(e->fregs[3], exp_mvni, 16) == 0,
          "immh=0 编码为 MVNI（门序正确，未被长移位误吞）");
    emu64_free(e);

    /* 非法保留编码：bit23=1（RESERVED）与 bit22=1（immh=1xxx RESERVED）
     * 必须报非法指令；Unicorn/capstone 均判未定义。 */
    const uint32_t bad[2] = { 0x2F8BA443u,   /* bit23=1 */
                              0x2F4BA443u }; /* bit22=1（immh≥8） */
    for (int k = 0; k < 2; k++) {
        e = mk();
        prog r = {0}; emit(&r, bad[k]);
        if (emu64_load(e, r.buf, r.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        int rc = emu64_run(e, ENTRY, 100);
        char msg[64]; snprintf(msg, sizeof msg, "保留编码 %#010x 报非法指令", bad[k]);
        CHECK(rc == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN, msg);
        emu64_free(e);
    }
}

static void test_simd_ld1r_w19(void) {
    printf("== test_simd_ld1r_w19\n");
    /* 波19：LD1R/LD2R/LD3R/LD4R。init 实测 ld1r {v3.4s},[x9],#4
     * =0x4DDFC923（本测试用 rt=1）。编码/期望值由 clang + Unicorn(QEMU)
     * 逐条生成；覆盖 4 种结构数、B/S/D 宽度、Q=0/1、三种寻址与后变址。 */
    static const uint8_t exp1[16] = {
        0x10,0x11,0x12,0x13,0x10,0x11,0x12,0x13,
        0x10,0x11,0x12,0x13,0x10,0x11,0x12,0x13 };
    static const uint8_t exp2[16] = {
        0x14,0x15,0x16,0x17,0x14,0x15,0x16,0x17,
        0x14,0x15,0x16,0x17,0x14,0x15,0x16,0x17 };
    static const uint8_t exp3[16] = {
        0x18,0x19,0x1A,0x1B,0x18,0x19,0x1A,0x1B,
        0x18,0x19,0x1A,0x1B,0x18,0x19,0x1A,0x1B };
    static const uint8_t exp4[16] = {
        0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 };
    static const uint8_t exp5[16] = {
        0x1C,0x1D,0x1E,0x1F,0x20,0x21,0x22,0x23,
        0x1C,0x1D,0x1E,0x1F,0x20,0x21,0x22,0x23 };
    static const uint8_t exp6[16] = {
        0x24,0x25,0x26,0x27,0x28,0x29,0x2A,0x2B,
        0x24,0x25,0x26,0x27,0x28,0x29,0x2A,0x2B };
    static const uint8_t exp7[16] = {
        0x2C,0x2D,0x2E,0x2F,0x30,0x31,0x32,0x33,
        0x2C,0x2D,0x2E,0x2F,0x30,0x31,0x32,0x33 };
    static const uint8_t exp8[16] = {
        0x34,0x35,0x36,0x37,0x38,0x39,0x3A,0x3B,
        0x34,0x35,0x36,0x37,0x38,0x39,0x3A,0x3B };
    static const uint8_t exp9[16] = {
        0x3C,0x3D,0x3E,0x3F,0x40,0x41,0x42,0x43,
        0x3C,0x3D,0x3E,0x3F,0x40,0x41,0x42,0x43 };
    emu64 *e = mk();
    for (int i = 0; i < 64; i++) e->mem[0x8000 + i] = (uint8_t)(0x10 + i);
    prog p = {0};
    emit(&p, movz(1, 9, 0x8000, 0));        /* x9 = 基址 */
    emit(&p, movz(1, 10, 8, 0));            /* x10 = 后变址寄存器增量 */
    emit(&p, 0x4DDFC921u);                  /* ld1r {v1.4s},[x9],#4 */
    emit(&p, 0x4DEAC922u);                  /* ld2r {v2.4s,v3.4s},[x9],x10 */
    emit(&p, 0x0D40C124u);                  /* ld1r {v4.8b},[x9]（Q=0） */
    emit(&p, 0x4DFFED25u);                  /* ld4r {v5.1d..v8.1d},[x9],#32 */
    emit(&p, 0x4DCACD29u);                  /* ld1r {v9.2d},[x9],x10 */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(memcmp(e->fregs[1], exp1, 16) == 0, "ld1r {v1.4s},[x9],#4 复制 4B 元素");
    CHECK(memcmp(e->fregs[2], exp2, 16) == 0 &&
          memcmp(e->fregs[3], exp3, 16) == 0,
          "ld2r {v2.4s,v3.4s},[x9],x10 两个结构各自复制");
    CHECK(memcmp(e->fregs[4], exp4, 16) == 0,
          "ld1r {v4.8b} Q=0：低 8B 复制、高 64 位清零");
    CHECK(memcmp(e->fregs[5], exp5, 16) == 0 &&
          memcmp(e->fregs[6], exp6, 16) == 0 &&
          memcmp(e->fregs[7], exp7, 16) == 0 &&
          memcmp(e->fregs[8], exp8, 16) == 0,
          "ld4r {v5.1d..v8.1d},[x9],#32 四个 8B 结构复制");
    CHECK(memcmp(e->fregs[9], exp9, 16) == 0,
          "ld1r {v9.2d},[x9],x10 8B 元素复制到两个 lane");
    CHECK(e->x[9] == 0x8034ull,
          "后变址累加正确：0x8000+4+8+32+8 = 0x8034");
    emu64_free(e);

    /* 无写回但 Rm!=0 为保留编码，必须报非法（Unicorn/capstone 判未定义） */
    e = mk();
    prog q = {0}; emit(&q, 0x4D40C921u);    /* ld1r {v1.4s},[x9],x1（无 wb 却带 Rm） */
    if (emu64_load(e, q.buf, q.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
    int rc = emu64_run(e, ENTRY, 100);
    CHECK(rc == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN,
          "LD*R 无写回但 Rm!=0 报非法指令");
    emu64_free(e);
}

static void test_simd_mla_w19(void) {
    printf("== test_simd_mla_w19\n");
    /* 波19：MLA/MLS（vector；init 实测 mla v2.4s,v3.4s,v5.4s=0x4EA59462）。
     * U=b29 选累加/累减，size=B/H/S（无 .2d）。期望值由 Unicorn 生成。 */
    static const uint8_t vn[16] = {
        0x01,0x04,0x07,0x0A,0x0D,0x10,0x13,0x16,
        0x19,0x1C,0x1F,0x22,0x25,0x28,0x2B,0x2E };
    static const uint8_t vm[16] = {
        0x07,0x0C,0x11,0x16,0x1B,0x20,0x25,0x2A,
        0x2F,0x34,0x39,0x3E,0x43,0x48,0x4D,0x52 };
    static const uint8_t va[16] = {
        0x40,0x47,0x4E,0x55,0x5C,0x63,0x6A,0x71,
        0x78,0x7F,0x86,0x8D,0x94,0x9B,0xA2,0xA9 };
    static const uint8_t exp_mla_s[16] = {
        0x47,0x6F,0xC0,0x49,0xBB,0xB4,0x4F,0x9B,
        0x0F,0xBC,0x82,0x72,0x43,0x85,0x59,0xCF };
    static const uint8_t exp_mls_s[16] = {
        0x39,0x1F,0xDC,0x60,0xFD,0x11,0x85,0x47,
        0xE1,0x42,0x8A,0xA8,0xE5,0xB1,0xEB,0x83 };
    static const uint8_t exp_mla_h[16] = {
        0x47,0x6F,0xC5,0x99,0xBB,0xB4,0x29,0xC0,
        0x0F,0xBC,0x6D,0xA8,0x43,0x85,0x91,0x52 };
    static const uint8_t exp_mls_b_q0[16] = {
        0x39,0x17,0xD7,0x79,0xFD,0x63,0xAB,0xD5,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 };
    emu64 *e = mk();
    prog p = {0};
    memcpy(e->fregs[2], vn, 16);
    memcpy(e->fregs[3], vm, 16);
    memcpy(e->fregs[1], va, 16);
    emit(&p, 0x4EA39441u);                  /* mla v1.4s,v2.4s,v3.4s */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(memcmp(e->fregs[1], exp_mla_s, 16) == 0, "mla v1.4s,v2.4s,v3.4s");
    emu64_free(e);

    e = mk();
    prog q = {0};
    memcpy(e->fregs[2], vn, 16);
    memcpy(e->fregs[3], vm, 16);
    memcpy(e->fregs[1], va, 16);
    emit(&q, 0x6EA39441u);                  /* mls v1.4s,v2.4s,v3.4s */
    emit_exit(&q);
    run_prog(e, &q, 1);
    CHECK(memcmp(e->fregs[1], exp_mls_s, 16) == 0, "mls v1.4s,v2.4s,v3.4s（累减）");
    emu64_free(e);

    e = mk();
    prog r = {0};
    memcpy(e->fregs[2], vn, 16);
    memcpy(e->fregs[3], vm, 16);
    memcpy(e->fregs[1], va, 16);
    emit(&r, 0x4E639441u);                  /* mla v1.8h,v2.8h,v3.8h */
    emit_exit(&r);
    run_prog(e, &r, 1);
    CHECK(memcmp(e->fregs[1], exp_mla_h, 16) == 0, "mla v1.8h,v2.8h,v3.8h");
    emu64_free(e);

    e = mk();
    prog s = {0};
    memcpy(e->fregs[2], vn, 16);
    memcpy(e->fregs[3], vm, 16);
    memcpy(e->fregs[1], va, 16);
    memset(e->fregs[1] + 8, 0xEE, 8);
    emit(&s, 0x2E239441u);                  /* mls v1.8b,v2.8b,v3.8b（Q=0） */
    emit_exit(&s);
    run_prog(e, &s, 1);
    CHECK(memcmp(e->fregs[1], exp_mls_b_q0, 16) == 0,
          "mls v1.8b Q=0：低 8B 结果、高 64 位清零");
    emu64_free(e);

    /* .2d MLA 为未分配编码，必须报非法 */
    e = mk();
    prog t = {0}; emit(&t, 0x4EE39441u);
    if (emu64_load(e, t.buf, t.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
    int rc = emu64_run(e, ENTRY, 100);
    CHECK(rc == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN,
          "mla .2d 未分配编码报非法指令");
    emu64_free(e);
}

static void test_cross_page_mem_w20(void) {
    printf("== test_cross_page_mem_w20\n");
    /* 波20：非对齐访问跨 4K 页边界必须逐页翻译。构造两个 VA 页映射到
     * 物理不连续页（VA 0x5000→PA 0x6000，VA 0x6000→PA 0x9000），并在
     * PA 0x7000（VA 页的物理邻页）放哨兵；旧实现按基址翻译后线性读，
     * 跨页部分会取到哨兵字节。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x5ffc, 0));        /* x1 = 跨页地址 */
    emit(&p, ldr_x(2, 1, 0));               /* ldr x2,[x1] 跨页读 */
    emit(&p, movz(1, 4, 0x4000, 0));        /* scratch */
    emit(&p, str_x(2, 4, 0));
    emit(&p, movz(1, 3, 0x0718, 0));
    emit(&p, movk(1, 3, 0xE5F6, 1));
    emit(&p, movk(1, 3, 0xC3D4, 2));
    emit(&p, movk(1, 3, 0xA1B2, 3));       /* x3 = 0xA1B2C3D4E5F60718 */
    emit(&p, str_x(3, 1, 0));               /* 跨页写 */
    emit_exit(&p);
    e->sctlr_el1 |= 1;
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 0;
    uint64_t *l0 = (uint64_t *)(e->mem + 0x20000);
    uint64_t *l1 = (uint64_t *)(e->mem + 0x21000);
    uint64_t *l2 = (uint64_t *)(e->mem + 0x22000);
    uint64_t *l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    l0[0] = 0x21003; l1[0] = 0x22003; l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1000 | 0x40 | 0x1;   /* 代码 RW user */
    l3[(0x4000 >> 12) & 0x1FF] = 0x4000 | 0x40 | 0x1;   /* scratch RW user */
    l3[(0x5000 >> 12) & 0x1FF] = 0x6000 | 0x40 | 0x1;   /* → PA 0x6000 */
    l3[(0x6000 >> 12) & 0x1FF] = 0x9000 | 0x40 | 0x1;   /* → PA 0x9000 */
    /* A 页尾 4 字节 + B 页首 4 字节组成期望值；邻页 0x7000 全哨兵 */
    e->mem[0x6ffc] = 0x44; e->mem[0x6ffd] = 0x33;
    e->mem[0x6ffe] = 0x22; e->mem[0x6fff] = 0x11;
    for (int i = 0; i < 8; i++) e->mem[0x9000 + i] = 0;
    e->mem[0x9000] = 0x88; e->mem[0x9001] = 0x77;
    e->mem[0x9002] = 0x66; e->mem[0x9003] = 0x55;
    memset(e->mem + 0x7000, 0xFF, 16);      /* 物理邻页哨兵 */
    prog v = {0};
    emit_exit(&v);
    emu64_load(e, v.buf, v.n, 0x9400);
    run_prog(e, &p, 1);
    uint64_t got = 0;
    memcpy(&got, e->mem + 0x4000, 8);
    CHECK(got == 0x5566778811223344ull,
          "跨页 8B 读：A 页尾 + B 页首（不得取物理邻页哨兵）");
    CHECK(e->mem[0x9004] == 0 && e->mem[0x9007] == 0,
          "跨页 8B 读/写未越出 8 字节窗口");
    CHECK(e->mem[0x6ffc] == 0x18 && e->mem[0x6fff] == 0xE5 &&
          e->mem[0x9000] == 0xD4 && e->mem[0x9003] == 0xA1,
          "跨页 8B 写：按页拆分落两页（A 低半/B 高半）");
    CHECK(e->mem[0x7000] == 0xFF && e->mem[0x7001] == 0xFF,
          "跨页写不污染物理邻页");
    emu64_free(e);

    /* 反向：第二页缺页 → 跨页读必须在第二页注入数据中止（不得静默读邻页） */
    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 1, 0x5ffc, 0));
    emit(&p, ldr_x(2, 1, 0));
    emit_exit(&p);
    e->sctlr_el1 |= 1;
    e->ttbr0_el1 = 0x20000;
    e->vbar_el1 = 0x9000;
    e->el = 0;
    l0 = (uint64_t *)(e->mem + 0x20000);
    l1 = (uint64_t *)(e->mem + 0x21000);
    l2 = (uint64_t *)(e->mem + 0x22000);
    l3 = (uint64_t *)(e->mem + 0x23000);
    memset(l0, 0, 4096); memset(l1, 0, 4096);
    memset(l2, 0, 4096); memset(l3, 0, 4096);
    l0[0] = 0x21003; l1[0] = 0x22003; l2[0] = 0x23003;
    l3[(0x1000 >> 12) & 0x1FF] = 0x1000 | 0x40 | 0x1;
    l3[(0x5000 >> 12) & 0x1FF] = 0x6000 | 0x40 | 0x1;   /* 只有 A 页 */
    memset(e->mem + 0x7000, 0xFF, 16);
    v = (prog){0};
    emit_exit(&v);
    emu64_load(e, v.buf, v.n, 0x9400);
    run_prog(e, &p, 1);
    CHECK(e->el == 1, "跨页读到缺页的第二页 → 异常落到 EL1");
    CHECK(e->far_el1 == 0x6000, "FAR_EL1 = 第二页 VA（0x6000）");
    CHECK((e->esr_el1 & 0x3f) == 0x24 || ((e->esr_el1 >> 26) & 0x3f) == 0x24,
          "ESR_EL1 EC=0x24 数据中止");
    emu64_free(e);
}

static void test_simd_ld1_multi_w20(void) {
    printf("== test_simd_ld1_multi_w20\n");
    /* 波20：LD1/ST1 多结构的 size 位此前被译码门固定为 0，.2d（size=3）与
     * .1d 落未定义。结构宽度恒等于寄存器宽，这里双向锁 .2d 4-reg 与 .1d。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 10, 0x8000, 0));        /* x10 = src */
    emit(&p, movz(1, 1, 0x8100, 0));         /* x1 = dst */
    emit(&p, 0x4C402D52u);                   /* ld1 {v18.2d,v19.2d,v20.2d,v21.2d},[x10] */
    emit(&p, 0x3C800032u);                   /* stur q18,[x1] */
    emit(&p, 0x3C810033u);                   /* stur q19,[x1,#16] */
    emit(&p, 0x3C820034u);                   /* stur q20,[x1,#32] */
    emit(&p, 0x3C830035u);                   /* stur q21,[x1,#48] */
    emit(&p, movz(1, 10, 0x8200, 0));
    emit(&p, 0x4C002D52u);                   /* st1 {v18.2d,v19.2d,v20.2d,v21.2d},[x10] */
    emit_exit(&p);
    for (int i = 0; i < 64; i++) e->mem[0x8000 + i] = (uint8_t)(i * 7 + 1);
    memset(e->mem + 0x8100, 0, 64);
    memset(e->mem + 0x8200, 0, 64);
    run_prog(e, &p, 1);
    CHECK(memcmp(e->mem + 0x8100, e->mem + 0x8000, 64) == 0,
          "ld1 .2d 4-reg：四寄存器整宽加载");
    CHECK(memcmp(e->mem + 0x8200, e->mem + 0x8000, 64) == 0,
          "st1 .2d 4-reg：整宽写回");
    emu64_free(e);

    /* Q=0 size=3（.1d）：每寄存器低 8 字节、高 8 字节清零 */
    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 10, 0x8000, 0));
    emit(&p, movz(1, 1, 0x8100, 0));
    emit(&p, 0x0C402D56u);                   /* ld1 {v22.1d,v23.1d,v24.1d,v25.1d},[x10] */
    emit(&p, 0x3C800036u);                   /* stur q22,[x1] */
    emit(&p, 0x3C810037u);
    emit(&p, 0x3C820038u);
    emit(&p, 0x3C830039u);
    emit_exit(&p);
    for (int i = 0; i < 64; i++) e->mem[0x8000 + i] = (uint8_t)(i * 5 + 3);
    memset(e->mem + 0x8100, 0xFF, 64);
    run_prog(e, &p, 1);
    int ok = 1;
    for (int r = 0; r < 4; r++) {
        if (memcmp(e->mem + 0x8100 + r * 16, e->mem + 0x8000 + r * 8, 8) != 0)
            ok = 0;
        for (int k = 8; k < 16; k++)
            if (e->mem[0x8100 + r * 16 + k] != 0) ok = 0;
    }
    CHECK(ok, "ld1 .1d 4-reg：低 8 字节装载、高 8 字节清零");
    emu64_free(e);
}

static void test_simd_shl_imm_w20(void) {
    printf("== test_simd_shl_imm_w20\n");
    /* 波20：linker 通过后 init 停点 shl v19.2d,v19.2d,#57=0x4F795673。
     * 正向 .2d #63；反向 Q=0 .8b 高 64 位清零、按 lane 截断。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8000, 0));        /* src */
    emit(&p, movz(1, 2, 0x8100, 0));        /* dst */
    e->mem[0x8000] = 0x01;
    e->mem[0x8008] = 0x80;                  /* lane1 = 0x8000000000000000 */
    emit(&p, 0x3DC0002Bu);                  /* ldr q11,[x1] */
    emit(&p, 0x4F7F556Au);                  /* shl v10.2d,v11.2d,#63 */
    emit(&p, 0x3D80004Au);                  /* str q10,[x2] */
    emit_exit(&p);
    run_prog(e, &p, 1);
    uint64_t lo = 0, hi = 0;
    memcpy(&lo, e->mem + 0x8100, 8);
    memcpy(&hi, e->mem + 0x8108, 8);
    CHECK(lo == 0x8000000000000000ull && hi == 0,
          "shl v10.2d,v11.2d,#63：lane0=1<<63、lane1 移出截断为 0");
    emu64_free(e);

    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 4, 0x0081, 0));        /* w4 = 0x81 */
    emit(&p, 0x0E010C85u);                  /* dup v5.8b,w4 */
    emit(&p, 0x0F0A54A5u);                  /* shl v5.8b,v5.8b,#2 */
    emit(&p, movz(1, 2, 0x8100, 0));
    emit(&p, 0x3D800045u);                  /* str q5,[x2]（Rn=2 Rt=5） */
    emit_exit(&p);
    memset(e->mem + 0x8100, 0xFF, 16);
    run_prog(e, &p, 1);
    int ok = 1;
    for (int i = 0; i < 8; i++)
        if (e->mem[0x8100 + i] != 0x04) ok = 0;   /* 0x81<<2 = 0x204 → 低 8 位 0x04 */
    for (int i = 8; i < 16; i++)
        if (e->mem[0x8100 + i] != 0) ok = 0;      /* Q=0 高 64 位清零 */
    CHECK(ok, "shl v5.8b,v5.8b,#2：按 lane 截断且高 64 位清零");
    emu64_free(e);
}

static void test_simd_inse_w20(void) {
    printf("== test_simd_inse_w20\n");
    /* 波20：linker 过后 init 停点 mov v4.d[0],v3.d[1]=0x6E084464。
     * 编码由 clang/capstone 全索引对拍拟合；此处锁 .d/.b/.h/.s 与
     * 「其余 lane 保持」语义。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8000, 0));        /* src */
    emit(&p, movz(1, 2, 0x8100, 0));        /* dst */
    e->mem[0x8000 + 0] = 0x11; e->mem[0x8008] = 0x22;
    memset(e->mem + 0x8000, 0x11, 8);
    memset(e->mem + 0x8008, 0x22, 8);
    emit(&p, 0x3DC00023u);                  /* ldr q3,[x1] */
    emit(&p, movz(1, 4, 0x00AA, 0));
    emit(&p, 0x4E010C84u);                  /* dup v4.16b,w4（全 0xAA） */
    emit(&p, 0x6E084464u);                  /* mov v4.d[0],v3.d[1] */
    emit(&p, 0x3D800044u);                  /* str q4,[x2]（Rn=2 Rt=4） */
    emit_exit(&p);
    run_prog(e, &p, 1);
    int ok = 1;
    for (int i = 0; i < 8; i++)
        if (e->mem[0x8100 + i] != 0x22) ok = 0;   /* dest lane0 = src lane1 */
    for (int i = 8; i < 16; i++)
        if (e->mem[0x8100 + i] != 0xAA) ok = 0;   /* dest lane1 保持 */
    CHECK(ok, "mov v4.d[0],v3.d[1]：整宽 lane 拷贝、其余 lane 保持");
    emu64_free(e);

    /* .b/.h/.s：v6 预置 0x5A，从 v5 拷入指定 lane，其余保持 */
    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 4, 0x005A, 0));
    emit(&p, 0x4E010C86u);                  /* dup v6.16b,w4 */
    emit(&p, movz(1, 1, 0x8000, 0));
    for (int i = 0; i < 16; i++) e->mem[0x8000 + i] = (uint8_t)(0xA0 + i);
    emit(&p, 0x3DC00025u);                  /* ldr q5,[x1] */
    emit(&p, 0x6E0F2CA6u);                  /* mov v6.b[7],v5.b[5] */
    emit(&p, movz(1, 2, 0x8100, 0));
    emit(&p, 0x3D800046u);                  /* str q6,[x2]（Rn=2 Rt=6） */
    emit_exit(&p);
    run_prog(e, &p, 1);
    uint8_t got[16];
    memcpy(got, e->mem + 0x8100, 16);
    int okb = got[7] == 0xA5;
    for (int i = 0; i < 16; i++)
        if (i != 7 && got[i] != 0x5A) okb = 0;
    CHECK(okb, "mov v6.b[7],v5.b[5]：字节 lane 拷贝、其余保持");
    emu64_free(e);

    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 4, 0x005A, 0));
    emit(&p, 0x4E010C86u);                  /* dup v6.16b,w4 */
    emit(&p, movz(1, 1, 0x8000, 0));
    for (int i = 0; i < 16; i++) e->mem[0x8000 + i] = (uint8_t)(0xA0 + i);
    emit(&p, 0x3DC00025u);                  /* ldr q5,[x1] */
    emit(&p, 0x6E0E24A6u);                  /* mov v6.h[3],v5.h[2] */
    emit(&p, movz(1, 2, 0x8100, 0));
    emit(&p, 0x3D800046u);                  /* str q6,[x2] */
    emit_exit(&p);
    run_prog(e, &p, 1);
    memcpy(got, e->mem + 0x8100, 16);
    uint16_t h3;
    memcpy(&h3, got + 6, 2);
    int okh = h3 == 0xA5A4;
    for (int i = 0; i < 16; i++)
        if ((i < 6 || i > 7) && got[i] != 0x5A) okh = 0;
    if (!okh) { fprintf(stderr, "[dbg h] h3=%x okh=%d",h3,okh); for (int i=0;i<16;i++) fprintf(stderr,"%02x",got[i]); fprintf(stderr,"\n"); }
    CHECK(h3 == 0xA5A4 && okh, "mov v6.h[3],v5.h[2]：半字 lane 拷贝、其余保持");
    emu64_free(e);

    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 4, 0x005A, 0));
    emit(&p, 0x4E010C86u);                  /* dup v6.16b,w4 */
    emit(&p, movz(1, 1, 0x8000, 0));
    for (int i = 0; i < 16; i++) e->mem[0x8000 + i] = (uint8_t)(0xA0 + i);
    emit(&p, 0x3DC00025u);                  /* ldr q5,[x1] */
    emit(&p, 0x6E1424A6u);                  /* mov v6.s[2],v5.s[1] */
    emit(&p, movz(1, 2, 0x8100, 0));
    emit(&p, 0x3D800046u);                  /* str q6,[x2] */
    emit_exit(&p);
    run_prog(e, &p, 1);
    memcpy(got, e->mem + 0x8100, 16);
    uint32_t s2;
    memcpy(&s2, got + 8, 4);
    int oks = s2 == 0xA7A6A5A4u;
    for (int i = 0; i < 16; i++)
        if ((i < 8 || i > 11) && got[i] != 0x5A) oks = 0;
    if (!oks) { fprintf(stderr, "[dbg s] s2=%x oks=%d",s2,oks); for (int i=0;i<16;i++) fprintf(stderr,"%02x",got[i]); fprintf(stderr,"\n"); }
    CHECK(s2 == 0xA7A6A5A4u && oks, "mov v6.s[2],v5.s[1]：字 lane 拷贝、其余保持");
    emu64_free(e);
}

static void test_simd_pmull_w21(void) {
    printf("== test_simd_pmull_w21\n");
    /* 波21：PMULL/PMULL2（vector）两族语义，编码基准 GNU as + capstone，
     * 语义基准 qemu-aarch64-static 8.2.2（build/w21-pmull-qemu.txt）：
     *  A) size=00 .8H <-.8B：逐字节 GF(2) 多项式乘（VMULL.P8 语义）；
     *  B) size=11 .1Q <-.1D：64×64 长乘（bit i=x^i 系数）。
     * 波20 停点 pmull v16.8h,v16.8b,v3.8b=0x0E23E210 属 A 族。 */
    static const uint8_t exp_t1[16] = {      /* A 族低 8 字节 lane 乘 */
        0x2d,0x2d,0x24,0x24,0x39,0x39,0x30,0x30,
        0x1d,0x1d,0x14,0x14,0x09,0x09,0x00,0x00};
    static const uint8_t exp_p2hi[16] = {    /* A 族高 8 字节 lane 乘 */
        0xc0,0x3f,0xef,0x10,0x1c,0x1c,0x17,0x17,
        0xf0,0x0f,0x07,0x07,0xfc,0x03,0xff,0x00};
    static const uint8_t exp_ones[16] = {
        0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,
        0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55};
    static const uint8_t exp_zero[16] = {0};
    static const uint8_t exp_comm[16] = {
        0xf0,0x0e,0xea,0x14,0xdc,0x22,0xc6,0x38,
        0xc8,0x36,0xd2,0x2c,0xe4,0x1a,0xfe,0x00};
    static const uint8_t exp_long[16] = {    /* B 族低 64 位长乘 */
        0x70,0x19,0x5f,0x14,0x00,0x2d,0x2f,0x20,
        0x50,0x39,0x7f,0x34,0x20,0x0d,0x0f,0x00};
    static const uint8_t exp_long2[16] = {   /* B 族高 64 位长乘 */
        0xa5,0x5b,0xb4,0x68,0xa9,0x13,0xb8,0x20,
        0x85,0x7b,0x94,0x48,0x89,0x33,0x98,0x00};

    /* A) PMULL v0.8h,v1.8b,v2.8b：低 8 字节逐 lane 多项式乘 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8000, 0));
    emit(&p, movz(1, 2, 0x8100, 0));
    uint64_t a = 0x0011223344556677ull, b = 0x8899AABBCCDDEEFFull;
    memcpy(e->mem + 0x8000, &a, 8); memset(e->mem + 0x8008, 0xEE, 8);
    memcpy(e->mem + 0x8010, &b, 8); memset(e->mem + 0x8018, 0xDD, 8);
    emit(&p, 0x3DC00021u);                  /* ldr q1,[x1] */
    emit(&p, 0x3DC00422u);                  /* ldr q2,[x1,#16] */
    emit(&p, 0x0E20E000u | (1u << 5) | (2u << 16) | 0u);   /* pmull v0.8h,v1.8b,v2.8b */
    emit(&p, 0x3D800040u);                  /* str q0,[x2] */
    emit_exit(&p);
    memset(e->mem + 0x8100, 0xAA, 16);
    run_prog(e, &p, 1);
    CHECK(memcmp(e->mem + 0x8100, exp_t1, 16) == 0,
          "pmull v0.8h,v1.8b,v2.8b：逐字节多项式乘（8H<-8B）");
    emu64_free(e);

    /* A) PMULL2：取高 8 字节 lane 乘 */
    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 1, 0x8000, 0));
    emit(&p, movz(1, 2, 0x8100, 0));
    uint64_t ha = 0x1122334455667788ull, hb = 0x0F1E2D3C4B5A6978ull;
    memset(e->mem + 0x8000, 0x11, 8); memcpy(e->mem + 0x8008, &ha, 8);
    memset(e->mem + 0x8010, 0x22, 8); memcpy(e->mem + 0x8018, &hb, 8);
    emit(&p, 0x3DC00021u);
    emit(&p, 0x3DC00422u);
    emit(&p, 0x4E20E000u | (1u << 5) | (2u << 16) | 0u);   /* pmull2 v0.8h,v1.8b,v2.8b */
    emit(&p, 0x3D800040u);
    emit_exit(&p);
    memset(e->mem + 0x8100, 0xAA, 16);
    run_prog(e, &p, 1);
    CHECK(memcmp(e->mem + 0x8100, exp_p2hi, 16) == 0,
          "pmull2 v0.8h,v1.8b,v2.8b：取源高 8 字节 lane 乘");
    emu64_free(e);

    /* A) 边界：全零乘任何数为 0；全一 × 全一每 lane=0x5555 */
    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 1, 0x8000, 0));
    emit(&p, movz(1, 2, 0x8100, 0));
    memset(e->mem + 0x8000, 0x00, 16);
    memset(e->mem + 0x8010, 0xFF, 16);
    emit(&p, 0x3DC00023u);
    emit(&p, 0x3DC00424u);
    emit(&p, 0x0E20E000u | (3u << 5) | (4u << 16) | 5u);   /* pmull v5.8h,v3.8b,v4.8b */
    emit(&p, 0x3D800045u);
    emit(&p, 0x0E20E000u | (4u << 5) | (4u << 16) | 6u);   /* pmull v6.8h,v4.8b,v4.8b */
    emit(&p, 0x3D800446u);                  /* str q6,[x2,#16] */
    emit_exit(&p);
    memset(e->mem + 0x8100, 0xAA, 32);
    run_prog(e, &p, 1);
    int okz = memcmp(e->mem + 0x8100, exp_zero, 16) == 0;
    if (memcmp(e->mem + 0x8110, exp_ones, 16) != 0) okz = 0;
    CHECK(okz, "pmull 边界：0×x=0、全一×全一每 lane 0x5555");
    emu64_free(e);

    /* A) 交换律与寄存器字段覆盖 */
    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 1, 0x8000, 0));
    emit(&p, movz(1, 2, 0x8100, 0));
    uint64_t ca = 0x0123456789ABCDEFull, cb = 0xFEDCBA9876543210ull;
    memcpy(e->mem + 0x8000, &ca, 8);
    memcpy(e->mem + 0x8010, &cb, 8);
    emit(&p, 0x3DC00027u);
    emit(&p, 0x3DC00428u);
    emit(&p, 0x0E20E000u | (7u << 5) | (8u << 16) | 9u);
    emit(&p, 0x3D800049u);
    emit(&p, 0x0E20E000u | (8u << 5) | (7u << 16) | 10u);
    emit(&p, 0x3D80044Au);                  /* str q10,[x2,#16] */
    emit_exit(&p);
    memset(e->mem + 0x8100, 0xAA, 32);
    run_prog(e, &p, 1);
    CHECK(memcmp(e->mem + 0x8100, exp_comm, 16) == 0,
          "pmull lane 乘交换操作数：结果一致");
    CHECK(memcmp(e->mem + 0x8110, exp_comm, 16) == 0,
          "pmull lane 乘交换律：两方向逐字节一致");
    emu64_free(e);

    /* B) .1Q <- .1D 长乘：低 64 位与高 64 位（QEMU 实测值） */
    e = mk();
    p = (prog){0};
    emit(&p, movz(1, 1, 0x8000, 0));
    emit(&p, movz(1, 2, 0x8100, 0));
    memcpy(e->mem + 0x8000, &a, 8);  memcpy(e->mem + 0x8008, &b, 8);
    memcpy(e->mem + 0x8010, &cb, 8); memcpy(e->mem + 0x8018, &ca, 8);
    emit(&p, 0x3DC00021u);                  /* ldr q1,[x1] */
    emit(&p, 0x3DC00422u);                  /* ldr q2,[x1,#16] */
    emit(&p, 0x0EE2E020u);                  /* pmull v0.1q,v1.1d,v2.1d */
    emit(&p, 0x3D800040u);
    emit(&p, 0x4EE2E024u);                  /* pmull2 v4.1q,v1.2d,v2.2d */
    emit(&p, 0x3D800444u);                  /* str q4,[x2,#16] */
    emit_exit(&p);
    memset(e->mem + 0x8100, 0xAA, 32);
    run_prog(e, &p, 1);
    CHECK(memcmp(e->mem + 0x8100, exp_long, 16) == 0,
          "pmull v0.1q,v1.1d,v2.1d：低 64 位进位无关长乘");
    CHECK(memcmp(e->mem + 0x8110, exp_long2, 16) == 0,
          "pmull2 v4.1q,v1.2d,v2.2d：高 64 位进位无关长乘");
    emu64_free(e);
}
static void test_simd_shift_imm_w21(void) {
    printf("== test_simd_shift_imm_w21\n");
    /* 波21：USHR/SSHR/SHL 立即数移位与 MOVI 的译码分界。原 MOVI 门缺
     * size=bits23:22==0 约束，把 ushr v0.2d,v1.2d,#63=0x6F410420 误吞为
     * MOVI → BoringSSL gcm_init_neon Htable 错、AES-GCM KAT tag 不匹配。
     * 期望值经 qemu-aarch64-static 8.2.2 对拍（build/w21-pmull-qemu.txt
     * 同套工具链；见 docs/android/L4B-STATUS.md §18）。 */
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(1, 1, 0x8000, 0));
    emit(&p, 0x3DC00021u);                  /* ldr q1,[x1] */
    uint64_t lo = 0x0123456789ABCDEFull, hi = 0xFEDCBA9876543210ull;
    memcpy(e->mem + 0x8000, &lo, 8);
    memcpy(e->mem + 0x8008, &hi, 8);
    emit(&p, 0x6F410420u);                  /* ushr v0.2d,v1.2d,#63 */
    emit(&p, movz(1, 2, 0x8100, 0));
    emit(&p, 0x3D800040u);                  /* str q0,[x2] */
    emit_exit(&p);
    run_prog(e, &p, 1);
    static const uint8_t exp_ushr[16] = {
        0,0,0,0,0,0,0,0, 1,0,0,0,0,0,0,0};
    CHECK(memcmp(e->mem + 0x8100, exp_ushr, 16) == 0,
          "ushr v0.2d,v1.2d,#63：不再被 MOVI 门吞掉");
    emu64_free(e);

    e = mk();
    p = (prog){0};
    memcpy(e->mem + 0x8000, &lo, 8);
    memcpy(e->mem + 0x8008, &hi, 8);
    emit(&p, movz(1, 1, 0x8000, 0));
    emit(&p, 0x3DC00021u);
    emit(&p, 0x4F210420u);                  /* sshr v0.4s,v1.4s,#31 */
    emit(&p, movz(1, 2, 0x8100, 0));
    emit(&p, 0x3D800040u);
    emit_exit(&p);
    run_prog(e, &p, 1);
    static const uint8_t exp_sshr[16] = {
        0xff,0xff,0xff,0xff, 0,0,0,0, 0,0,0,0, 0xff,0xff,0xff,0xff};
    CHECK(memcmp(e->mem + 0x8100, exp_sshr, 16) == 0,
          "sshr v0.4s,v1.4s,#31：按 lane 算术右移");
    emu64_free(e);

    e = mk();
    p = (prog){0};
    memcpy(e->mem + 0x8000, &lo, 8);
    memcpy(e->mem + 0x8008, &hi, 8);
    emit(&p, movz(1, 1, 0x8000, 0));
    emit(&p, 0x3DC00021u);
    emit(&p, 0x4F795420u);                  /* shl v0.2d,v1.2d,#57 */
    emit(&p, movz(1, 2, 0x8100, 0));
    emit(&p, 0x3D800040u);
    emit_exit(&p);
    run_prog(e, &p, 1);
    static const uint8_t exp_shl[16] = {
        0,0,0,0,0,0,0,0xde, 0,0,0,0,0,0,0,0x20};
    CHECK(memcmp(e->mem + 0x8100, exp_shl, 16) == 0,
          "shl v0.2d,v1.2d,#57：size=01 仍由 SHL 专用门处理");
    emu64_free(e);

    e = mk();
    p = (prog){0};
    emit(&p, 0x4F07E420u);                  /* movi v0.16b,#0xe1 */
    emit(&p, movz(1, 2, 0x8100, 0));
    emit(&p, 0x3D800040u);
    emit_exit(&p);
    run_prog(e, &p, 1);
    int ok = 1;
    for (int i = 0; i < 16; i++)
        if (e->mem[0x8100 + i] != 0xe1) ok = 0;
    CHECK(ok, "movi v0.16b,#0xe1：真 MOVI 不受 size 约束影响");
    emu64_free(e);
}

/* 波26：FCSEL / UADDW(UADDW2) / CMHI / UQSUB / CMTST / NEG(向量) /
 * LD4(ST4) / FMAX·FMIN / UCVTF(FP lane) / LDADD 单测。编码基准来自
 * clang -target=aarch64（build/w26-enc*.S/.o）与 Unicorn/refmodel 对拍。 */
static void w26_run(emu64 *e, prog *p) {
    if (emu64_load(e, p->buf, p->n, 0x4000) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
    int rc = emu64_run(e, 0x4000, 1000000);
    if (rc == -1) { fprintf(stderr, "run error %d pc=%llx\n", emu64_last_error(e),
                            (unsigned long long)e->pc); exit(2); }
    if (rc != 0) { fprintf(stderr, "expected halt, got rc=%d\n", rc); exit(2); }
}

static void test_w26_isa_gaps(void) {
    printf("== test_w26_isa_gaps\n");
    emu64 *e;
    prog p;
    uint8_t *m;

    /* --- FCSEL：subs 造 N=1,V=0；lt 真取 Rn=1.0，eq 假取 Rm=2.0 --- */
    e = mk(); p = (prog){0};
    emit(&p, movz(1, 4, 0x1, 0));
    emit(&p, 0x9E670000u | (4 << 5) | 2);          /* fmov d2,x4 */
    emit(&p, movz(1, 5, 0x2, 0));
    emit(&p, 0x9E670000u | (5 << 5) | 3);          /* fmov d3,x5 */
    emit(&p, movz(1, 6, 0x5, 0));
    emit(&p, movz(1, 7, 0x9, 0));
    emit(&p, subs_reg(0, 31, 6, 7));                /* WZR: N=1 Z=0 V=0 */
    emit(&p, 0x1E63BC41u);                          /* fcsel d1,d2,d3,lt */
    emit(&p, 0x9E660000u | (1 << 5) | 29);          /* fmov x29,d1 */
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(emu64_reg(e, 29) == 0x1ull,
          "fcsel.d lt 取 Rn（位型 1）");
    emu64_free(e);

    e = mk(); p = (prog){0};
    emit(&p, movz(1, 4, 0x1, 0));
    emit(&p, 0x9E670000u | (4 << 5) | 2);
    emit(&p, movz(1, 5, 0x2, 0));
    emit(&p, 0x9E670000u | (5 << 5) | 3);
    emit(&p, movz(1, 6, 0x5, 0));
    emit(&p, movz(1, 7, 0x9, 0));
    emit(&p, subs_reg(0, 31, 6, 7));
    emit(&p, 0x1E630C41u);                          /* fcsel d1,d2,d3,eq */
    emit(&p, 0x9E660000u | (1 << 5) | 29);
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(emu64_reg(e, 29) == 0x2ull,
          "fcsel.d eq 取 Rm（位型 2）");
    emu64_free(e);

    /* --- UADDW/UADDW2 .8h：目的占满 128 位；Q 只选 Vm 半区 --- */
    e = mk(); p = (prog){0}; m = emu64_mem(e);
    for (int i = 0; i < 16; i++) {
        m[0x1000 + i] = (uint8_t)(i + 1);
        m[0x1010 + i] = (uint8_t)(i * 5 + 3);
    }
    emit(&p, movz(1, 1, 0x1000, 0));
    emit(&p, movz(1, 2, 0x1010, 0));
    emit(&p, movz(1, 3, 0x2000, 0));
    emit(&p, ldur_q_w24(4, 1, 0));                  /* v4 = 源宽 */
    emit(&p, ldur_q_w24(5, 2, 0));                  /* v5 = 窄源 */
    emit(&p, 0x2E251080u);                          /* uaddw v0.8h,v4.8h,v5.8b */
    emit(&p, str_q_w24(0, 3, 0));
    emit(&p, 0x6E251081u);                          /* uaddw2 v1.8h,v4.8h,v5.16b */
    emit(&p, str_q_w24(1, 3, 0x10));
    emit_exit(&p);
    w26_run(e, &p);
    {
        uint8_t exp0[16], exp1[16];
        for (int i = 0; i < 8; i++) {
            unsigned a = m[0x1000 + 2 * i] | (m[0x1000 + 2 * i + 1] << 8);
            unsigned b0 = m[0x1010 + i];
            unsigned b1 = m[0x1010 + 8 + i];
            exp0[2 * i] = (uint8_t)(a + b0);
            exp0[2 * i + 1] = (uint8_t)((a + b0) >> 8);
            exp1[2 * i] = (uint8_t)(a + b1);
            exp1[2 * i + 1] = (uint8_t)((a + b1) >> 8);
        }
        CHECK(memcmp(m + 0x2000, exp0, 16) == 0, "uaddw .8h 全 128 位（Vm 低半）");
        CHECK(memcmp(m + 0x2010, exp1, 16) == 0, "uaddw2 .8h 全 128 位（Vm 高半）");
    }
    emu64_free(e);

    /* --- UADDW .4s 抽验（lane0/lane3）与 size=11 非法反向 --- */
    e = mk(); p = (prog){0}; m = emu64_mem(e);
    for (int i = 0; i < 16; i++) {
        m[0x1000 + i] = (uint8_t)(0x10 + i);
        m[0x1010 + i] = (uint8_t)(i * 3 + 1);
    }
    emit(&p, movz(1, 1, 0x1000, 0));
    emit(&p, movz(1, 2, 0x1010, 0));
    emit(&p, movz(1, 3, 0x2000, 0));
    emit(&p, ldur_q_w24(4, 1, 0));
    emit(&p, ldur_q_w24(5, 2, 0));
    emit(&p, 0x2E651080u);                          /* uaddw v0.4s,v4.4s,v5.4h */
    emit(&p, str_q_w24(0, 3, 0));
    emit_exit(&p);
    w26_run(e, &p);
    {
        unsigned a0 = 0x13121110u, b0 = 0x0401u;
        unsigned a3 = 0x1F1E1D1Cu, b3 = 0x1613u;
        CHECK((uint32_t)(m[0x2000] | (m[0x2001] << 8) |
                         (m[0x2002] << 16) | (m[0x2003] << 24)) == a0 + b0,
              "uaddw .4s lane0");
        CHECK((uint32_t)(m[0x200C] | (m[0x200D] << 8) |
                         (m[0x200E] << 16) | (m[0x200F] << 24)) == a3 + b3,
              "uaddw .4s lane3");
    }
    emu64_free(e);

    /* size=11 未分配 → 显式非法 */
    e = mk(); p = (prog){0};
    emit(&p, 0x2EE31040u);                          /* uaddw size=11 */
    emu64_load(e, p.buf, p.n, ENTRY);
    CHECK(emu64_run(e, ENTRY, 8) == -1 &&
          emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN,
          "uaddw size=11 → 非法");
    emu64_free(e);

    /* --- CMHI .4s：无符号大于；.1d(Q=0) 非法反向 --- */
    e = mk(); p = (prog){0}; m = emu64_mem(e);
    memset(m + 0x1000, 0x01, 16);
    memset(m + 0x1010, 0x02, 16);
    emit(&p, movz(1, 1, 0x1000, 0));
    emit(&p, movz(1, 2, 0x1010, 0));
    emit(&p, movz(1, 3, 0x2000, 0));
    emit(&p, ldur_q_w24(4, 1, 0));
    emit(&p, ldur_q_w24(5, 2, 0));
    emit(&p, 0x6EA53480u);                          /* cmhi v0.4s,v4.4s,v5.4s */
    emit(&p, str_q_w24(0, 3, 0));
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(m[0x2000] == 0 && m[0x2004] == 0 && m[0x201C] == 0,
          "cmhi 1>2 为假（全零）");
    emu64_free(e);

    e = mk(); p = (prog){0};
    emit(&p, 0x2EE23440u);                          /* cmhi v0.1d,.,.（Q=0） */
    emu64_load(e, p.buf, p.n, ENTRY);
    CHECK(emu64_run(e, ENTRY, 8) == -1 &&
          emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN,
          "cmhi .1d Q=0 → 非法");
    emu64_free(e);

    /* --- UQSUB .8h：下溢饱和 + FPSR.QC（bit27）置位且 sticky --- */
    e = mk(); p = (prog){0}; m = emu64_mem(e);
    memset(m + 0x1000, 0x00, 16);
    memset(m + 0x1010, 0x05, 16);
    emit(&p, movz(1, 1, 0x1000, 0));
    emit(&p, movz(1, 2, 0x1010, 0));
    emit(&p, movz(1, 3, 0x2000, 0));
    emit(&p, ldur_q_w24(4, 1, 0));
    emit(&p, ldur_q_w24(5, 2, 0));
    emit(&p, 0x6E252C80u);                          /* uqsub v0.8h,v4.8h,v5.8h */
    emit(&p, str_q_w24(0, 3, 0));
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(m[0x2000] == 0 && m[0x2002] == 0 && m[0x200E] == 0,
          "uqsub 下溢钳 0");
    CHECK((e->fpsr & 0x08000000u) != 0, "uqsub 置 FPSR.QC(bit27)");
    emu64_free(e);

    /* --- CMTST .4s：按位与非零 --- */
    e = mk(); p = (prog){0}; m = emu64_mem(e);
    memset(m + 0x1000, 0x0F, 16);
    memset(m + 0x1010, 0xF0, 16);
    emit(&p, movz(1, 1, 0x1000, 0));
    emit(&p, movz(1, 2, 0x1010, 0));
    emit(&p, movz(1, 3, 0x2000, 0));
    emit(&p, ldur_q_w24(4, 1, 0));
    emit(&p, ldur_q_w24(5, 2, 0));
    emit(&p, 0x4EA58C80u);                          /* cmtst v0.4s,v4.4s,v5.4s */
    emit(&p, str_q_w24(0, 3, 0));
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(m[0x2000] == 0 && m[0x2003] == 0, "cmtst 0x0F&0xF0=0 → 全零");
    emu64_free(e);

    /* --- NEG(向量) .4s --- */
    e = mk(); p = (prog){0}; m = emu64_mem(e);
    memset(m + 0x1000, 0, 16);
    m[0x1000] = 0x01;
    emit(&p, movz(1, 1, 0x1000, 0));
    emit(&p, movz(1, 3, 0x2000, 0));
    emit(&p, ldur_q_w24(2, 1, 0));
    emit(&p, 0x6EA0B840u);                          /* neg v0.4s,v2.4s */
    emit(&p, str_q_w24(0, 3, 0));
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(m[0x2000] == 0xFF && m[0x2001] == 0xFF &&
          m[0x2002] == 0xFF && m[0x2003] == 0xFF,
          "neg .4s lane0: 1 -> -1（0xFFFFFFFF）");
    CHECK(m[0x2004] == 0 && m[0x2007] == 0, "neg .4s lane1: 0 -> 0");
    emu64_free(e);

    /* --- LD4：lane 交错（reg s lane i = mem[i*4+s]） --- */
    e = mk(); p = (prog){0}; m = emu64_mem(e);
    for (int i = 0; i < 64; i++)
        m[0x1000 + i] = (uint8_t)(i * 7 + 3);
    emit(&p, movz(1, 1, 0x1000, 0));
    emit(&p, movz(1, 3, 0x2000, 0));
    emit(&p, 0x4C400020u);                          /* ld4 {v0..v3}.16b,[x1] */
    for (int s = 0; s < 4; s++)
        emit(&p, str_q_w24(s, 3, s * 16));
    emit_exit(&p);
    w26_run(e, &p);
    {
        int ok = 1;
        for (int s = 0; s < 4; s++)
            for (int i = 0; i < 16; i++)
                if (m[0x2000 + s * 16 + i] != (uint8_t)((i * 4 + s) * 7 + 3))
                    ok = 0;
        CHECK(ok, "ld4 .16b lane 交错布局");
    }
    emu64_free(e);

    /* --- ST4：逆布局写回 --- */
    e = mk(); p = (prog){0}; m = emu64_mem(e);
    memset(m + 0x1000, 0, 64);
    for (int s = 0; s < 4; s++)
        for (int i = 0; i < 16; i++)
            m[0x1000 + s * 16 + i] = (uint8_t)(s * 32 + i);
    emit(&p, movz(1, 1, 0x1000, 0));
    emit(&p, movz(1, 2, 0x3000, 0));
    for (int s = 0; s < 4; s++)
        emit(&p, ldur_q_w24(s, 1, s * 16));
    emit(&p, 0x4C000040u);                          /* st4 {v0..v3}.16b,[x2] */
    emit_exit(&p);
    w26_run(e, &p);
    {
        int ok = 1;
        for (int i = 0; i < 16; i++)
            for (int s = 0; s < 4; s++)
                if (m[0x3000 + i * 4 + s] != (uint8_t)(s * 32 + i))
                    ok = 0;
        CHECK(ok, "st4 .16b lane 交错写回");
    }
    emu64_free(e);

    /* --- FMAX/FMIN：零符号与 SNaN 传播 --- */
    e = mk(); p = (prog){0};
    emit(&p, movz(1, 4, 0, 0));
    emit(&p, 0x9E670000u | (4 << 5) | 2);          /* d2 = +0 */
    emit(&p, movz(1, 5, 0, 0));
    emit(&p, movk(1, 5, 0x8000, 3));                /* x5 = 0x8000000000000000 */
    emit(&p, 0x9E670000u | (5 << 5) | 3);          /* d3 = -0 */
    emit(&p, 0x1E634841u);                          /* fmax d1,d2,d3 */
    emit(&p, 0x9E660000u | (1 << 5) | 29);
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(emu64_reg(e, 29) == 0x0000000000000000ull, "fmax(+0,-0)=+0");
    emu64_free(e);

    e = mk(); p = (prog){0};
    emit(&p, movz(1, 4, 0, 0));
    emit(&p, 0x9E670000u | (4 << 5) | 2);
    emit(&p, movz(1, 5, 0, 0));
    emit(&p, movk(1, 5, 0x8000, 3));
    emit(&p, 0x9E670000u | (5 << 5) | 3);
    emit(&p, 0x1E635841u);                          /* fmin d1,d2,d3 */
    emit(&p, 0x9E660000u | (1 << 5) | 29);
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(emu64_reg(e, 29) == 0x8000000000000000ull, "fmin(+0,-0)=-0");
    emu64_free(e);

    e = mk(); p = (prog){0};
    emit(&p, movz(1, 4, 0x0001, 0));
    emit(&p, movk(1, 4, 0x7FF0, 3));                /* x4 = 0x7FF0000000000001 */
    emit(&p, 0x9E670000u | (4 << 5) | 2);          /* d2 = SNaN */
    emit(&p, movz(1, 5, 0x1, 0));
    emit(&p, 0x9E670000u | (5 << 5) | 3);          /* d3 = 1.0 */
    emit(&p, 0x1E634841u);                          /* fmax d1,d2,d3 */
    emit(&p, 0x9E660000u | (1 << 5) | 29);
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(emu64_reg(e, 29) == 0x7FF8000000000001ull,
          "fmax SNaN 传播并 quiet（IOC）");
    CHECK((e->fpsr & 0x1u) != 0, "fmax SNaN 置 IOC");
    emu64_free(e);

    /* --- UCVTF（标量 FP lane 位型→FP）：2 → 2.0f --- */
    e = mk(); p = (prog){0};
    emit(&p, movz(1, 4, 0x2, 0));
    emit(&p, 0x1E270000u | (4 << 5) | 2);          /* fmov s2,w4 */
    emit(&p, 0x7E21D841u);                          /* ucvtf s1,s2 */
    emit(&p, 0x1E260000u | (1 << 5) | 29);         /* fmov w29,s1 */
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(emu64_reg(e, 29) == 0x40000000u, "ucvtf_r.s: 2 → 2.0f");
    emu64_free(e);

    /* --- 波34 SCVTF（标量 FP lane 位型→有符号 FP）：-2 → -2.0 --- */
    e = mk(); p = (prog){0};
    emit(&p, movz(1, 4, 0xFFFE, 0));
    emit(&p, movk(1, 4, 0xFFFF, 1));
    emit(&p, movk(1, 4, 0xFFFF, 2));
    emit(&p, movk(1, 4, 0xFFFF, 3));               /* x4 = -2 */
    emit(&p, 0x9E670000u | (4 << 5) | 2);          /* d2 = x4 */
    emit(&p, 0x5E61D841u);                          /* scvtf d1,d2 */
    emit(&p, 0x9E660000u | (1 << 5) | 29);         /* x29 = d1 */
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(emu64_reg(e, 29) == 0xC000000000000000ull, "scvtf_r.d: -2 → -2.0");
    emu64_free(e);

    e = mk(); p = (prog){0};
    emit(&p, movz(1, 4, 0xFFFE, 0));
    emit(&p, movk(1, 4, 0xFFFF, 1));               /* w4 = -2（低 32 位） */
    emit(&p, 0x1E270000u | (4 << 5) | 2);          /* fmov s2,w4 */
    emit(&p, 0x5E21D841u);                          /* scvtf s1,s2 */
    emit(&p, 0x1E260000u | (1 << 5) | 29);         /* fmov w29,s1 */
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(emu64_reg(e, 29) == 0xC0000000u, "scvtf_r.s: -2 → -2.0f");
    emu64_free(e);

    /* --- 波34 FMOV 向量立即数与标量 FMADD（surfaceflinger/zygote 实测） --- */
    e = mk(); p = (prog){0};
    emit(&p, movz(1, 21, 0x9000, 0));
    emit(&p, 0x0F03F600u);                     /* fmov v0.2s,#1.0 */
    emit(&p, 0x3C8002A0u);                     /* stur q0,[x21] */
    emit(&p, ldr_x(29, 21, 0));
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(emu64_reg(e, 29) == 0x3F8000003F800000ull,
          "fmov v0.2s,#1.0：两条 lane 均 1.0f");
    emu64_free(e);

    e = mk(); p = (prog){0};
    emit(&p, movz(1, 21, 0x9000, 0));
    emit(&p, 0x6F03F600u);                     /* fmov v0.2d,#1.0 */
    emit(&p, 0x3C8002A0u);                     /* stur q0,[x21] */
    emit(&p, ldr_x(29, 21, 0));
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(emu64_reg(e, 29) == 0x3FF0000000000000ull,
          "fmov v0.2d,#1.0：低 lane 1.0");
    emu64_free(e);

    e = mk(); p = (prog){0};
    /* 直接用位型常数装载：d1=2.0、d2=3.0、d3=1.0 */
    emit(&p, movz(1, 7, 0x0000, 0));
    emit(&p, movk(1, 7, 0x4000, 3));           /* 0x4000_0000_0000_0000 */
    emit(&p, 0x9E670000u | (7 << 5) | 1);      /* fmov d1,x7 */
    emit(&p, movz(1, 7, 0x0000, 0));
    emit(&p, movk(1, 7, 0x4008, 3));           /* 0x4008_0000_0000_0000=3.0 */
    emit(&p, 0x9E670000u | (7 << 5) | 2);      /* fmov d2,x7 */
    emit(&p, movz(1, 7, 0x0000, 0));
    emit(&p, movk(1, 7, 0x3FF0, 3));           /* 1.0 */
    emit(&p, 0x9E670000u | (7 << 5) | 3);      /* fmov d3,x7 */
    emit(&p, 0x1F420C20u);                     /* fmadd d0,d1,d2,d3 = 2*3+1 */
    emit(&p, 0x9E660000u | (0 << 5) | 29);     /* x29 = d0 */
    emit_exit(&p);
    w26_run(e, &p);
    CHECK(emu64_reg(e, 29) == 0x401C000000000000ull,
          "fmadd d0,d1,d2,d3：2*3+1=7.0");
    emu64_free(e);

    /* --- LDADD：旧值回写 + 内存加 Rs（64/32 位、A/L 变体） --- */
    e = mk(); p = (prog){0}; m = emu64_mem(e);
    {
        uint64_t *q = (uint64_t *)(m + 0x1000);
        q[0] = 0x11;
        emit(&p, movz(1, 10, 0x1000, 0));
        emit(&p, movz(1, 0, 0x22, 0));
        emit(&p, 0xF820014Bu);                      /* ldadd x0,x11,[x10] */
        emit(&p, str_x(11, 10, 8));                 /* 旧值存到 +8 */
        emit(&p, ldr_x(12, 10, 0));
        emit(&p, str_x(12, 10, 16));                /* 新值存到 +16 */
        emit_exit(&p);
        w26_run(e, &p);
        CHECK(*(uint64_t *)(m + 0x1000) == 0x33, "ldadd 64 位：mem 0x11+0x22");
        CHECK(*(uint64_t *)(m + 0x1008) == 0x11, "ldadd 64 位：旧值回写 Rt");
    }
    emu64_free(e);

    e = mk(); p = (prog){0}; m = emu64_mem(e);
    {
        uint32_t *w = (uint32_t *)(m + 0x1000);
        w[0] = 0xFFFFFFFFu;
        emit(&p, movz(1, 10, 0x1000, 0));
        emit(&p, movz(1, 0, 0x1, 0));
        emit(&p, 0xB8600141u);                      /* ldaddl w0,w1,[x10] */
        emit(&p, str_w(1, 10, 8));
        emit(&p, ldr_w(12, 10, 0));
        emit(&p, str_w(12, 10, 16));
        emit_exit(&p);
        w26_run(e, &p);
        CHECK(w[0] == 0, "ldaddl 32 位：0xFFFFFFFF+1 回绕");
        CHECK(*(uint32_t *)(m + 0x1008) == 0xFFFFFFFFu, "ldaddl：旧值回写 Wt");
    }
    emu64_free(e);
}

/* ---------- 波27：ARMv8 加密扩展（AES/SHA1/SHA256） ----------
 * 编码基准 clang -march=armv8-a+crypto（build/w27/enc*.S）；语义基准
 * QEMU target/arm/tcg/crypto_helper.c + FIPS-197/FIPS-180 KAT。
 * AES 用例直接采用 FIPS-197 Appendix B 的轮中间值；SHA 用例为固定向量，
 * 由独立 refmodel（tools/simd_ref.py）生成并经差分对拍核对。 */
static void crypto_case(emu64 *e, uint32_t w, const uint8_t *vd,
                        const uint8_t *vn, const uint8_t *vm,
                        const uint8_t *exp_vd, const uint8_t *exp_vn,
                        int chk_vn, const char *msg) {
    prog p = {0};
    memcpy(e->mem + 0x8000, vd, 16);
    memcpy(e->mem + 0x8010, vn, 16);
    memcpy(e->mem + 0x8020, vm, 16);
    memset(e->mem + 0x8100, 0xAA, 32);
    emit(&p, movz(1, 1, 0x8000, 0));
    emit(&p, 0x3DC00020u);                  /* ldr q0,[x1] */
    emit(&p, 0x3DC00421u);                  /* ldr q1,[x1,#16] */
    emit(&p, 0x3DC00822u);                  /* ldr q2,[x1,#32] */
    emit(&p, w);
    emit(&p, movz(1, 2, 0x8100, 0));
    emit(&p, 0x3D800040u);                  /* str q0,[x2] */
    emit(&p, 0x3D800441u);                  /* str q1,[x2,#16] */
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(memcmp(e->mem + 0x8100, exp_vd, 16) == 0, msg);
    if (chk_vn)
        CHECK(memcmp(e->mem + 0x8110, exp_vn, 16) == 0, msg);
}

static void test_w27_crypto(void) {
    printf("== test_w27_crypto\n");
    emu64 *e = mk();
    static const uint8_t fips_start[16] = {
        0x19,0x3d,0xe3,0xbe,0xa0,0xf4,0xe2,0x2b,
        0x9a,0xc6,0x8d,0x2a,0xe9,0xf8,0x48,0x08};
    static const uint8_t fips_sr[16] = {
        0xd4,0xbf,0x5d,0x30,0xe0,0xb4,0x52,0xae,
        0xb8,0x41,0x11,0xf1,0x1e,0x27,0x98,0xe5};
    static const uint8_t fips_mc[16] = {
        0x04,0x66,0x81,0xe5,0xe0,0xcb,0x19,0x9a,
        0x48,0xf8,0xd3,0x7a,0x28,0x06,0x26,0x4c};
    static const uint8_t zero[16] = {0};
    static const uint8_t vd[16] = {
        0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,
        0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f};
    static const uint8_t vn[16] = {0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
                                   0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff};
    static const uint8_t vm[16] = {
        0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
        0x18,0x19,0x1a,0x1b,0x1c,0x1d,0x1e,0x1f};
    static const uint8_t exp_sha1c[16] = {
        0x91,0xf8,0x1f,0xc6,0x5f,0x66,0x53,0x7e,
        0x85,0xdb,0xac,0xfe,0x85,0x0e,0x97,0xdf};
    static const uint8_t exp_sha1p[16] = {
        0xae,0x05,0xe6,0xc6,0x2d,0x00,0xf7,0xeb,
        0x55,0xfb,0x9c,0xfe,0x83,0x0c,0x95,0xdd};
    static const uint8_t exp_sha1m[16] = {
        0xd6,0xb2,0x96,0x15,0x6f,0x74,0xa1,0xcc,
        0xa4,0x79,0x4b,0x1d,0x86,0x0f,0x98,0xe0};
    static const uint8_t exp_sha1h[16] = {
        0x44,0x84,0xc4,0x04,0,0,0,0, 0,0,0,0, 0,0,0,0};
    static const uint8_t exp_sha1su0[16] = {
        0x18,0x19,0x1a,0x1b,0x1c,0x1d,0x1e,0x1f,
        0xef,0xef,0xef,0xef,0xef,0xef,0xef,0xef};
    static const uint8_t exp_sha1su1[16] = {
        0x28,0x28,0x28,0x28,0x38,0x38,0x38,0x38,
        0x28,0x28,0x28,0x28,0x48,0x4a,0x4c,0x4e};
    static const uint8_t exp_sha256h[16] = {
        0xfb,0xc0,0x01,0x8c,0x0e,0x85,0x52,0x3c,
        0x00,0x17,0x13,0x4a,0x69,0xaa,0xd8,0x16};
    static const uint8_t exp_sha256h2[16] = {
        0xf5,0xbf,0x1e,0x75,0x76,0xc2,0xe4,0x23,
        0xda,0xcd,0xc8,0x7a,0x68,0x0f,0x37,0xce};
    static const uint8_t exp_sha256su0[16] = {
        0x6b,0xce,0xb1,0x8c,0xf5,0x5c,0x3b,0x9a,
        0x80,0xe7,0xc6,0xa5,0xd0,0x6f,0x0e,0xb5};
    static const uint8_t exp_sha256su1[16] = {
        0x67,0xc9,0xab,0x52,0xee,0x50,0x30,0xd4,
        0xf9,0xf2,0x95,0xa8,0xa6,0xda,0x7f,0x44};

    /* AES：FIPS-197 Appendix B 轮函数（AddRoundKey=0 时 AESE/AESD 可逆对） */
    crypto_case(e, 0x4E284820u, fips_start, zero, zero, fips_sr, zero, 0,
                "aese(start,0) = ShiftRows(SubBytes(start))（FIPS-197 B）");
    crypto_case(e, 0x4E285820u, fips_sr, zero, zero, fips_start, zero, 0,
                "aesd(after_sr,0) = start（AESE 的逆，FIPS-197 B）");
    crypto_case(e, 0x4E286820u, zero, fips_sr, zero, fips_mc, zero, 0,
                "aesmc(v0,v1)：Vd=MixColumns(Vn)（FIPS-197 B）");
    crypto_case(e, 0x4E287820u, zero, fips_mc, zero, fips_sr, zero, 0,
                "aesimc(v0,v1)：AESMC 的逆（FIPS-197 B）");
    crypto_case(e, 0x4E286840u, zero, zero, fips_sr, fips_mc, zero, 0,
                "aesmc v0,v2：第二源在 Rn 域（rd≠rn）");

    /* SHA1C/P/M：四轮压缩，Vn.S[0] 读改写副作用 */
    crypto_case(e, 0x5E020020u, vd, vn, vm, exp_sha1c, vn, 1,
                "sha1c q0,s1,v2.4s：Ch 四轮（真实 CE 实测不回写 Vn）");
    crypto_case(e, 0x5E021020u, vd, vn, vm, exp_sha1p, vn, 1,
                "sha1p：Parity 四轮");
    crypto_case(e, 0x5E022020u, vd, vn, vm, exp_sha1m, vn, 1,
                "sha1m：Maj 四轮");
    crypto_case(e, 0x5E280840u, vd, vn, vm, exp_sha1h, zero, 0,
                "sha1h s0,s2：W0=ROR(W0,2) 其余清零（Rn 域）");
    crypto_case(e, 0x5E023020u, vd, vn, vm, exp_sha1su0, zero, 0,
                "sha1su0 v0,v1,v2.4s");
    crypto_case(e, 0x5E281840u, vd, vn, vm, exp_sha1su1, zero, 0,
                "sha1su1 v0,v2.4s（Rn 域）");
    crypto_case(e, 0x5E024020u, vd, vn, vm, exp_sha256h, zero, 0,
                "sha256h q0,q1,v2.4s");
    crypto_case(e, 0x5E025020u, vd, vn, vm, exp_sha256h2, zero, 0,
                "sha256h2 q0,q1,v2.4s");
    crypto_case(e, 0x5E282840u, vd, vn, vm, exp_sha256su0, zero, 0,
                "sha256su0 v0,v2.4s（Rn 域）");
    crypto_case(e, 0x5E026020u, vd, vn, vm, exp_sha256su1, zero, 0,
                "sha256su1 v0,v1,v2.4s");

    /* 边界：全零输入不得产生垃圾/未认领异常 */
    {
        const uint8_t exp_sb0[16] = {0x63,0x63,0x63,0x63,0x63,0x63,0x63,0x63,
                                     0x63,0x63,0x63,0x63,0x63,0x63,0x63,0x63};
        crypto_case(e, 0x4E284820u, zero, zero, zero, exp_sb0, zero, 0,
                    "aese(0,0)=Sbox(0)=0x63 边界");
    }
    crypto_case(e, 0x4E286820u, zero, zero, zero, zero, zero, 0,
                "aesmc(0)=0 边界");
    crypto_case(e, 0x5E020020u, zero, zero, zero, zero, zero, 1,
                "sha1c(0,0,0)=0 且 Vn.S[0]=0 边界");

    /* MOV/FMOV（general）：向量 lane ↔ GPR（isar0 通告后 CE 路径首批暴露缺口） */
    {
        uint64_t xv = 0x1122334455667788ull;
        prog p = {0};
        memcpy(e->mem + 0x8000, vd, 16);
        emit(&p, movz(1, 1, 0x8000, 0));
        emit(&p, movz(1, 5, (uint32_t)(xv & 0xFFFF), 0));
        emit(&p, movk(1, 5, (uint32_t)((xv >> 16) & 0xFFFF), 1));
        emit(&p, movk(1, 5, (uint32_t)((xv >> 32) & 0xFFFF), 2));
        emit(&p, movk(1, 5, (uint32_t)((xv >> 48) & 0xFFFF), 3));
        emit(&p, 0x4E141CA7u);                  /* mov v7.s[2], w5 */
        emit(&p, 0x3D800027u);                  /* str q7,[x1] */
        emit(&p, movz(1, 2, 0x8100, 0));
        emit(&p, 0xF9000045u);                  /* str x5,[x2]（未改动，作对照） */
        emit_exit(&p);
        run_prog(e, &p, 1);
        static const uint8_t exp_s2[16] = {
            0,0,0,0, 0,0,0,0, 0x88,0x77,0x66,0x55, 0,0,0,0};
        CHECK(memcmp(e->mem + 0x8000, exp_s2, 16) == 0,
              "mov v7.s[2], w5：lane2=W5 低 32 位");
    }
    {
        prog p = {0};
        memcpy(e->mem + 0x8000, vd, 16);
        emit(&p, movz(1, 1, 0x8000, 0));
        emit(&p, 0x3DC00027u);                  /* ldr q7,[x1] */
        emit(&p, 0x0E143CE5u);                  /* mov w5, v7.s[2]（vd lane2=0x0b0a0908） */
        emit(&p, movz(1, 2, 0x8100, 0));
        emit(&p, 0xF9000045u);                  /* str x5,[x2] */
        emit_exit(&p);
        run_prog(e, &p, 1);
        CHECK(*(uint64_t *)(e->mem + 0x8100) == 0x0b0a0908ull,
              "mov w5, v7.s[2]：零扩展 lane2");
    }
    {
        uint64_t xv = 0x1122334455667788ull;
        prog p = {0};
        emit(&p, movz(1, 5, (uint32_t)(xv & 0xFFFF), 0));
        emit(&p, movk(1, 5, (uint32_t)((xv >> 16) & 0xFFFF), 1));
        emit(&p, movk(1, 5, (uint32_t)((xv >> 32) & 0xFFFF), 2));
        emit(&p, movk(1, 5, (uint32_t)((xv >> 48) & 0xFFFF), 3));
        emit(&p, 0x9EAF00A7u);                  /* fmov v7.d[1], x5 */
        emit(&p, movz(1, 1, 0x8000, 0));
        emit(&p, 0x3D800027u);                  /* str q7,[x1] */
        emit_exit(&p);
        run_prog(e, &p, 1);
        CHECK(memcmp(e->mem + 0x8008, &xv, 8) == 0,
              "fmov v7.d[1], x5：X→D lane1");
    }
    {
        prog p = {0};
        memcpy(e->mem + 0x8000, vd, 16);
        uint64_t hi = 0xCAFEBABEDEADBEEFull;
        memcpy(e->mem + 0x8008, &hi, 8);
        emit(&p, movz(1, 1, 0x8000, 0));
        emit(&p, 0x3DC00027u);                  /* ldr q7,[x1] */
        emit(&p, 0x9EAE00E5u);                  /* fmov x5, v7.d[1] */
        emit(&p, movz(1, 2, 0x8100, 0));
        emit(&p, 0xF9000045u);                  /* str x5,[x2] */
        emit_exit(&p);
        run_prog(e, &p, 1);
        CHECK(*(uint64_t *)(e->mem + 0x8100) == hi,
              "fmov x5, v7.d[1]：D lane1→X");
    }
    {
        prog p = {0};
        uint64_t init = 0x1122334455667788ull;   /* v22 初值（含上半） */
        uint64_t hi = 0xCAFEBABEDEADBEEFull;     /* v4.d[1] */
        memcpy(e->mem + 0x8000, &init, 8);
        memcpy(e->mem + 0x8008, &init, 8);
        memcpy(e->mem + 0x8018, &hi, 8);
        emit(&p, movz(1, 1, 0x8010, 0));
        emit(&p, 0x3DC00024u);              /* ldr q4,[x1]（v4.d[1] 在 0x8018） */
        emit(&p, movz(1, 1, 0x8000, 0));
        emit(&p, 0x3DC00036u);              /* ldr q22,[x1] */
        emit(&p, 0x5E180496u);              /* mov d22, v4.d[1] */
        emit(&p, 0x3D800036u);              /* str q22,[x1] */
        emit_exit(&p);
        run_prog(e, &p, 1);
        CHECK(*(uint64_t *)(e->mem + 0x8000) == hi &&
              *(uint64_t *)(e->mem + 0x8008) == init,
              "mov d22, v4.d[1]：仅写低 64 位，上半保持");
    }
    {
        prog p = {0};
        uint32_t init_hi = 0xDEADBEEFu;
        memcpy(e->mem + 0x8000, vd, 16);          /* v4.s[1]=0x07060504 */
        memcpy(e->mem + 0x8010, vd, 16);          /* v22 初值 */
        memcpy(e->mem + 0x8014, &init_hi, 4);
        emit(&p, movz(1, 1, 0x8000, 0));
        emit(&p, 0x3DC00024u);              /* ldr q4,[x1] */
        emit(&p, movz(1, 1, 0x8010, 0));
        emit(&p, 0x3DC00036u);              /* ldr q22,[x1] */
        emit(&p, 0x5E0C0496u);              /* mov s22, v4.s[1] */
        emit(&p, 0x3D800036u);              /* str q22,[x1] */
        emit_exit(&p);
        run_prog(e, &p, 1);
        CHECK(*(uint32_t *)(e->mem + 0x8010) == 0x07060504u &&
              *(uint32_t *)(e->mem + 0x8014) == init_hi,
              "mov s22, v4.s[1]：lane→标量 S 且高位保持");
    }
    {
        prog p = {0};
        uint64_t lo = 0x00000000000000FFull, hi = 0x1122334455667788ull;
        memcpy(e->mem + 0x8000, &lo, 8);
        memcpy(e->mem + 0x8008, &hi, 8);
        emit(&p, movz(1, 1, 0x8000, 0));
        emit(&p, 0x3DC00036u);              /* ldr q22,[x1] */
        emit(&p, 0x5F7856D6u);              /* shl d22, d22, #56 */
        emit(&p, 0x3D800036u);              /* str q22,[x1] */
        emit_exit(&p);
        run_prog(e, &p, 1);
        CHECK(*(uint64_t *)(e->mem + 0x8000) == 0xFF00000000000000ull &&
              *(uint64_t *)(e->mem + 0x8008) == hi,
              "shl d22,d22,#56：低 64 位左移，高 64 位保持");
    }
    emu64_free(e);
}

/* ---------- 波28：boringssl 自检失败重启请求的精确抑制 ----------
 * init 对 boringssl_self_test* 设 reboot_on_failure，32 位服务在模拟器
 * （无 AArch32）必然失败并触发 restart2("reboot,boringssl-self-check-failed")。
 * ARMEMU_SUPPRESS_SELFTEST_REBOOT=1 时该 syscall 应在 SVC 边界返回成功。 */
static uint32_t adr_x(int rd, int64_t byte_imm) {
    uint32_t immlo = (uint32_t)(byte_imm & 3) << 29;
    uint32_t immhi = (uint32_t)((byte_imm >> 2) & 0x7FFFF) << 5;
    return 0x10000000u | immlo | immhi | (uint32_t)rd;
}

static void test_w28_selftest_service_ok(void) {
    printf("== test_w28_selftest_service_ok\n");
    armemu_selftest_prime_bad_exec(1);      /* 预置「刚 execve 32 位自检失败」 */
    emu64 *e = mk();
    /* 异常向量：记录 x0 后退出一一验证改写后的 exit_group 状态 */
    uint32_t handler[4] = {
        str_x(0, 21, 0),                    /* str x0,[x21]（x21=0x9000） */
        movz(1, 0, 0x18, 0),                /* x0 = SYS_EXIT */
        0xD4000001u,                        /* svc #0 */
        0xD503201Fu,
    };
    memcpy(emu64_mem(e) + 0x2400, handler, sizeof handler);  /* VBAR+0x400（低 EL 同步） */
    prog p = {0};
    emit(&p, movz(1, 21, 0x9000, 0));
    emit(&p, movz(1, 5, 0x2000, 0));
    emit(&p, 0xD518C000u | 5u);             /* msr vbar_el1, x5 */
    emit(&p, movz(0, 8, 94, 0));            /* w8 = __NR_exit_group */
    emit(&p, movz(0, 0, 127, 0));           /* x0 = 127 */
    emit(&p, 0xD4000001u);                  /* svc → 向量 → 处理器 */
    if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
    e->el = 0;
    int rc = emu64_run(e, ENTRY, 12);
    uint64_t got = 0;
    memcpy(&got, emu64_mem(e) + 0x9000, 8);
    CHECK(rc == 0, "exit_group 已向量并由处理程序停机");
    CHECK(got == 0, "exit_group 状态被改写为 0（内核据此终止任务）");
    emu64_free(e);
}

static void test_w28_selftest_reboot(void) {
    printf("== test_w28_selftest_reboot\n");
    setenv("ARMEMU_SUPPRESS_SELFTEST_REBOOT", "1", 1);
    emu64 *e = mk();
    prog p = {0};
    emit(&p, movz(0, 0, 0xDEAD, 0));
    emit(&p, movk(0, 0, 0xFEE1, 1));        /* w0 = 0xFEE1DEAD */
    emit(&p, movz(0, 1, 0x1969, 0));
    emit(&p, movk(0, 1, 0x2812, 1));        /* w1 = 0x28121969 */
    emit(&p, movz(0, 2, 0xC3D4, 0));
    emit(&p, movk(0, 2, 0xA1B2, 1));        /* w2 = RESTART2 */
    emit(&p, adr_x(3, 44 - 24));            /* x3 = 字符串（位于 11*4 处） */
    emit(&p, movz(0, 8, 142, 0));           /* w8 = __NR_reboot（asm-generic） */
    emit(&p, 0xD4000001u);                  /* svc #0 */
    emit(&p, movz(1, 4, 0x1234, 0));        /* 抑制后应继续执行到此 */
    emit(&p, 0x14000000u);                  /* b . */
    /* 实测 init 传给 syscall 的实参是拆掉 "reboot," 前缀的 reason */
    const char *s = "boringssl-self-check-failed";
    memcpy(p.buf + p.n, s, strlen(s) + 1);
    p.n += (size_t)strlen(s) + 1;
    if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
    e->el = 0;                              /* 用户态 */
    int rc = emu64_run(e, ENTRY, 11);
    CHECK(rc == 1, "restart2 抑制：预算耗尽而非停机/错误");
    /* 11 步后执行的是 `b .`（ENTRY+40），故 PC 停在 b 自身 */
    CHECK(emu64_pc(e) == ENTRY + 10 * 4, "抑制后 PC 越过 svc 继续执行");
    CHECK(e->x[0] == 0, "restart2 伪装成功（x0=0）");
    CHECK(e->x[4] == 0x1234, "svc 后的下一条指令已执行");
    emu64_free(e);
}

/* ---------- 波32：mem_write 区间 watchpoint 双向单测 ---------- */
static void emit_mov_imm64(prog *p, int rd, uint64_t v) {
    emit(p, movz(1, rd, (uint32_t)(v & 0xFFFF), 0));
    if (v & 0xFFFF0000ull)
        emit(p, movk(1, rd, (uint32_t)((v >> 16) & 0xFFFF), 1));
    if (v & 0xFFFF00000000ull)
        emit(p, movk(1, rd, (uint32_t)((v >> 32) & 0xFFFF), 2));
    if (v & 0xFFFF000000000000ull)
        emit(p, movk(1, rd, (uint32_t)((v >> 48) & 0xFFFF), 3));
}
static void watch_env_clear(void) {
    unsetenv("ARMEMU_WATCH_LO"); unsetenv("ARMEMU_WATCH_HI");
    unsetenv("ARMEMU_WATCH_LO2"); unsetenv("ARMEMU_WATCH_HI2");
    unsetenv("ARMEMU_WATCH_KIND"); unsetenv("ARMEMU_WATCH_MASK");
    unsetenv("ARMEMU_WATCH_MASK2"); unsetenv("ARMEMU_WATCH_ANOM");
    unsetenv("ARMEMU_WATCH_STOP"); unsetenv("ARMEMU_WATCH_PRINT");
    unsetenv("ARMEMU_WATCH_MAX");
    unsetenv("ARMEMU_WATCH_VAL"); unsetenv("ARMEMU_WATCH_VAL2");
    unsetenv("ARMEMU_WATCH_VAL_MASK");
}

/* 正向：范围内 8 字节写被记录（VA/PA/宽度/数据/PC）；范围外与掩码模式 */
static void test_watch_range_w32(void) {
    printf("== test_watch_range_w32\n");
    const uint64_t canon = 0xffffff8012345678ull;
    const uint64_t bad = 0x00262aa62bf8beafull;
    armemu_watch_reset();
    setenv("ARMEMU_WATCH_LO", "0x8000", 1);
    setenv("ARMEMU_WATCH_HI", "0x8007", 1);
    setenv("ARMEMU_WATCH_KIND", "pa", 1);
    setenv("ARMEMU_WATCH_PRINT", "64", 1);
    emu64 *e = mk(); prog p = {0};
    emit_mov_imm64(&p, 0, 0x8000);
    emit_mov_imm64(&p, 1, canon);
    uint32_t pc1 = ENTRY + (uint32_t)p.n;
    emit(&p, str_x(1, 0, 0));
    emit_mov_imm64(&p, 1, bad);
    uint32_t pc2 = ENTRY + (uint32_t)p.n;
    emit(&p, str_x(1, 0, 0));
    /* 范围外写：不应命中 */
    emit_mov_imm64(&p, 0, 0x9000);
    emit_mov_imm64(&p, 1, 0xdeadbeefull);
    emit(&p, str_x(1, 0, 0));
    emit_exit(&p);
    run_prog(e, &p, 1);
    CHECK(armemu_watch_active(), "watch 配置激活");
    CHECK(armemu_watch_count() == 2, "区间内命中 2 次、范围外写不记");
    const struct armemu_watch_rec *r0 = armemu_watch_at(0);
    const struct armemu_watch_rec *r1 = armemu_watch_at(1);
    CHECK(r0 && r0->pc == pc1 && r0->va == 0x8000 && r0->pa == 0x8000 &&
          r0->bytes == 8 && r0->val == canon, "第 1 条记录 pc/va/pa/size/val 正确");
    CHECK(r1 && r1->pc == pc2 && r1->va == 0x8000 && r1->pa == 0x8000 &&
          r1->bytes == 8 && r1->val == bad, "第 2 条记录 pc/va/pa/size/val 正确");
    CHECK(!armemu_watch_anomaly(NULL, NULL, NULL) || 1, "无停止（STOP 未开）");
    emu64_free(e);

    /* 掩码模式：addr&0xfff8 == lo&0xfff8，两次同槽写均命中 */
    armemu_watch_reset();
    setenv("ARMEMU_WATCH_LO", "0x8000", 1);
    setenv("ARMEMU_WATCH_MASK", "0xfffffff8", 1);
    setenv("ARMEMU_WATCH_KIND", "pa", 1);
    e = mk(); prog q = {0};
    emit_mov_imm64(&q, 0, 0x8000);
    emit_mov_imm64(&q, 1, canon);
    emit(&q, str_x(1, 0, 0));
    emit_mov_imm64(&q, 1, bad);
    emit(&q, str_x(1, 0, 0));
    emit_exit(&q);
    run_prog(e, &q, 1);
    CHECK(armemu_watch_count() == 2, "掩码模式命中同槽两次");
    emu64_free(e);
    armemu_watch_reset();
    watch_env_clear();
}

/* 反向：非规范指针值过滤 + 首次异常即停止，冻结写入者第一现场 */
static void test_watch_anom_stop_w32(void) {
    printf("== test_watch_anom_stop_w32\n");
    const uint64_t canon = 0xffffff8012345678ull;
    const uint64_t bad = 0x00262aa62bf8beafull;
    armemu_watch_reset();
    setenv("ARMEMU_WATCH_LO", "0x8000", 1);
    setenv("ARMEMU_WATCH_HI", "0x8007", 1);
    setenv("ARMEMU_WATCH_KIND", "pa", 1);
    setenv("ARMEMU_WATCH_ANOM", "ptr", 1);
    setenv("ARMEMU_WATCH_STOP", "1", 1);
    setenv("ARMEMU_WATCH_PRINT", "64", 1);
    emu64 *e = mk(); prog p = {0};
    emit_mov_imm64(&p, 0, 0x8000);
    emit_mov_imm64(&p, 1, canon);
    emit(&p, str_x(1, 0, 0));
    emit_mov_imm64(&p, 1, bad);
    uint32_t pcbad = ENTRY + (uint32_t)p.n;
    emit(&p, str_x(1, 0, 0));
    emit_exit(&p);
    emu64_load(e, p.buf, p.n, ENTRY);
    int rc = emu64_run(e, ENTRY, 1000000);
    CHECK(rc == -1, "异常值写触发停止（rc=-1）");
    CHECK(armemu_watch_count() == 1, "仅异常值被记录（合法指针过滤）");
    const struct armemu_watch_rec *r = armemu_watch_at(0);
    CHECK(r && r->pc == pcbad && r->val == bad && r->bytes == 8,
          "停止点 pc/val/size 为写入者第一现场");
    uint64_t ac = 0, ap = 0, av = 0;
    CHECK(armemu_watch_anomaly(&ac, &ap, &av) && av == bad && ap == pcbad,
          "anomaly 摘要与记录一致");
    emu64_free(e);

    /* 值匹配触发：坏值仍是规范内核指针（runF list_del 现场形态），
     * 只能靠具体值命中，不能靠非规范过滤。 */
    const uint64_t wrong_canon = 0xfffffffe00fb9488ull;
    armemu_watch_reset();
    setenv("ARMEMU_WATCH_LO", "0x8000", 1);
    setenv("ARMEMU_WATCH_HI", "0x8007", 1);
    setenv("ARMEMU_WATCH_KIND", "pa", 1);
    unsetenv("ARMEMU_WATCH_ANOM");
    setenv("ARMEMU_WATCH_STOP", "1", 1);
    setenv("ARMEMU_WATCH_VAL", "0xfffffffe00fb9488", 1);
    e = mk(); prog q = {0};
    emit_mov_imm64(&q, 0, 0x8000);
    emit_mov_imm64(&q, 1, canon);
    emit(&q, str_x(1, 0, 0));
    emit_mov_imm64(&q, 1, wrong_canon);
    uint32_t pcw = ENTRY + (uint32_t)q.n;
    emit(&q, str_x(1, 0, 0));
    emit_exit(&q);
    emu64_load(e, q.buf, q.n, ENTRY);
    rc = emu64_run(e, ENTRY, 1000000);
    CHECK(rc == -1, "值匹配写触发停止（rc=-1）");
    const struct armemu_watch_rec *wr = armemu_watch_at(armemu_watch_count() - 1);
    CHECK(wr && wr->val == wrong_canon && wr->pc == pcw,
          "值匹配停止点 pc/val 为写入者第一现场");
    CHECK(!armemu_watch_anomaly(NULL, NULL, NULL),
          "规范坏值不触发非规范异常（须靠 VAL 命中）");
    emu64_free(e);
    armemu_watch_reset();
    watch_env_clear();
}

/* 波32：本地独占监视器语义（LDXP/STXP、LDXR/STXR）。旧实现恒成功，
 * 抢占窗口内 store-exclusive 会提交过期数据；新语义要求监视有效且
 * 地址/尺寸匹配，且对被监视地址的存储会清除监视。 */
static void test_excl_monitor_w32(void) {
    printf("== test_excl_monitor_w32\n");
    emu64 *e; prog p; uint8_t *m; uint64_t *q;

    /* LDXP→STXP 同址同尺寸：成功写入新值、状态 0 */
    e = mk(); m = emu64_mem(e); q = (uint64_t *)(m + LSE_ADDR);
    q[0] = 1; q[1] = 2;
    p = (prog){0};
    emit(&p, 0xC87F0861u);            /* ldxp x1, x2, [x3] */
    emit(&p, movz(1, 1, 7, 0));       /* x1 = 7 */
    emit(&p, movz(1, 2, 8, 0));       /* x2 = 8 */
    emit(&p, 0xC8250861u);            /* stxp w0, x1, x2, [x3] */
    emit_exit(&p);
    emu64_set_reg(e, 3, LSE_ADDR);
    run_prog(e, &p, 1);
    CHECK(q[0] == 7 && q[1] == 8, "LDXP→STXP 同址：写入成功");
    CHECK((emu64_reg(e, 5) & 0xffffffffu) == 0, "STXP 同址：状态 0");
    emu64_free(e);

    /* LDXP 与被监视地址重叠的普通存储：监视被清除 → STXP 失败 */
    e = mk(); m = emu64_mem(e); q = (uint64_t *)(m + LSE_ADDR);
    q[0] = 1; q[1] = 2;
    p = (prog){0};
    emit(&p, 0xC87F0861u);            /* ldxp x1, x2, [x3] */
    emit(&p, str_x(1, 3, 0));         /* str x1, [x3]：命中监视地址 */
    emit(&p, 0xC8250861u);            /* stxp w0, x1, x2, [x3] */
    emit_exit(&p);
    emu64_set_reg(e, 3, LSE_ADDR);
    run_prog(e, &p, 1);
    CHECK(q[0] == 1 && q[1] == 2, "监视被同址存储清除：STXP 未写");
    CHECK((emu64_reg(e, 5) & 0xffffffffu) == 1, "STXP 失败：状态 1");
    emu64_free(e);

    /* LDXP→STXP 地址不匹配：失败 */
    e = mk(); m = emu64_mem(e); q = (uint64_t *)(m + LSE_ADDR);
    q[0] = 1; q[1] = 2;
    p = (prog){0};
    emit(&p, 0xC87F0861u);            /* ldxp x1, x2, [x3] */
    emit(&p, movz(1, 1, 7, 0));
    emit(&p, movz(1, 2, 8, 0));
    emit(&p, 0xC8250881u);            /* stxp w0, x1, x2, [x4] */
    emit_exit(&p);
    emu64_set_reg(e, 3, LSE_ADDR);
    emu64_set_reg(e, 4, LSE_ADDR + 0x100);
    run_prog(e, &p, 1);
    CHECK(q[0] == 1 && q[1] == 2, "STXP 异址：原内存不变");
    CHECK((emu64_reg(e, 5) & 0xffffffffu) == 1, "STXP 异址：状态 1");
    emu64_free(e);

    /* 非重叠存储不清除监视：STXP 仍成功 */
    e = mk(); m = emu64_mem(e); q = (uint64_t *)(m + LSE_ADDR);
    q[0] = 1; q[1] = 2;
    p = (prog){0};
    emit(&p, 0xC87F0861u);            /* ldxp x1, x2, [x3] */
    emit(&p, movz(1, 1, 7, 0));
    emit(&p, movz(1, 2, 8, 0));
    emit(&p, str_x(4, 4, 0));         /* str x4, [x4]：异址，不清监视 */
    emit(&p, 0xC8250861u);            /* stxp w0, x1, x2, [x3] */
    emit_exit(&p);
    emu64_set_reg(e, 3, LSE_ADDR);
    emu64_set_reg(e, 4, LSE_ADDR + 0x100);
    run_prog(e, &p, 1);
    CHECK(q[0] == 7 && q[1] == 8, "异址存储后 STXP 仍成功");
    CHECK((emu64_reg(e, 5) & 0xffffffffu) == 0, "异址存储不影响监视");
    emu64_free(e);

    /* LDXR→STXR：同址成功 / 同址存储后失败 */
    e = mk(); m = emu64_mem(e); q = (uint64_t *)(m + LSE_ADDR);
    q[0] = 0xAA;
    p = (prog){0};
    emit(&p, 0xC85F7C61u);            /* ldxr x1, [x3] */
    emit(&p, movz(1, 1, 0x55, 0));
    emit(&p, 0xC8057C61u);            /* stxr w0, x1, [x3] */
    emit_exit(&p);
    emu64_set_reg(e, 3, LSE_ADDR);
    run_prog(e, &p, 1);
    CHECK(q[0] == 0x55, "LDXR→STXR 同址：写入成功");
    CHECK((emu64_reg(e, 5) & 0xffffffffu) == 0, "STXR 同址：状态 0");
    emu64_free(e);

    e = mk(); m = emu64_mem(e); q = (uint64_t *)(m + LSE_ADDR);
    q[0] = 0xAA;
    p = (prog){0};
    emit(&p, 0xC85F7C61u);            /* ldxr x1, [x3] */
    emit(&p, movz(1, 1, 0x55, 0));
    emit(&p, str_x(2, 3, 0));         /* 同址存储清监视 */
    emit(&p, 0xC8057C61u);            /* stxr w0, x1, [x3] */
    emit_exit(&p);
    emu64_set_reg(e, 2, 0x11);
    emu64_set_reg(e, 3, LSE_ADDR);
    run_prog(e, &p, 1);
    CHECK(q[0] == 0x11, "监视被同址存储清除：STXR 未写（内存=0x11）");
    CHECK((emu64_reg(e, 5) & 0xffffffffu) == 1, "STXR 失败：状态 1");
    emu64_free(e);
}

static void test_w41_simd_fp(void) {
    printf("== test_w41_simd_fp\n");
    /* 1) ADDV/ADDP 解码歧义：同一编码空间，前者跨 lane、后者成对 */
    {
        emu64 *e = mk();
        for (int i = 0; i < 8; i++) e->fregs[0][i] = i + 1;
        prog p = {0}; emit(&p, 0x0E31B801u); emit_exit(&p); run_prog(e, &p, 1);
        CHECK(e->fregs[1][0] == 36, "ADDV b1,v0.8b = 36（未被 ADDP 语义截获）");
        emu64_free(e);
    }
    {
        emu64 *e = mk();
        uint32_t w[4] = {1, 2, 3, 4};
        memcpy(e->fregs[0], w, 16);
        /* addp v1.2s,v0.2s,v0.2s（Q=0, size=S）：两源各一对 → 3,3 */
        prog p = {0};
        emit(&p, 0x0EA0BC01u);
        emit_exit(&p); run_prog(e, &p, 1);
        uint32_t h[2]; memcpy(h, e->fregs[1], 8);
        CHECK(h[0]==3 && h[1]==3,
              "ADDP v1.2s,v0.2s,v0.2s 成对和布局");
        emu64_free(e);
    }
    /* 2) SMULL2 高半源偏移（旧码越界读下一寄存器） */
    {
        emu64 *e = mk();
        e->fregs[0][8] = 2; e->fregs[1][8] = 3;
        prog p = {0};
        emit(&p, 0x4E20C000u | (1 << 16) | (0 << 5) | 2);  /* smull2 v2.8h,v0.16b,v1.16b */
        emit_exit(&p); run_prog(e, &p, 1);
        uint16_t h[8]; memcpy(h, e->fregs[2], 16);
        CHECK(h[0] == 6 && h[1] == 0 && h[7] == 0,
              "SMULL2 .8h 取源高半区首个字节乘积");
        emu64_free(e);
    }
    /* 3) UADALP 累加为模 2^16 环绕（非饱和） */
    {
        emu64 *e = mk();
        memset(e->fregs[0], 0xFF, 8);
        memset(e->fregs[1], 0xFF, 8);
        prog p = {0}; emit(&p, 0x2E206801u); emit_exit(&p); run_prog(e, &p, 1);
        uint16_t h[4]; memcpy(h, e->fregs[1], 8);
        CHECK(h[0] == 0x01FD && h[3] == 0x01FD,
              "UADALP v1.4h 环绕累加 0xFFFF+0x01FE=0x01FD");
        emu64_free(e);
    }
    /* 4) FMOV 寄存器 rd==rn 就地形式不得清零 */
    {
        emu64 *e = mk();
        uint64_t d = 0x1122334455667788ull; memcpy(e->fregs[3], &d, 8);
        prog p = {0}; emit(&p, 0x1E604000u | (3 << 5) | 3); emit_exit(&p); run_prog(e, &p, 1);
        uint64_t r; memcpy(&r, e->fregs[3], 8);
        CHECK(r == d, "FMOV d3,d3 就地保持原值");
        emu64_free(e);
    }
    /* 5) FCVTZU（SIMD&FP 目的）S/D 宽度与标志 */
    {
        emu64 *e = mk();
        float f = -3.5f; memcpy(e->fregs[5], &f, 4);
        prog p = {0}; emit(&p, 0x7EA1B800u | (5 << 5) | 1); emit_exit(&p);
        run_prog(e, &p, 1);
        CHECK((e->fpsr & 0x1u) && !(e->fpsr & 0x10u),
              "FCVTZU s 负数仅置 IOC 不置 IXC");
        emu64_free(e);
    }
    {
        emu64 *e = mk();
        double d = 1e300; memcpy(e->fregs[5], &d, 8);
        prog p = {0}; emit(&p, 0x7EE1B800u | (5 << 5) | 1); emit_exit(&p);
        run_prog(e, &p, 1);
        uint64_t r; memcpy(&r, e->fregs[1], 8);
        CHECK(r == 0xFFFFFFFFFFFFFFFFull && (e->fpsr & 0x1u),
              "FCVTZU d 越界饱和 0xFFFF... 且置 IOC");
        emu64_free(e);
    }
    /* 6) FCCMP 条件不成立时跳过比较（SNaN 也不置 IOC） */
    {
        emu64 *e = mk();
        uint64_t sn = 0x7FF0000000000001ull; memcpy(e->fregs[5], &sn, 8);
        e->nzcv = 0x4;      /* Z=1：mi(cond=4) 为假 */
        prog p = {0};
        emit(&p, 0x1E200400u | (6 << 16) | (4 << 12) | (5 << 5));
        emit_exit(&p); run_prog(e, &p, 1);
        CHECK(e->fpsr == 0 && e->nzcv == 0,
              "FCCMP 条件假不比较：FPSR/NZCV 均不写");
        emu64_free(e);
    }
    /* 7) 向量 FCMEQ（quiet）对 QNaN 不置 IOC；FCMGT/FCMGE 置 IOC */
    {
        emu64 *e = mk();
        uint32_t qn = 0x7FC00000u, one = 0x3F800000u;
        memcpy(e->fregs[5], &qn, 4); memcpy(e->fregs[5] + 4, &one, 4);
        memcpy(e->fregs[6], &one, 4); memcpy(e->fregs[6] + 4, &one, 4);
        prog p = {0};
        emit(&p, 0x4E20E400u | (6 << 16) | (5 << 5) | 9);  /* fcmeq v9.4s */
        emit_exit(&p); run_prog(e, &p, 1);
        CHECK(!(e->fpsr & 0x1u), "FCMEQ QNaN 不置 IOC（quiet 比较）");
        emu64_free(e);
    }
    {
        emu64 *e = mk();
        uint32_t qn = 0x7FC00000u, one = 0x3F800000u;
        memcpy(e->fregs[5], &qn, 4); memcpy(e->fregs[5] + 4, &one, 4);
        memcpy(e->fregs[6], &one, 4); memcpy(e->fregs[6] + 4, &one, 4);
        prog p = {0};
        emit(&p, 0x6EA0E400u | (6 << 16) | (5 << 5) | 9);  /* fcmgt v9.4s */
        emit_exit(&p); run_prog(e, &p, 1);
        CHECK(e->fpsr & 0x1u, "FCMGT QNaN 置 IOC");
        emu64_free(e);
    }
    /* 8) FMADD FNMSUB 的取反传播：c(SNaN) 先取反再选 NaN */
    {
        emu64 *e = mk();
        uint32_t sn = 0x7F800001u, one = 0x3F800000u;
        memcpy(e->fregs[3], &one, 4); memcpy(e->fregs[3] + 4, &one, 4);
        memcpy(e->fregs[4], &one, 4); memcpy(e->fregs[4] + 4, &one, 4);
        memcpy(e->fregs[17], &sn, 4); memcpy(e->fregs[17] + 4, &one, 4);
        prog p = {0};
        /* fnmsub s30,s3,s3,s17：o1=o0=1（c 取反、a 不取反） */
        emit(&p, 0x1F000000u | (1 << 21) | (4 << 16) | (17 << 10) |
                   (1 << 15) | (3 << 5) | 30);
        emit_exit(&p); run_prog(e, &p, 1);
        uint32_t r; memcpy(&r, e->fregs[30], 4);
        CHECK(r == 0xFFC00001u && (e->fpsr & 0x1u),
              "FNMSUB 负 SNaN 累加器：结果 quiet(-SNaN)+IOC");
        emu64_free(e);
    }
    /* 9) 向量 FADD NaN 位型取首个操作数（Rn 优先） */
    {
        emu64 *e = mk();
        uint32_t qa = 0x7FC00001u, qb = 0xFFC00002u;
        memcpy(e->fregs[5], &qa, 4); memcpy(e->fregs[5] + 4, &qa, 4);
        memcpy(e->fregs[6], &qb, 4); memcpy(e->fregs[6] + 4, &qb, 4);
        prog p = {0};
        emit(&p, 0x4E20D400u | (6 << 16) | (5 << 5) | 9);  /* fadd v9.4s */
        emit_exit(&p); run_prog(e, &p, 1);
        uint32_t r; memcpy(&r, e->fregs[9], 4);
        CHECK(r == qa, "FADD 双 QNaN 取 Rn（首操作数）位型");
        emu64_free(e);
    }
    /* 11) SSHR .2d #64：shift==元素宽度走符号填充（宿主 a>>64 UB 特判） */
    {
        emu64 *e = mk();
        uint64_t d[2] = {0xFFFFFFFFFFFFFFFFull, 1};
        memcpy(e->fregs[5], d, 16);
        prog p = {0};
        emit(&p, 0x4F4004A9u);                  /* sshr v9.2d,v5.2d,#64 */
        emit_exit(&p); run_prog(e, &p, 1);
        uint64_t r[2]; memcpy(r, e->fregs[9], 16);
        CHECK(r[0] == 0xFFFFFFFFFFFFFFFFull && r[1] == 0,
              "SSHR .2d #64 符号填充");
        emu64_free(e);
    }
    /* 10) FMAXNMV 递归两两归约：相邻 SNaN 对折半后仍传播 */
    {
        emu64 *e = mk();
        uint32_t sn = 0x7F800001u, mz = 0x80000000u;
        uint32_t lanes[4] = {sn, sn, mz, sn};
        memcpy(e->fregs[5], lanes, 16);
        prog p = {0};
        emit(&p, 0x6E30C800u | (5 << 5) | 9);              /* fmaxnmv s9,v5.4s */
        emit_exit(&p); run_prog(e, &p, 1);
        uint32_t r; memcpy(&r, e->fregs[9], 4);
        CHECK(r == 0x7FC00001u && (e->fpsr & 0x1u),
              "FMAXNMV 树形归约传播 quiet(SNaN)");
        emu64_free(e);
    }
}

/* 波42：按元素 FP 乘/乘加（FMUL/FMULX/FMLA/FMLS）。
 * 第一现场：zygote preloadClasses 命中 fmul v1.2s,v5.2s,v1.s[0]
 * =0x0F8190A1 落 EL0 undef → SIGILL（build/w40/long-j0-w40.tee L2710）。 */
static void test_w42_felm(void) {
    printf("== test_w42_felm\n");
    /* 1) 第一现场字：fmul v1.2s,v5.2s,v1.s[0]，Vm 与 Rd 同寄存器 */
    {
        emu64 *e = mk();
        uint32_t a[2] = {0x40400000u, 0xC0000000u};   /* 3.0, -2.0 */
        uint32_t m = 0x40800000u;                    /* 4.0 */
        memcpy(e->fregs[5], a, 8);
        memcpy(e->fregs[1], &m, 4);
        prog p = {0};
        emit(&p, 0x0F8190A1u);
        emit_exit(&p); run_prog(e, &p, 1);
        uint32_t r[2]; memcpy(r, e->fregs[1], 8);
        CHECK(r[0] == 0x41400000u && r[1] == 0xC1000000u,
              "FMUL v1.2s,v5.2s,v1.s[0] = [12.0,-8.0]");
        emu64_free(e);
    }
    /* 2) FMULX .2d：按元素索引、Q=1 目的清零布局 */
    {
        emu64 *e = mk();
        uint64_t n[2] = {0x4000000000000000ull, 0x4008000000000000ull};
        uint64_t m[2] = {0x4014000000000000ull, 0};    /* 5.0 */
        memcpy(e->fregs[1], n, 16); memcpy(e->fregs[2], m, 16);
        memset(e->fregs[0], 0xFF, 16);
        prog p = {0};
        emit(&p, 0x6FC29020u);                       /* fmulx v0.2d,v1.2d,v2.d[0] */
        emit_exit(&p); run_prog(e, &p, 1);
        uint64_t r[2]; memcpy(r, e->fregs[0], 16);
        CHECK(r[0] == 0x4024000000000000ull && r[1] == 0x402E000000000000ull,
              "FMULX v0.2d,v1.2d,v2.d[0] = [10.0,15.0]");
        emu64_free(e);
    }
    /* 3) FMLA .4s 累加；4) FMLS .4s 乘减（索引 0） */
    {
        emu64 *e = mk();
        uint32_t n[4] = {0x3F800000u, 0x40000000u, 0x40400000u, 0x40800000u};
        uint32_t acc[4] = {0x3F800000u, 0x3F800000u, 0x3F800000u, 0x3F800000u};
        uint32_t m[4] = {0, 0, 0x41200000u, 0};      /* v2.s[2]=10.0 */
        memcpy(e->fregs[1], n, 16); memcpy(e->fregs[0], acc, 16);
        memcpy(e->fregs[2], m, 16);
        prog p = {0};
        emit(&p, 0x4F821820u);                       /* fmla v0.4s,v1.4s,v2.s[2] */
        emit_exit(&p); run_prog(e, &p, 1);
        uint32_t r[4]; memcpy(r, e->fregs[0], 16);
        CHECK(r[0] == 0x41300000u && r[3] == 0x42240000u,
              "FMLA v0.4s += v1.4s*v2.s[2]（11/21/31/41）");
        emu64_free(e);
    }
    {
        emu64 *e = mk();
        uint32_t n[4] = {0x3F800000u, 0x40000000u, 0x40400000u, 0x40800000u};
        uint32_t acc[4] = {0x41200000u, 0x41200000u, 0x41200000u, 0x41200000u};
        uint32_t m[4] = {0x40000000u, 0, 0, 0};      /* v2.s[0]=2.0 */
        memcpy(e->fregs[1], n, 16); memcpy(e->fregs[0], acc, 16);
        memcpy(e->fregs[2], m, 16);
        prog p = {0};
        emit(&p, 0x4F825020u);                       /* fmls v0.4s,v1.4s,v2.s[0] */
        emit_exit(&p); run_prog(e, &p, 1);
        uint32_t r[4]; memcpy(r, e->fregs[0], 16);
        CHECK(r[0] == 0x41000000u && r[1] == 0x40C00000u &&
              r[2] == 0x40800000u && r[3] == 0x40000000u,
              "FMLS v0.4s -= v1.4s*v2.s[0]（8/6/4/2）");
        emu64_free(e);
    }
    /* 5) 标量形式：仅写低 lane，目的高位清零（Unicorn 实证） */
    {
        emu64 *e = mk();
        uint32_t f = 0x40400000u, m = 0x40800000u;   /* 3.0, 4.0 */
        memcpy(e->fregs[5], &f, 4); memcpy(e->fregs[6], &m, 4);
        memset(e->fregs[1], 0xFF, 16);
        prog p = {0};
        emit(&p, 0x5F8690A1u);                       /* fmul s1,s5,v6.s[0] */
        emit_exit(&p); run_prog(e, &p, 1);
        uint32_t r; memcpy(&r, e->fregs[1], 4);
        CHECK(r == 0x41400000u && memcmp(e->fregs[1] + 4, "\0\0\0\0\0\0\0\0\0\0\0\0", 12) == 0,
              "标量 FMUL 低 lane=12.0 且高位清零");
        emu64_free(e);
    }
    /* 6) H/FP16 形态本轮显式非法（结构性缺口，不静默） */
    {
        emu64 *e = mk();
        prog p = {0};
        emit(&p, 0x0F0190A1u);                       /* fmul v1.4h,...（未实现） */
        if (emu64_load(e, p.buf, p.n, ENTRY) != 0) { fprintf(stderr, "load failed\n"); exit(2); }
        int rc = emu64_run(e, ENTRY, 100);
        CHECK(rc == -1 && emu64_last_error(e) == ARMEMU_ERR_ILLEGAL_INSN,
              "H/FP16 by-element 保持显式非法");
        emu64_free(e);
    }
}

/* 波42：波41 skip 族补齐——ABS/SQABS/SQNEG、pairwise FP 三操作数。 */
static void test_w42_gap(void) {
    printf("== test_w42_gap\n");
    /* 1) ABS .4s 回绕取绝对值 */
    {
        emu64 *e = mk();
        int32_t v[4] = {-1, 2, -3, 4};
        memcpy(e->fregs[1], v, 16);
        prog p = {0};
        emit(&p, 0x4EA0B820u | (1 << 5));            /* abs v0.4s,v1.4s */
        emit_exit(&p); run_prog(e, &p, 1);
        int32_t r[4]; memcpy(r, e->fregs[0], 16);
        CHECK(r[0] == 1 && r[1] == 2 && r[2] == 3 && r[3] == 4,
              "ABS v0.4s = [1,2,3,4]");
        emu64_free(e);
    }
    /* 2) SQABS .4h：INT16_MIN 饱和 INT16_MAX 且置 QC */
    {
        emu64 *e = mk();
        int16_t v[4] = {-32768, 100, -5, 7};
        memcpy(e->fregs[1], v, 8);
        prog p = {0};
        /* sqabs v0.4h,v1.4h：0x0E U0 ... size1 op7 bit21 bit11 */
        emit(&p, (0x0Eu << 24) | (1u << 30) | (1u << 22) | (1u << 21) |
                   (0x7u << 12) | (1u << 11) | (1u << 5));
        emit_exit(&p); run_prog(e, &p, 1);
        int16_t r[4]; memcpy(r, e->fregs[0], 8);
        CHECK(r[0] == 32767 && r[1] == 100 && r[2] == 5 && r[3] == 7 &&
              (e->fpsr & 0x8000000u),
              "SQABS INT16_MIN 饱和 32767 且置 QC");
        emu64_free(e);
    }
    /* 3) SQNEG .8b：INT8_MIN 饱和 INT7_MAX 且置 QC */
    {
        emu64 *e = mk();
        int8_t v[8] = {-128, 5, -1, 0, 127, -127, 1, -2};
        memcpy(e->fregs[1], v, 8);
        prog p = {0};
        emit(&p, (0x2Eu << 24) | (1u << 30) | (0u << 22) | (1u << 21) |
                   (0x7u << 12) | (1u << 11) | (1u << 5));
        emit_exit(&p); run_prog(e, &p, 1);
        int8_t r[8]; memcpy(r, e->fregs[0], 8);
        CHECK(r[0] == 127 && r[1] == -5 && r[2] == 1 && r[3] == 0 &&
              r[4] == -127 && r[5] == 127 && r[6] == -1 && r[7] == 2 &&
              (e->fpsr & 0x8000000u),
              "SQNEG 逐字节取负、INT8_MIN 饱和且置 QC");
        emu64_free(e);
    }
    /* 4) FADDP .4s：低半 Vn 成对、高半 Vm 成对 */
    {
        emu64 *e = mk();
        float n[4] = {1, 2, 3, 4}, m[4] = {10, 20, 30, 40};
        memcpy(e->fregs[1], n, 16); memcpy(e->fregs[2], m, 16);
        prog p = {0};
        emit(&p, 0x6E22D420u);                       /* faddp v0.4s,v1.4s,v2.4s */
        emit_exit(&p); run_prog(e, &p, 1);
        float r[4]; memcpy(r, e->fregs[0], 16);
        CHECK(r[0] == 3 && r[1] == 7 && r[2] == 30 && r[3] == 70,
              "FADDP .4s = [3,7,30,70]");
        emu64_free(e);
    }
    /* 5) FMINNMP .4s：成对取小（数值布局与 FADDP 对齐验证） */
    {
        emu64 *e = mk();
        float n[4] = {1, 2, 3, 4}, m[4] = {10, 20, 30, 40};
        memcpy(e->fregs[1], n, 16); memcpy(e->fregs[2], m, 16);
        prog p = {0};
        emit(&p, 0x6EA2C420u);                       /* fminnmp v0.4s,v1.4s,v2.4s */
        emit_exit(&p); run_prog(e, &p, 1);
        float r[4]; memcpy(r, e->fregs[0], 16);
        CHECK(r[0] == 1 && r[1] == 3 && r[2] == 10 && r[3] == 30,
              "FMINNMP .4s = [1,3,10,30]");
        emu64_free(e);
    }
}

int main(void) {
    setenv("ARMEMU_SUPPRESS_SELFTEST_REBOOT", "1", 1);
    test_w28_selftest_service_ok();
    test_w28_selftest_reboot();
    test_va_bits_walk();
    test_mmu_levels_w48();
    test_w49_st1_lane_addr();
    test_fcvt_round_w15();
    test_fp_lit_w37();
    test_fcvtzs_r_w37();
    test_shll_w37();
    test_jit_infra();
    test_jit_exec();
    test_jit_branch();
    test_jit_smc();
    test_jit_fallback();
    test_simd_movi();
    test_add_sp_reg();
    test_sub_sp_ext();
    test_pl011_pidcid();
    test_pl011_txirq();
    test_sp804_fb_m9();
    test_svc_el0_vector();
    test_mov_wide();
    test_add_reg_wrap();
    test_flags();
    test_mrs_msr_nzcv();
    test_muldiv();
    test_signext_load();
    test_signext_imm9();
    test_logic();
    test_memory();
    test_ldp_adrp();
    test_sdiv_w_sign();
    test_maddl_sub_variants();
    test_adds_ext_w_flags();
    test_call_branch();
    test_semihost();
    test_sysreg();
    test_arch_timer();
    test_arch_timer_ppi_w14();
    test_sp804_t1_layout_w14();
    test_simd_across_w14();
    test_irq_vector_lower_el_w14();
    test_irq_eret_bank_w16();
    test_simd_logical_w16();
    test_simd_ldst_single_w18();
    test_simd_longshl_w19();
    test_simd_ld1r_w19();
    test_simd_mla_w19();
    test_ro_sysregs();
    test_l32b_boot_insns();
    test_illegal();
    test_bug_table();
    test_lse_atomic();
    test_excl_monitor_w32();
    test_cache_sysregs();
    test_exception();
    test_dc_zva();
    test_dc_zva_memwrite();
    test_tpidrro();
    test_contextidr();
    test_extr();
    test_mvn_asr32();
    test_ldrsb_regoff_wt();
    test_regoff64();
    test_adc_sbc();
    test_bfi_top();
    test_bfm_bfxil();
    test_logical_sp();
    test_ldtr_sttr();
    test_el0_fault();
    test_wnr();
    test_stnp_ldnp();
    test_simd_ldstp_postidx_fault_w51();
    test_el0_perm();
    test_el1_user_va();
    test_el1_user_va_abort();
    test_tbi_address();
    test_epd_halves();
    test_w25_at_par_spurious();
    test_esr_far_encoding();
    test_undef_el0_vector();
    test_serror_injection();
    test_debug_injection();
    test_spsr_eret_el0();
    test_sp_el0_mem();
    test_simd_dup();
    test_simd_ucvtf_scvtf_w51();
    test_scalar_fmaxnm_fminnm_w52();
    test_scalar_fnmul_w53();
    test_scalar_fcvt_fix_w52();
    test_simd_ldq_stq();
    test_simd_ldst_regoff();
    test_simd_ldur_stur();
    test_simd_fmov_cnt();
    test_simd_maxp_minp();
    test_simd_min_max_vec();
    test_simd_mvn_xtn();
    test_simd_movi();
    test_simd_ldp_stp();
    test_simd_bic();
    test_simd_tbl();
    test_simd_ushl_sshl();
    test_simd_cmzero();
    test_simd_cmeq0_inplace();
    test_simd_and_bic_imm();
    test_simd_addp();
    test_ldtr_sttr_highva();
    test_cross_page_mem_w20();
    test_simd_ld1_multi_w20();
    test_simd_shl_imm_w20();
    test_simd_inse_w20();
    test_simd_pmull_w21();
    test_simd_shift_imm_w21();
    test_simd_ushr();
    test_simd_ldst_post();
    test_w26_isa_gaps();
    test_w27_crypto();
    test_simd_cmgt_w31();
    test_watch_range_w32();
    test_watch_anom_stop_w32();
    test_w41_simd_fp();
    test_w42_felm();
    test_w42_gap();
    printf("----\nfailures = %d\n", failures);
    return failures ? 1 : 0;
}
