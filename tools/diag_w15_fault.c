/* diag_w15_fault.c — 波15：Android init 第一阶段 EL0 MEM_FAULT 取证。
 *
 * 用法: ./build/diag_w15_fault <boot.img> <vendor_boot.img> <init_boot.img> \
 *                              [max_insns] [system.map]
 *
 * 取证内容（stderr）:
 *   - 最后一次越界访存（PA 超 RAM）：VA/PA/size/写?值、当拍 PC/EL、访问前 48 拍
 *     的 mem_hook 轨迹、故障时全部 GPR/SP/ELR/ESR/FAR/SPSR/PSTATE
 *   - 故障指令字与故障 PC 前后各 32 条指令字节（供离线反汇编）
 *   - 故障 VA 的页表遍历逐级描述符（含块/页属性位）
 *   - 内核视角：ttbr0/ttbr1/tcr/sctlr/mair
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>

#include "arm64.h"
#include "arm64_internal.h"
#include "machine.h"

static emu64 *E;
static uint64_t g_max;
static FILE *g_ser;

static void uart_out(const char *buf, void *user) {
    (void)user;
    if (!g_ser) return;
    fputs(buf, g_ser);
}

#define TRACE_CAP 96
struct acc { uint64_t cyc, va, pa, val; int bytes, wr, walked, el; uint64_t pc; };
static struct acc g_tr[TRACE_CAP];
static unsigned g_tr_n;
static int g_dumped;

static uint64_t rd_u64(emu64 *e, uint64_t pa) {
    if (pa + 8 > e->memsz || (pa & 7)) return 0xdeadbeefdeadbeefull;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
    return v;
}

/* 与 core mmu_walk_core 同语义的本地 VA->PA（供 PC 读指令字节） */
static int va2pa(emu64 *e, uint64_t va, uint64_t *pa_out) {
    uint64_t t0sz = e->tcr_el1 & 0x3f, t1sz = (e->tcr_el1 >> 16) & 0x3f;
    int use_hi = (t0sz && t1sz)
                 ? ((va >> (64 - t1sz)) == ((1ull << t1sz) - 1))
                 : ((va >> 48) != 0);
    uint64_t table = use_hi ? e->ttbr1_el1 : e->ttbr0_el1;
    table &= 0xFFFFFFFFF000ull;
    if (!table) return -1;
    static const int sh[4] = {39, 30, 21, 12};
    int top = 0;
    if (t0sz && t1sz) {
        uint64_t sz = use_hi ? t1sz : t0sz;
        top = ((64 - sz) <= 39) ? 1 : 0;
    }
    for (int n = top; n < 4; n++) {
        uint64_t desc = rd_u64(e, table + (size_t)((va >> sh[n]) & 0x1FF) * 8);
        if (!(desc & 1)) return -1;
        if (n == 3 || !(desc & 2)) {
            int bbits = sh[n];
            uint64_t mask = ~0ull << bbits;
            *pa_out = (desc & mask & 0x0000FFFFFFFFFFFFull)
                      | (va & ((1ull << bbits) - 1));
            return 0;
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
    return -1;
}

static void note(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
}

#define ELCH_CAP 256
static struct { uint64_t cyc, pc, esr, far, vbar; int oldel, newel, exc; } g_elch[ELCH_CAP];
static unsigned g_elch_n;
static int g_prev_el = -1, g_prev_exc = 0;

#define AB_RING 2048
static struct { uint64_t cyc, pc, far, esr, elr, x0, x1; } g_abring[AB_RING];
static unsigned g_abring_n;

#define SRING 4096
static struct { uint64_t pc, esr, far, elr, spsr; int el, insn, exc; } g_sring[SRING];
static unsigned g_sring_n;

/* ---- 故障现场转储 ---- */
static void dump_fault(uint64_t va, uint64_t pa, int bytes, int wr,
                       uint64_t val, int walked, uint64_t pc) {
    if (g_dumped) return;
    g_dumped = 1;
    note("\n==== W15 FAULT DUMP ====\n");
    note("[fault] va=%016llx pa=%016llx bytes=%d wr=%d val=%016llx walked=%d\n",
         (unsigned long long)va, (unsigned long long)pa, bytes, wr,
         (unsigned long long)val, walked);
    note("[ctx ] pc=%016llx el=%u cur_insn=%08x cycles=%llu memsz=%llu\n",
         (unsigned long long)E->pc, E->el & 3, (unsigned)E->cur_insn,
         (unsigned long long)E->cycles, (unsigned long long)E->memsz);
    note("[ctx ] sctlr=%016llx tcr=%016llx ttbr0=%016llx ttbr1=%016llx mair=%016llx\n",
         (unsigned long long)E->sctlr_el1, (unsigned long long)E->tcr_el1,
         (unsigned long long)E->ttbr0_el1, (unsigned long long)E->ttbr1_el1,
         (unsigned long long)E->mair_el1);
    note("[ctx ] esr_el1=%016llx far_el1=%016llx elr_el1=%016llx spsr_el1=%016llx daif=%llx nzcv=%x\n",
         (unsigned long long)E->esr_el1, (unsigned long long)E->far_el1,
         (unsigned long long)E->elr_el[1], (unsigned long long)E->spsr_el[1],
         (unsigned long long)E->daif, (unsigned)E->nzcv);
    note("[gpr ]");
    for (int i = 0; i < 31; i++)
        note(" x%d=%016llx", i, (unsigned long long)E->x[i]);
    note("\n[sp  ] sp0=%016llx sp1=%016llx sp2=%016llx sp3=%016llx\n",
         (unsigned long long)E->sp[0], (unsigned long long)E->sp[1],
         (unsigned long long)E->sp[2], (unsigned long long)E->sp[3]);

    /* 故障指令附近原始字节（按故障 VA 翻译 PA 直读；若 PA 越界则按 PC 读） */
    uint64_t rd_va = pc;
    uint64_t rd_pa;
    if (rd_va >= E->memsz) {
        note("[insn] fault pc 超出 RAM，跳过字节 dump\n");
    } else {
        rd_pa = rd_va;
        if (E->sctlr_el1 & 1) {
            uint64_t tp;
            if (va2pa(E, rd_va, &tp) == 0) rd_pa = tp;
        }
        note("[insn] pc=%016llx -> pa=%016llx  bytes[-16,+48]:\n[insn] ",
             (unsigned long long)rd_va, (unsigned long long)rd_pa);
        for (int off = -16; off < 48; off += 4) {
            uint64_t a = rd_pa + off;
            uint32_t w = 0xcccccccc;
            if (a + 4 <= E->memsz)
                memcpy(&w, E->mem + a, 4);
            note("%s%08x", off < 0 ? "" : " ", (unsigned)w);
        }
        note("\n");
    }

    /* 故障 VA 的遍历（用模拟器公开遍历器），并对照去标签(top byte)后的 VA */
    {
        uint64_t d[4] = {0,0,0,0};
        int wr = armemu_dbg_walk_dump(E, va, d);
        note("[walk] va=%016llx rc=%d desc=%016llx/%016llx/%016llx/%016llx\n",
             (unsigned long long)va, wr,
             (unsigned long long)d[0], (unsigned long long)d[1],
             (unsigned long long)d[2], (unsigned long long)d[3]);
        uint64_t un = va & 0x00FFFFFFFFFFFFFFull;
        uint64_t upa = 0;
        int urc = va2pa(E, un, &upa);
        uint64_t du[4] = {0,0,0,0};
        int uwr = armemu_dbg_walk_dump(E, un, du);
        note("[walk-untag] va=%016llx rc=%d pa=%016llx rc2=%d "
             "desc=%016llx/%016llx/%016llx/%016llx\n",
             (unsigned long long)un, urc, (unsigned long long)upa, uwr,
             (unsigned long long)du[0], (unsigned long long)du[1],
             (unsigned long long)du[2], (unsigned long long)du[3]);
    }

    /* 用户态回溯：沿 x29 帧链取返回地址（该 ELF 为非 PIE EXEC，VA 即链接 VA） */
    {
        note("[bt] fp=%016llx lr=%016llx\n",
             (unsigned long long)E->x[29], (unsigned long long)E->x[30]);
        uint64_t fp = E->x[29];
        for (int i = 0; i < 12; i++) {
            uint64_t fpa;
            if (va2pa(E, fp, &fpa) != 0 || fpa + 16 > E->memsz) break;
            uint64_t nfp, lr;
            memcpy(&nfp, E->mem + fpa, 8);
            memcpy(&lr, E->mem + fpa + 8, 8);
            note("[bt-%d] fp=%016llx -> next_fp=%016llx ret=%016llx\n",
                 i, (unsigned long long)fp, (unsigned long long)nfp,
                 (unsigned long long)lr);
            if (!lr || nfp <= fp) break;
            fp = nfp;
        }
    }

    {
        unsigned n = g_elch_n < ELCH_CAP ? g_elch_n : ELCH_CAP;
        unsigned st = (g_elch_n - n) % ELCH_CAP;
        note("[el-changes] %u:\n", g_elch_n);
        for (unsigned k = 0; k < n; k++) {
            unsigned j = (st + k) % ELCH_CAP;
            note("  [%3u] cyc=%llu pc=%016llx el=%d->%d exc=%d "
                 "esr=%016llx far=%016llx vbar=%016llx\n", k,
                 (unsigned long long)g_elch[j].cyc,
                 (unsigned long long)g_elch[j].pc, g_elch[j].oldel,
                 g_elch[j].newel, g_elch[j].exc,
                 (unsigned long long)g_elch[j].esr,
                 (unsigned long long)g_elch[j].far,
                 (unsigned long long)g_elch[j].vbar);
        }
    }
    {
        unsigned n = g_sring_n < SRING ? g_sring_n : SRING;
        unsigned st = (g_sring_n - n) % SRING;
        unsigned skip = n > 64 ? n - 64 : 0;
        note("[steps] last %u (of %u), oldest->newest:\n", n - skip, n);
        for (unsigned k = skip; k < n; k++) {
            unsigned j = (st + k) % SRING;
            note("  [%3u] pc=%016llx el=%d esr=%016llx far=%016llx "
                 "elr=%016llx spsr=%016llx exc=%d insn=%08x\n", k,
                 (unsigned long long)g_sring[j].pc, g_sring[j].el,
                 (unsigned long long)g_sring[j].esr,
                 (unsigned long long)g_sring[j].far,
                 (unsigned long long)g_sring[j].elr,
                 (unsigned long long)g_sring[j].spsr,
                 g_sring[j].exc, (unsigned)g_sring[j].insn);
        }
    }
    note("[trace] last %u mem accesses (newest last):\n",
         g_tr_n < TRACE_CAP ? g_tr_n : TRACE_CAP);
    unsigned n = g_tr_n < TRACE_CAP ? g_tr_n : TRACE_CAP;
    unsigned st = (g_tr_n - n) % TRACE_CAP;
    for (unsigned i = 0; i < n; i++) {
        const struct acc *a = &g_tr[(st + i) % TRACE_CAP];
        note("  [%3u] cyc=%llu pc=%016llx el=%d %s va=%016llx pa=%016llx "
             "sz=%d val=%016llx walked=%d%s\n", i,
             (unsigned long long)a->cyc, (unsigned long long)a->pc, a->el,
             a->wr ? "W" : "R", (unsigned long long)a->va,
             (unsigned long long)a->pa, a->bytes,
             (unsigned long long)a->val, a->walked,
             (a->pa + a->bytes > E->memsz) ? "  <== OOB" : "");
    }
    note("==== END FAULT DUMP ====\n");
}

static void memhook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    (void)user;
    unsigned i = g_tr_n % TRACE_CAP;
    g_tr[i].cyc = E->cycles; g_tr[i].va = va; g_tr[i].pa = pa;
    g_tr[i].bytes = bytes; g_tr[i].wr = is_write; g_tr[i].val = val;
    g_tr[i].walked = walked; g_tr[i].el = E->el & 3; g_tr[i].pc = E->pc;
    g_tr_n++;
    if (pa + (uint64_t)bytes > E->memsz)
        dump_fault(va, pa, bytes, is_write, val, walked, E->pc);
}

static void (*g_prev_step)(void *);
static void *g_prev_step_user;


static void stephook(void *user) {
    /* 先跑设备模型 tick（保留原 step hook），再做取证 */
    if (g_prev_step) g_prev_step(g_prev_step_user);
    unsigned i = g_sring_n % SRING;
    g_sring[i].pc = E->pc; g_sring[i].esr = E->esr_el1; g_sring[i].far = E->far_el1;
    g_sring[i].elr = E->elr_el[1]; g_sring[i].spsr = E->spsr_el[1];
    g_sring[i].el = E->el & 3; g_sring[i].insn = E->cur_insn;
    g_sring[i].exc = E->exc_injected;
    g_sring_n++;
    if (E->el != g_prev_el || (E->exc_injected && !g_prev_exc)) {
        unsigned k = g_elch_n % ELCH_CAP;
        g_elch[k].cyc = E->cycles; g_elch[k].pc = E->pc;
        g_elch[k].esr = E->esr_el1; g_elch[k].far = E->far_el1;
        g_elch[k].vbar = E->vbar_el1; g_elch[k].oldel = g_prev_el;
        g_elch[k].newel = E->el & 3; g_elch[k].exc = E->exc_injected;
        g_elch_n++;
    }
    if ((E->el & 3) == 1 && g_prev_el == 0 && ((E->esr_el1 >> 26) & 0x3F) == 0x24) {
        unsigned k = g_abring_n % AB_RING;
        g_abring[k].cyc = E->cycles; g_abring[k].pc = E->pc;
        g_abring[k].far = E->far_el1; g_abring[k].esr = E->esr_el1;
        g_abring[k].elr = E->elr_el[1]; g_abring[k].x0 = E->x[0];
        g_abring[k].x1 = E->x[1];
        g_abring_n++;
    }
    g_prev_el = E->el; g_prev_exc = E->exc_injected;
    if (!g_dumped && E->last_err == ARMEMU_ERR_MEM_FAULT)
        dump_fault(0, E->fault_addr, 0, 0, 0, 0, E->pc);
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s boot vendor init [max] [map]\n", argv[0]);
        return 2;
    }
    uint64_t max_insns = argc > 4 ? strtoull(argv[4], NULL, 0) : 600000000ull;
    g_max = max_insns;
    size_t bs, vs, is;
    uint8_t *boot = NULL, *vb = NULL, *ib = NULL;
    FILE *f;
    f = fopen(argv[1], "rb"); if (!f) { perror(argv[1]); return 2; }
    fseek(f, 0, SEEK_END); bs = ftell(f); fseek(f, 0, SEEK_SET);
    boot = malloc(bs); if (fread(boot, 1, bs, f) != bs) return 2; fclose(f);
    f = fopen(argv[2], "rb"); if (!f) { perror(argv[2]); return 2; }
    fseek(f, 0, SEEK_END); vs = ftell(f); fseek(f, 0, SEEK_SET);
    vb = malloc(vs); if (fread(vb, 1, vs, f) != vs) return 2; fclose(f);
    f = fopen(argv[3], "rb"); if (!f) { perror(argv[3]); return 2; }
    fseek(f, 0, SEEK_END); is = ftell(f); fseek(f, 0, SEEK_SET);
    ib = malloc(is); if (fread(ib, 1, is, f) != is) return 2; fclose(f);

    const uint64_t memsz = 0x40000000ull + (1ull << 30) + (64ull << 20);
    emu64 *e = emu64_new(memsz);
    E = e;
    uint64_t entry;
    if (armemu_boot_android_setup(e, boot, bs, vb, vs, ib, is, NULL, 0, &entry) != 0) {
        fprintf(stderr, "setup fail\n");
        return 1;
    }
    armemu_machine_default(e);
    g_ser = fopen("build/w15-fault-serial.txt", "w");
    emu64_on_output(e, uart_out, NULL);
    emu64_set_mem_hook(e, memhook, e);
    g_prev_step = e->step_hook;
    g_prev_step_user = e->step_hook_user;
    emu64_set_step_hook(e, stephook, e);
    int rc = emu64_run(e, entry, max_insns);
    if (g_ser) fclose(g_ser);
    fprintf(stderr, "\n[w15-run rc=%d err=%d pc=%llx halted=%d cycles=%llu "
            "fault_addr=%llx el=%d traced=%u]\n",
            rc, emu64_last_error(e), (unsigned long long)emu64_pc(e), e->halted,
            (unsigned long long)e->cycles, (unsigned long long)e->fault_addr,
            e->el & 3, g_tr_n);
    /* 事后取证：SIGSEGV 前最后一批权限中止涉及的 VA 的映射与属性 */
    {
        uint64_t vas[] = {0x514100ull, 0x51a1e8ull, 0x51d744ull, 0x513000ull,
                          0x50b738ull, 0x51304full, 0x5159c0ull};
        for (unsigned i = 0; i < sizeof(vas)/sizeof(vas[0]); i++) {
            uint64_t d[4] = {0,0,0,0};
            int wr = armemu_dbg_walk_dump(e, vas[i], d);
            uint64_t pa = 0;
            int prc = va2pa(e, vas[i], &pa);
            uint64_t byte = 0;
            if (prc == 0 && pa < e->memsz) byte = e->mem[pa];
            fprintf(stderr, "[post] va=%016llx rc=%d pa=%016llx byte=%02llx "
                    "desc=%016llx/%016llx/%016llx/%016llx\n",
                    (unsigned long long)vas[i], wr, (unsigned long long)pa,
                    (unsigned long long)byte,
                    (unsigned long long)d[0], (unsigned long long)d[1],
                    (unsigned long long)d[2], (unsigned long long)d[3]);
        }
    }
    {
        unsigned n = g_abring_n < AB_RING ? g_abring_n : AB_RING;
        unsigned st = (g_abring_n - n) % AB_RING;
        unsigned skip = n > 40 ? n - 40 : 0;
        fprintf(stderr, "[abort-ring] total=%u (last %u):\n", g_abring_n, n - skip);
        for (unsigned k = skip; k < n; k++) {
            unsigned j = (st + k) % AB_RING;
            fprintf(stderr, "  [%3u] cyc=%llu pc=%llx far=%llx fsc=%llx wnr=%lld "
                    "elr=%llx x0=%llx x1=%llx\n", k,
                    (unsigned long long)g_abring[j].cyc,
                    (unsigned long long)g_abring[j].pc,
                    (unsigned long long)g_abring[j].far,
                    (unsigned long long)(g_abring[j].esr & 0x3F),
                    (long long)((g_abring[j].esr >> 6) & 1),
                    (unsigned long long)g_abring[j].elr,
                    (unsigned long long)g_abring[j].x0,
                    (unsigned long long)g_abring[j].x1);
        }
    }
    return 0;
}
