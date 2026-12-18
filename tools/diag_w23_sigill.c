/* diag_w23_sigill.c — 波23：Android init 越过 /dev/null AVC 后的首个 SIGILL 取证
 *
 * 背景（build/w23-android-full.log）：enforcing=1 后 init 不再因 tmpfs chr_file
 * read 被拒（exitcode=0x100 消失），但 0.08s 后 kill-init，exitcode=0x4（SIGILL）。
 * 内核 printk ratelimit 吞掉详细行，故本探针：
 *   ① 记录全 EL PC 环；
 *   ② 监测 UART 出现 Kernel panic / Bad mode / Oops 等关键字即 dump 现场退出；
 *   ③ 同时监测任何 EL0->EL1 的 ESR.EC=0 事件（模拟 undef 注入）。
 *
 * 用法: ./build/diag_w23_sigill <boot> <vendor_boot> <init_boot> <disk> <disk2> [max]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "arm64.h"
#include "arm64_internal.h"
#include "machine.h"

static emu64 *E;

#define RING 256
static struct { uint64_t cyc, pc; int el; } g_ring[RING];
static unsigned g_ring_n;
static void (*g_prev_step)(void *);
static void *g_prev_step_user;

/* 用户态 PC 环（定位 EL0 故障指令） */
#define URING 512
static struct { uint64_t cyc, pc; } g_uring[URING];
static unsigned g_uring_n;

/* VA->PA：仅用于读 ELR 处指令编码 */
static int w23_va2pa(emu64 *e, uint64_t va, uint64_t *pa) {
    uint64_t t0sz = e->tcr_el1 & 0x3f, t1sz = (e->tcr_el1 >> 16) & 0x3f;
    int use_hi = (t0sz && t1sz)
                     ? ((va >> (64 - t1sz)) == ((1ull << t1sz) - 1))
                     : ((va >> 48) != 0);
    uint64_t table = (use_hi ? e->ttbr1_el1 : e->ttbr0_el1) & 0xFFFFFFFFF000ull;
    static const int sh[4] = {39, 30, 21, 12};
    int top = (t0sz && t1sz) ? (((64 - (use_hi ? t1sz : t0sz)) <= 39) ? 1 : 0) : 0;
    for (int lvl = top; lvl < 4; lvl++) {
        uint64_t idx = (va >> sh[lvl]) & 0x1FF;
        if (table + idx * 8 + 8 > e->memsz) return -1;
        uint64_t d = 0;
        for (int b = 0; b < 8; b++)
            d |= (uint64_t)e->mem[table + idx * 8 + b] << (8 * b);
        if (!(d & 1)) return -1;
        if (lvl == 3 || !(d & 2)) {
            uint64_t mask = ~0ull << sh[lvl];
            *pa = (d & mask & 0x0000FFFFFFFFFFFFull) | (va & ((1ull << sh[lvl]) - 1));
            return 0;
        }
        table = d & 0x0000FFFFFFFFF000ull;
    }
    return -1;
}

static uint64_t rd64(emu64 *e, uint64_t pa) {
    uint64_t v = 0;
    if (pa + 8 > e->memsz) return 0;
    for (int b = 0; b < 8; b++) v |= (uint64_t)e->mem[pa + b] << (8 * b);
    return v;
}

/* 打印目标 VA 在 TTBR0 用户页表中的逐级表项，并尝试读取该处 16B */
static void dbg_user_ptr(const char *name, uint64_t va) {
    uint64_t t0sz = E->tcr_el1 & 0x3f, t1sz = (E->tcr_el1 >> 16) & 0x3f;
    int use_hi = (t0sz && t1sz)
                     ? ((va >> (64 - t1sz)) == ((1ull << t1sz) - 1))
                     : ((va >> 48) != 0);
    uint64_t table = (use_hi ? E->ttbr1_el1 : E->ttbr0_el1) & 0xFFFFFFFFF000ull;
    int top = (t0sz && t1sz) ? (((64 - (use_hi ? t1sz : t0sz)) <= 39) ? 1 : 0) : 0;
    static const int sh[4] = {39, 30, 21, 12};
    fprintf(stderr, "  [%s] va=%llx ttbr%d=%llx top=%d\n", name, 
            (unsigned long long)va, use_hi ? 1 : 0,
            (unsigned long long)(use_hi ? E->ttbr1_el1 : E->ttbr0_el1), top);
    for (int lvl = top; lvl < 4; lvl++) {
        uint64_t idx = (va >> sh[lvl]) & 0x1FF;
        uint64_t e = rd64(E, table + idx * 8);
        fprintf(stderr, "  [%s] L%d idx=%llu ent=%llx\n", name, lvl + 1,
                (unsigned long long)idx, (unsigned long long)e);
        if (!(e & 1)) return;
        if (lvl == 3 || !(e & 2)) {
            uint64_t mask = ~0ull << sh[lvl];
            uint64_t pa = (e & mask & 0x0000FFFFFFFFFFFFull) | (va & ((1ull << sh[lvl]) - 1));
            uint64_t a = rd64(E, pa), b = rd64(E, pa + 8);
            fprintf(stderr, "  [%s] pa=%llx mem=%016llx %016llx\n", name,
                    (unsigned long long)pa, (unsigned long long)a,
                    (unsigned long long)b);
            return;
        }
        table = e & 0x0000FFFFFFFFF000ull;
    }
}

static void dump_and_exit(const char *tag) {
    uint64_t uva = E->elr_el[1], upa = 0; uint32_t uinsn = 0;
    if (uva && uva < 0x80000000ull &&
        w23_va2pa(E, uva, &upa) == 0 && upa + 4 <= E->memsz) {
        uinsn = (uint32_t)E->mem[upa] | ((uint32_t)E->mem[upa + 1] << 8) |
                ((uint32_t)E->mem[upa + 2] << 16) | ((uint32_t)E->mem[upa + 3] << 24);
    }
    dbg_user_ptr("elr", uva);
    dbg_user_ptr("far", E->far_el1);
    fprintf(stderr,
            "[w23-hit] tag=%s cyc=%llu pc=%llx el=%d esr=%llx far=%llx elr=%llx "
            "insn_mem=%08x x0=%llx x1=%llx x2=%llx x3=%llx\n",
            tag, (unsigned long long)E->cycles,
            (unsigned long long)E->pc, (int)(E->el & 3),
            (unsigned long long)E->esr_el1, (unsigned long long)E->far_el1,
            (unsigned long long)E->elr_el[1], uinsn,
            (unsigned long long)E->x[0], (unsigned long long)E->x[1],
            (unsigned long long)E->x[2], (unsigned long long)E->x[3]);
    unsigned nn = g_uring_n < URING ? g_uring_n : URING;
    unsigned ss = (g_uring_n - nn) % URING;
    fprintf(stderr, "  pre-el0(%u):", nn);
    for (unsigned j = 0; j < nn; j++) {
        unsigned k = (ss + j) % URING;
        fprintf(stderr, " %llx", (unsigned long long)g_uring[k].pc);
    }
    fprintf(stderr, "\n");
    fflush(stderr);
    exit(0);
}

static char g_tail[512];
static size_t g_tail_n;

static void uart_out(const char *buf, void *user) {
    (void)user;
    size_t n = strlen(buf);
    if (n >= sizeof g_tail) { memcpy(g_tail, buf + n - 64, 64); g_tail_n = 64; }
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
        strstr(g_tail, "Oops"))
        dump_and_exit("uart");
}

static void stephook(void *user) {
    (void)user;
    if (g_prev_step) g_prev_step(g_prev_step_user);
    unsigned i = g_ring_n % RING;
    g_ring[i].cyc = E->cycles;
    g_ring[i].pc = E->pc;
    g_ring[i].el = E->el & 3;
    g_ring_n++;
    if ((E->el & 3) == 0) {
        unsigned j = g_uring_n % URING;
        g_uring[j].cyc = E->cycles;
        g_uring[j].pc = E->pc;
        g_uring_n++;
    }
    /* 来自 EL0 的 undef 异常：ELR 必须是有效用户地址且已过了启动早期
     * （cyc≈91 处 EL2 降落路径存在良性 EC=0 事件，需排除） */
    if ((E->esr_el1 >> 26) == 0 && (E->el & 3) == 1 &&
        E->elr_el[1] != 0 && E->elr_el[1] < 0x80000000ull &&
        E->cycles > 10000000ull) {
        static int n_hit;
        if (n_hit++ < 8)
            fprintf(stderr,
                    "[undef-el0] cyc=%llu elr=%llx esr=%llx x0=%llx x1=%llx\n",
                    (unsigned long long)E->cycles,
                    (unsigned long long)E->elr_el[1],
                    (unsigned long long)E->esr_el1,
                    (unsigned long long)E->x[0], (unsigned long long)E->x[1]);
        dump_and_exit("undef");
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
    int rc = emu64_run(e, entry, max_insns);
    fprintf(stderr, "[w23-sigill] no-hit rc=%d err=%d cycles=%llu\n", rc,
            emu64_last_error(e), (unsigned long long)e->cycles);
    return 0;
}
