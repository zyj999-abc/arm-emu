/* diag_w24_sigill.c — 波24：Android init 早期 SIGILL「第一现场」取证
 *
 * 修复波23 探针的两个盲点：
 *   ① 用户地址上界写成 0x8000_0000（4GiB），而 Android 用户映射在
 *      0x7ff2_xxxxxx/0x7ff7_xxxxxx（~548GiB），条件永不成立；
 *   ② undef 注入后 core 不回调 step_hook，探针只能看到内核向量执行后的
 *      状态，e->cur_insn 已被向量首指令覆盖——故障编码丢失。
 * 本波 core 已在 undef 注入点补 step_hook（r24b），故这里能拿到：
 *      ELR=faulting PC、ESR、SPSR、TTBR0/TCR、cur_insn（指令编码），
 *      并当场做 VA->PA 页表遍历取 16B 指令字节（panic 时表项可能已变）。
 *
 * 用法: ./build/diag_w24_sigill <boot> <vendor_boot> <init_boot> <disk> <disk2> [max]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "arm64.h"
#include "arm64_internal.h"
#include "machine.h"

static emu64 *E;

#define RING 128
static struct { uint64_t cyc, pc; } g_uring[RING];
static unsigned g_uring_n;

#define EV_MAX 32
struct sigevt {
    int      used;
    uint64_t cyc;
    uint64_t elr, pc, esr, far, spsr, ttbr0, tcr, cur_insn;
    uint64_t x0, x1, x2, x8, x29, x30, sp0;
    /* 故障点与最近若干用户 PC 的指令字节快照（注入时刻读取） */
    uint64_t elr_pa;
    uint8_t  elr_b[16];
    int      elr_ok;
    uint64_t src_pc[8];
    uint8_t  src_b[8][16];
    uint64_t src_pa[8];
    int      src_ok[8];
    uint64_t ring_pc[RING];
    uint64_t ring_cyc[RING];
    unsigned ring_n;
};
static struct sigevt g_ev[EV_MAX];
static int g_nev;

static void (*g_prev_step)(void *);
static void *g_prev_step_user;

/* ---- VA->PA：与 core/mmu_walk_full 同口径（4K、39-bit VA、3 级起） ---- */
static int w24_va2pa(emu64 *e, uint64_t va, uint64_t *pa, uint64_t *tbl_out,
                     int *ntbl, int maxtbl) {
    uint64_t t0sz = e->tcr_el1 & 0x3f, t1sz = (e->tcr_el1 >> 16) & 0x3f;
    int use_hi;
    if (t0sz && t1sz)
        use_hi = ((va >> (64 - t1sz)) == ((1ull << t1sz) - 1));
    else
        use_hi = ((va >> 48) != 0);
    uint64_t root = (use_hi ? e->ttbr1_el1 : e->ttbr0_el1) & 0xFFFFFFFFF000ull;
    if (!root) return -1;
    int top = (t0sz && t1sz) ? (((64 - (use_hi ? t1sz : t0sz)) <= 39) ? 1 : 0) : 0;
    static const int sh[4] = {39, 30, 21, 12};
    uint64_t table = root, desc = 0;
    for (int lvl = top; lvl < 4; lvl++) {
        if (tbl_out && ntbl && *ntbl < maxtbl) tbl_out[(*ntbl)++] = table & ~4095ull;
        uint64_t idx = (va >> sh[lvl]) & 0x1FF;
        if (table + idx * 8 + 8 > e->memsz) return -1;
        desc = 0;
        for (int b = 0; b < 8; b++)
            desc |= (uint64_t)e->mem[table + idx * 8 + b] << (8 * b);
        if (!(desc & 1)) return -1;
        if (lvl == 3 || !(desc & 2)) {
            uint64_t mask = ~0ull << sh[lvl];
            *pa = (desc & mask & 0x0000FFFFFFFFFFFFull) | (va & ((1ull << sh[lvl]) - 1));
            return 0;
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
    return -1;
}

static void snap_bytes(emu64 *e, uint64_t va, uint8_t *out, uint64_t *pa_out) {
    uint64_t pa = 0;
    *pa_out = 0;
    memset(out, 0, 16);
    if (w24_va2pa(e, va, &pa, NULL, NULL, 0) != 0) return;
    *pa_out = pa;
    for (int i = 0; i < 16; i++) {
        if (pa + i >= e->memsz) break;
        out[i] = e->mem[pa + i];
    }
}

static void record_event(void) {
    if (g_nev >= EV_MAX) return;
    struct sigevt *v = &g_ev[g_nev++];
    memset(v, 0, sizeof *v);
    v->used = 1;
    v->cyc = E->cycles;
    v->elr = E->elr_el[1];
    v->pc = E->pc;
    v->esr = E->esr_el1;
    v->far = E->far_el1;
    v->spsr = E->spsr_el[1];
    v->ttbr0 = E->ttbr0_el1;
    v->tcr = E->tcr_el1;
    v->cur_insn = E->cur_insn;
    v->x0 = E->x[0]; v->x1 = E->x[1]; v->x2 = E->x[2];
    v->x8 = E->x[8]; v->x29 = E->x[29]; v->x30 = E->x[30];
    v->sp0 = E->sp_el0;
    unsigned nn = g_uring_n < RING ? g_uring_n : RING;
    unsigned ss = (g_uring_n - nn) % RING;
    for (unsigned j = 0; j < nn; j++) {
        unsigned k = (ss + j) % RING;
        v->ring_pc[j] = g_uring[k].pc;
        v->ring_cyc[j] = g_uring[k].cyc;
    }
    v->ring_n = nn;
    snap_bytes(E, v->elr, v->elr_b, &v->elr_pa);
    v->elr_ok = v->elr_pa != 0;
    for (int i = 0; i < 8; i++) {
        unsigned idx = (nn > 8) ? (nn - 8 + i) : i;
        if (idx >= nn) break;
        v->src_pc[i] = v->ring_pc[idx];
        snap_bytes(E, v->src_pc[i], v->src_b[i], &v->src_pa[i]);
        v->src_ok[i] = v->src_pa[i] != 0;
    }
    fprintf(stderr,
            "[w24-undef #%d] cyc=%llu elr=%llx pc=%llx esr=%llx far=%llx "
            "spsr=%llx ttbr0=%llx tcr=%llx insn=%08x x0=%llx x1=%llx x2=%llx "
            "x8=%llx x29=%llx x30=%llx\n",
            g_nev, (unsigned long long)v->cyc,
            (unsigned long long)v->elr, (unsigned long long)v->pc,
            (unsigned long long)v->esr, (unsigned long long)v->far,
            (unsigned long long)v->spsr, (unsigned long long)v->ttbr0,
            (unsigned long long)v->tcr, (uint32_t)v->cur_insn,
            (unsigned long long)v->x0, (unsigned long long)v->x1,
            (unsigned long long)v->x2, (unsigned long long)v->x8,
            (unsigned long long)v->x29, (unsigned long long)v->x30);
    fprintf(stderr, "  elr_pa=%llx bytes=", (unsigned long long)v->elr_pa);
    for (int i = 0; i < 16; i++) fprintf(stderr, "%02x", v->elr_b[i]);
    fprintf(stderr, "\n");
    fprintf(stderr, "  pre-el0(%u):", nn);
    for (unsigned j = 0; j < nn; j++)
        fprintf(stderr, " %llx", (unsigned long long)v->ring_pc[j]);
    fprintf(stderr, "\n");
}

static void dump_event_full(struct sigevt *v) {
    fprintf(stderr, "== w24 event #%d full ==\n", (int)(v - g_ev) + 1);
    fprintf(stderr, "  elr=%llx esr=%llx insn=%08x spsr=%llx ttbr0=%llx tcr=%llx\n",
            (unsigned long long)v->elr, (unsigned long long)v->esr,
            (uint32_t)v->cur_insn, (unsigned long long)v->spsr,
            (unsigned long long)v->ttbr0, (unsigned long long)v->tcr);
    for (int i = 0; i < 8; i++) {
        if (!v->src_pc[i]) continue;
        fprintf(stderr, "  src[%d] pc=%llx pa=%llx ok=%d bytes=",
                i, (unsigned long long)v->src_pc[i],
                (unsigned long long)v->src_pa[i], v->src_ok[i]);
        for (int j = 0; j < 16; j++) fprintf(stderr, "%02x", v->src_b[i][j]);
        fprintf(stderr, "\n");
    }
}

static char g_tail[1024];
static size_t g_tail_n;

static void uart_out(const char *buf, void *user) {
    (void)user;
    size_t n = strlen(buf);
    if (n >= sizeof g_tail) { memcpy(g_tail, buf + n - 256, 256); g_tail_n = 256; }
    else {
        if (g_tail_n + n >= sizeof g_tail) {
            size_t keep = sizeof g_tail - 1 - n;
            memmove(g_tail, g_tail + g_tail_n - keep, keep);
            g_tail_n = keep;
        }
        memcpy(g_tail + g_tail_n, buf, n + 1);
        g_tail_n += n;
    }
    if (strstr(g_tail, "Kernel panic") || strstr(g_tail, "Bad mode") ||
        strstr(g_tail, "Unable to handle") || strstr(g_tail, "Internal error") ||
        strstr(g_tail, "Oops")) {
        fprintf(stderr, "[w24-hit] tag=uart cyc=%llu nev=%d\n",
                (unsigned long long)E->cycles, g_nev);
        fprintf(stderr, "  tail: %s\n", g_tail);
        for (int i = 0; i < g_nev; i++) {
            struct sigevt *v = &g_ev[i];
            fprintf(stderr, "  ev%d cyc=%llu elr=%llx esr=%llx insn=%08x\n",
                    i + 1, (unsigned long long)v->cyc,
                    (unsigned long long)v->elr, (unsigned long long)v->esr,
                    (uint32_t)v->cur_insn);
        }
        int lo = g_nev > 2 ? g_nev - 2 : 0;
        for (int i = lo; i < g_nev; i++) dump_event_full(&g_ev[i]);
        fflush(stderr);
        exit(0);
    }
}

static void stephook(void *user) {
    (void)user;
    if (g_prev_step) g_prev_step(g_prev_step_user);
    if ((E->el & 3) == 0) {
        unsigned j = g_uring_n % RING;
        g_uring[j].cyc = E->cycles;
        g_uring[j].pc = E->pc;
        g_uring_n++;
    }
    /* undef 注入第一现场：EC=0、IL=1、目标 EL1、来源 EL0（SPSR.M=0000）。
     * SVC 的 EC=0x15，不会误触。 */
    if ((E->esr_el1 >> 26) == 0 && (E->esr_el1 & (1ull << 25)) &&
        (E->el & 3) == 1 && (E->spsr_el[1] & 0xF) == 0 &&
        E->elr_el[1] && E->elr_el[1] < 0x800000000000ull) {
        record_event();
    }
}

static uint8_t *readf(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    uint8_t *b = malloc(sz);
    if (fread(b, 1, sz, f) != (size_t)sz) exit(2);
    fclose(f);
    *n = (size_t)sz;
    return b;
}

int main(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "usage: %s boot vendor init disk disk2 [max]\n", argv[0]);
        return 2;
    }
    uint64_t max_insns = argc > 6 ? strtoull(argv[6], NULL, 0) : 12000000000ull;
    size_t bs, vs, is;
    uint8_t *boot = readf(argv[1], &bs);
    uint8_t *vb = readf(argv[2], &vs);
    uint8_t *ib = readf(argv[3], &is);

    const uint64_t memsz = 0x40000000ull + (1ull << 30) + (64ull << 20);
    emu64 *e = emu64_new(memsz);
    E = e;
    armemu_machine *m = armemu_machine_default(e);
    if (armemu_machine_blk_attach(m, argv[4]) != 0) return 2;
    if (armemu_machine_blk2_attach(m, argv[5]) != 0) return 2;
    uint64_t entry;
    if (armemu_boot_android_setup(e, boot, bs, vb, vs, ib, is, NULL, 0, &entry) != 0)
        return 1;
    emu64_on_output(e, uart_out, NULL);
    g_prev_step = e->step_hook;
    g_prev_step_user = e->step_hook_user;
    emu64_set_step_hook(e, stephook, e);
    emu64_set_jit(e, 0);
    int rc = emu64_run(e, entry, max_insns);
    fprintf(stderr, "[w24-sigill] no-hit rc=%d err=%d cycles=%llu nev=%d\n", rc,
            emu64_last_error(e), (unsigned long long)e->cycles, g_nev);
    return 0;
}
