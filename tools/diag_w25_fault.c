/* diag_w25_fault.c — 波25：内核 spurious translation fault 活锁「第一现场」取证
 *
 * 目标：抓 EL1 同 EL 数据中止（ESR EC=0x25）注入瞬间的
 *   ELR（faulting PC）/FAR/ESR/SPSR/TTBR0/TTBR1/TCR/SCTLR、故障指令字节、
 *   所属任务线索（前若干 PC 环形缓冲），并统计 __do_kernel_fault 内
 *   WARN brk #0x800（pc=0xffffffc008042bb8）的执行次数，证明重放环。
 *
 * 用法: ./build/diag_w25_fault <boot> <vendor_boot> <init_boot> <disk> <disk2> [max]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "arm64.h"
#include "arm64_internal.h"
#include "machine.h"

static emu64 *E;

#define RING 512
static struct { uint64_t cyc, pc; uint8_t el; uint32_t insn; } g_ring[RING];
static unsigned g_ring_n;

/* 内核 __do_kernel_fault 内 WARN brk #0x800 地址（w13 map + 反汇编确认） */
#define WARN_BRK_PC 0xffffffc008042bb8ull

/* 目标活锁 FAR：非规范 VA（VA_BITS=39 下既非低半也非高半 canonical） */
#define TARGET_FAR 0xfffead242fcb8bbfULL

static void (*g_prev_step)(void *);
static void *g_prev_step_user;

static int g_warn_brk_count;
static int g_abort_count;      /* 目标 FAR 的 EC=0x25 注入次数 */
static int g_non_target_seen;
static int g_exit_done;

static int tbi_ignore(const emu64 *e, uint64_t va);

/* ---- VA->PA：与 core/mmu_walk_full 同口径（4K、T0SZ/T1SZ 自适应） ---- */
static int w25_va2pa(emu64 *e, uint64_t va, uint64_t *pa) {
    uint64_t t0sz = e->tcr_el1 & 0x3f, t1sz = (e->tcr_el1 >> 16) & 0x3f;
    int use_hi;
    if (t0sz && t1sz) {
        if (tbi_ignore(e, va))
            va = ((va >> 55) & 1) ? (va | 0xFF80000000000000ull)
                                  : (va & 0x00FFFFFFFFFFFFFFull);
        use_hi = ((va >> (64 - t1sz)) == ((1ull << t1sz) - 1));
    } else {
        use_hi = ((va >> 48) != 0);
    }
    uint64_t root = (use_hi ? e->ttbr1_el1 : e->ttbr0_el1) & 0xFFFFFFFFF000ull;
    if (!root) return -1;
    int top = (t0sz && t1sz) ? (((64 - (use_hi ? t1sz : t0sz)) <= 39) ? 1 : 0) : 0;
    static const int sh[4] = {39, 30, 21, 12};
    uint64_t table = root, desc = 0;
    for (int lvl = top; lvl < 4; lvl++) {
        uint64_t idx = (va >> sh[lvl]) & 0x1FF;
        if (table + idx * 8 + 8 > e->memsz) return -1;
        desc = 0;
        for (int b = 0; b < 8; b++)
            desc |= (uint64_t)e->mem[table + idx * 8 + b] << (8 * b);
        if (!(desc & 1)) return -1;
        if (lvl == 3 || !(desc & 2)) {
            uint64_t mask = ~0ull << sh[lvl];
            *pa = (desc & mask & 0x0000FFFFFFFFFFFFull) |
                  (va & ((1ull << sh[lvl]) - 1));
            return 0;
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
    return -1;
}

/* TBI 判定（复制 core 私有逻辑；仅用于诊断快照） */
static int tbi_ignore(const emu64 *e, uint64_t va) {
    int tbi;
    if (e->unpriv_access) tbi = (int)((e->tcr_el1 >> 37) & 1);
    else if ((va >> 55) & 1) tbi = (int)((e->tcr_el1 >> 38) & 1);
    else tbi = (int)((e->tcr_el1 >> 37) & 1);
    return tbi;
}

static void snap_bytes(emu64 *e, uint64_t va, uint8_t *out, uint64_t *pa_out) {
    uint64_t pa = 0;
    *pa_out = 0;
    memset(out, 0, 16);
    if (w25_va2pa(e, va, &pa) != 0) return;
    *pa_out = pa;
    for (int i = 0; i < 16; i++) {
        if (pa + i >= e->memsz) break;
        out[i] = e->mem[pa + i];
    }
}

static void dump_ring(void) {
    unsigned nn = g_ring_n < RING ? g_ring_n : RING;
    unsigned ss = (g_ring_n - nn) % RING;
    fprintf(stderr, "  ring(%u):", nn);
    for (unsigned j = 0; j < nn; j++) {
        unsigned k = (ss + j) % RING;
        fprintf(stderr, " %llx", (unsigned long long)g_ring[k].pc);
    }
    fprintf(stderr, "\n");
}

static void record_abort(void) {
    if (g_abort_count > 8) return;
    fprintf(stderr,
            "[w25-abort #%d] cyc=%llu ec=%llx far=%llx elr=%llx esr=%llx "
            "spsr=%llx ttbr0=%llx ttbr1=%llx tcr=%llx sctlr=%llx el=%u\n",
            g_abort_count, (unsigned long long)E->cycles,
            (unsigned long long)(E->esr_el1 >> 26),
            (unsigned long long)E->far_el1, (unsigned long long)E->elr_el[1],
            (unsigned long long)E->esr_el1, (unsigned long long)E->spsr_el[1],
            (unsigned long long)E->ttbr0_el1, (unsigned long long)E->ttbr1_el1,
            (unsigned long long)E->tcr_el1, (unsigned long long)E->sctlr_el1,
            (unsigned)(E->el & 3));
    fprintf(stderr, "  x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx "
                    "x6=%llx x7=%llx x8=%llx x9=%llx x10=%llx x19=%llx "
                    "x20=%llx x21=%llx x22=%llx x29=%llx x30=%llx\n",
            (unsigned long long)E->x[0], (unsigned long long)E->x[1],
            (unsigned long long)E->x[2], (unsigned long long)E->x[3],
            (unsigned long long)E->x[4], (unsigned long long)E->x[5],
            (unsigned long long)E->x[6], (unsigned long long)E->x[7],
            (unsigned long long)E->x[8], (unsigned long long)E->x[9],
            (unsigned long long)E->x[10], (unsigned long long)E->x[19],
            (unsigned long long)E->x[20], (unsigned long long)E->x[21],
            (unsigned long long)E->x[22], (unsigned long long)E->x[29],
            (unsigned long long)E->x[30]);
    fprintf(stderr, "  sp_el0=%llx sp1=%llx cur_insn=%08x\n",
            (unsigned long long)E->sp_el0,
            (unsigned long long)E->sp[1], (unsigned)E->cur_insn);
    uint8_t b[16]; uint64_t pa;
    snap_bytes(E, E->elr_el[1], b, &pa);
    fprintf(stderr, "  elr_pa=%llx bytes=", (unsigned long long)pa);
    for (int i = 0; i < 16; i++) fprintf(stderr, "%02x", b[i]);
    fprintf(stderr, "\n");
    /* FAR 处字节（若可翻译则通常失败） */
    snap_bytes(E, E->far_el1, b, &pa);
    fprintf(stderr, "  far_pa=%llx bytes=", (unsigned long long)pa);
    for (int i = 0; i < 16; i++) fprintf(stderr, "%02x", b[i]);
    fprintf(stderr, "\n");
    dump_ring();
    fflush(stderr);
}

static void stephook(void *user) {
    (void)user;
    if (g_prev_step) g_prev_step(g_prev_step_user);

    /* 统计内核 WARN brk 的重放（brk #0x800 编码 0xD4210000） */
    if (E->pc == WARN_BRK_PC && E->cur_insn == 0xD4210000u) {
        g_warn_brk_count++;
        if (g_warn_brk_count <= 8)
            fprintf(stderr, "[w25-warnbrk #%d] cyc=%llu\n", g_warn_brk_count,
                    (unsigned long long)E->cycles);
    }

    /* EL1 同 EL 数据中止注入：pc 指向 VBAR+0x200，EC=0x25。
     * 早期启动存在良性 EL1 中止（如 EFI fixup），仅对目标 FAR
     * （非规范 VA 活锁）取证并在第二次重放时退出，证明重放环。 */
    if ((E->esr_el1 >> 26) == 0x25 && (E->el & 3) == 1 &&
        E->pc == (E->vbar_el1 + 0x200)) {
        int target = (E->far_el1 == TARGET_FAR);
        if (target) {
            g_abort_count++;
            record_abort();
            if (!g_exit_done && g_abort_count >= 2) {
                g_exit_done = 1;
                fprintf(stderr, "[w25-target] target abort replayed %d times, "
                                "exiting\n", g_abort_count);
                fflush(stderr);
                exit(0);
            }
        } else if (g_non_target_seen < 16) {
            fprintf(stderr, "[w25-other-abort] cyc=%llu far=%llx elr=%llx\n",
                    (unsigned long long)E->cycles,
                    (unsigned long long)E->far_el1,
                    (unsigned long long)E->elr_el[1]);
            g_non_target_seen++;
        }
    }

    unsigned j = g_ring_n % RING;
    g_ring[j].cyc = E->cycles;
    g_ring[j].pc = E->pc;
    g_ring[j].el = E->el;
    g_ring[j].insn = E->cur_insn;
    g_ring_n++;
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
    uint64_t max_insns = argc > 6 ? strtoull(argv[6], NULL, 0) : 5000000000ull;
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
    emu64_set_jit(e, 0);
    g_prev_step = e->step_hook;
    g_prev_step_user = e->step_hook_user;
    emu64_set_step_hook(e, stephook, e);
    int rc = emu64_run(e, entry, max_insns);
    fprintf(stderr, "[w25-fault] no-abort rc=%d err=%d cycles=%llu aborts=%d warnbrk=%d\n",
            rc, emu64_last_error(e), (unsigned long long)e->cycles,
            g_abort_count, g_warn_brk_count);
    return 0;
}
