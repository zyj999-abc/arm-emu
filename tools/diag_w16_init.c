/* diag_w16_init.c — 波16：Android init 第一阶段 SIGSEGV 取证。
 *
 * 用法: ./build/diag_w16_init <boot.img> <vendor_boot.img> <init_boot.img> \
 *                              [max_insns]
 *
 * 目标：定位 InitFatalReboot: signal 11（EL0 数据中止，elr=0x4a9c9c，
 * far=0x10）中 x4=x0+x2=0x20 的来源链：
 *   - 每步记录用户态全 GPR 快照环形缓冲（pc/insn/el/esr/far/x0-x4/x29/x30）
 *   - 记录 x0/x2/x4 的「变化日志」（谁在哪条指令写成了什么值）
 *   - 记录每次进入 init!memset(0x4a9c40) 的实参（x0/x1/x2/x3/x4/lr/fp）
 *   - 记录所有 EL0->EL1 数据中止现场（含全部寄存器），最后挑出致命那条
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
static FILE *g_ser;

static void uart_out(const char *buf, void *user) {
    (void)user;
    if (g_ser) fputs(buf, g_ser);
}

/* ---- 每步快照环 ---- */
#define SNAP_CAP 262144
struct snap {
    uint64_t cyc, pc, insn, x0, x1, x2, x3, x4, x29, x30, esr, far;
    int el;
};
static struct snap g_snaps[SNAP_CAP];
static unsigned g_snap_n;

/* ---- memset 区间专用指令流环（不受全局环回卷影响） ---- */
#define USNAP_CAP 16384
struct usnap { uint64_t cyc, pc, insn, x0, x2, x3, x4; };
static struct usnap g_usnaps[USNAP_CAP];
static unsigned g_usnap_n;

/* ---- 定窗口全步追踪（用于还原异常边界与 eret 前后现场） ---- */
#define TR_CAP 20000
#define TR_LO 415938000ull
#define TR_HI 415953200ull
struct tr { uint64_t cyc, pc, insn, x0, x2, x3, x4, esr, far, elr; int el; };
static struct tr g_tr[TR_CAP];
static unsigned g_tr_n;

/* ---- 寄存器变化日志 ---- */
#define CHG_CAP 8192
struct chg { uint64_t cyc, pc_after, insn, oldv, newv; };
static struct chg g_chg_x0[CHG_CAP], g_chg_x2[CHG_CAP], g_chg_x4[CHG_CAP];
static unsigned g_chg_n[3];

/* ---- memset 入口记录 ---- */
#define MS_CAP 2048
struct msent { uint64_t cyc, x0, x1, x2, x3, x4, lr, fp; };
static struct msent g_ms[MS_CAP];
static unsigned g_ms_n;

/* ---- 数据中止现场 ---- */
#define AB_CAP 4096
#define CHG_SNAP 24
struct ab {
    uint64_t cyc, pc, esr, far, elr;
    uint64_t x[31];
    uint64_t sp0, sp1;
    /* 故障时刻已发生的 x0/x2/x4 最近变化链（含写入者 pc/insn） */
    struct chg snap_x0[CHG_SNAP], snap_x2[CHG_SNAP], snap_x4[CHG_SNAP];
};
static struct ab g_ab[AB_CAP];
static unsigned g_ab_n;

static int g_prev_el = -1;
static uint64_t g_prev_x0, g_prev_x2, g_prev_x4;
static int g_have_prev;
static uint64_t g_prev_cyc = ~(uint64_t)0;

/* 设备模型（machine）自身的 step hook 必须先跑：定时器/GIC 依赖它推进 */
static void (*g_prev_step)(void *);
static void *g_prev_step_user;

static void note(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
}

static const struct ab *g_fatal;

static void dump_all(void);

static void stephook(void *user) {
    (void)user;
    if (g_prev_step) g_prev_step(g_prev_step_user);
    struct snap *s = &g_snaps[g_snap_n % SNAP_CAP];
    s->cyc = E->cycles; s->pc = E->pc; s->insn = E->cur_insn;
    s->x0 = E->x[0]; s->x1 = E->x[1]; s->x2 = E->x[2]; s->x3 = E->x[3];
    s->x4 = E->x[4]; s->x29 = E->x[29]; s->x30 = E->x[30];
    s->esr = E->esr_el1; s->far = E->far_el1; s->el = E->el & 3;
    g_snap_n++;

    if (E->cycles >= TR_LO && E->cycles <= TR_HI && g_tr_n < TR_CAP) {
        struct tr *t = &g_tr[g_tr_n++];
        t->cyc = E->cycles; t->pc = E->pc; t->insn = E->cur_insn;
        t->x0 = E->x[0]; t->x2 = E->x[2]; t->x3 = E->x[3]; t->x4 = E->x[4];
        t->esr = E->esr_el1; t->far = E->far_el1; t->el = E->el & 3;
        t->elr = E->elr_el[1];
    }

    /* 记录 memset 区间（含返回地址）的每一步，供 fatal 后回卷 */
    if ((E->pc >= 0x4a9c40ull && E->pc < 0x4a9d44ull) ||
        E->pc == 0x4af538ull || E->pc == 0x4af534ull ||
        E->pc == 0x4af514ull || E->pc == 0x4af3b0ull) {
        struct usnap *u = &g_usnaps[g_usnap_n % USNAP_CAP];
        u->cyc = E->cycles; u->pc = E->pc; u->insn = E->cur_insn;
        u->x0 = E->x[0]; u->x2 = E->x[2]; u->x3 = E->x[3]; u->x4 = E->x[4];
        g_usnap_n++;
    }

    /* 寄存器变化：与上一拍比较（只有变化才进日志） */
    if (g_have_prev) {
        struct chg **logs = (struct chg *[]){ g_chg_x0, g_chg_x2, g_chg_x4 };
        uint64_t now[3] = { E->x[0], E->x[2], E->x[4] };
        uint64_t old[3] = { g_prev_x0, g_prev_x2, g_prev_x4 };
        for (int k = 0; k < 3; k++) {
            if (now[k] != old[k]) {
                struct chg *c = &logs[k][g_chg_n[k] % CHG_CAP];
                c->cyc = E->cycles; c->pc_after = E->pc; c->insn = E->cur_insn;
                c->oldv = old[k]; c->newv = now[k];
                g_chg_n[k]++;
            }
        }
    }
    g_prev_x0 = E->x[0]; g_prev_x2 = E->x[2]; g_prev_x4 = E->x[4];
    g_have_prev = 1;

    /* 进入 init!memset（下一条 pc==0x4a9c40） */
    if (E->pc == 0x4a9c40ull) {
        struct msent *m = &g_ms[g_ms_n % MS_CAP];
        m->cyc = E->cycles; m->x0 = E->x[0]; m->x1 = E->x[1]; m->x2 = E->x[2];
        m->x3 = E->x[3]; m->x4 = E->x[4]; m->lr = E->x[30]; m->fp = E->x[29];
        g_ms_n++;
    }

    /* EL0 -> EL1 数据中止注入现场。
     * 只有「注入」才会出现在 cycles 未自增的 hook 里（IRQ/普通步均 cycles+1），
     * 借此排除 IRQ 向量进入时读取上一次次中止残留 ESR/FAR/ELR 的伪记录。 */
    int injected = (E->cycles == g_prev_cyc);
    if (injected && (E->el & 3) == 1 && g_prev_el == 0 &&
        ((E->esr_el1 >> 26) & 0x3F) == 0x24 && g_ab_n < AB_CAP) {
        struct ab *a = &g_ab[g_ab_n++];
        a->cyc = E->cycles; a->pc = E->pc; a->esr = E->esr_el1;
        a->far = E->far_el1; a->elr = E->elr_el[1];
        memcpy(a->x, E->x, sizeof a->x);
        a->sp0 = E->sp[0]; a->sp1 = E->sp[1];
        /* 快照当前变化日志末尾 CHG_SNAP 条（新->旧倒序拷贝） */
        struct chg *src[3] = { g_chg_x0, g_chg_x2, g_chg_x4 };
        struct chg *dst[3] = { a->snap_x0, a->snap_x2, a->snap_x4 };
        unsigned nn[3] = { g_chg_n[0], g_chg_n[1], g_chg_n[2] };
        for (int k = 0; k < 3; k++) {
            unsigned have = nn[k] < CHG_CAP ? nn[k] : CHG_CAP;
            unsigned st = (nn[k] - have) % CHG_CAP;
            unsigned take = have < CHG_SNAP ? have : CHG_SNAP;
            for (unsigned j = 0; j < take; j++)
                dst[k][j] = src[k][(st + have - 1 - j) % CHG_CAP];
        }
        if (!g_fatal) {
            if (a->elr == 0x4a9c9cull && a->far < 0x100)
                g_fatal = a;
            else if (a->far < 0x1000)
                g_fatal = a;
        }
    }
    g_prev_cyc = E->cycles;
    g_prev_el = E->el & 3;
}

static void print_snap_chain(const char *name, const struct chg *arr,
                             uint64_t target) {
    /* arr[0] 最新、arr[CHG_SNAP-1] 最旧（快照拷贝时倒序） */
    note("[chg-%s@fatal] 最近 %d 条（新->旧，命中值标 <==）:\n",
         name, CHG_SNAP);
    for (int j = 0; j < CHG_SNAP; j++) {
        const struct chg *c = &arr[j];
        note("  [%2d] cyc=%llu pc_after=%llx insn=%08llx %llx -> %llx%s\n", j,
             (unsigned long long)c->cyc, (unsigned long long)c->pc_after,
             (unsigned long long)c->insn, (unsigned long long)c->oldv,
             (unsigned long long)c->newv,
             c->newv == target ? "   <== 命中" : "");
    }
}

static void print_backtrace(uint64_t fp, uint64_t lr) {
    /* 非 PIE EXEC：VA 即链接 VA，直接按用户 VA 读帧 */
    uint64_t t0sz = E->tcr_el1 & 0x3f, t1sz = (E->tcr_el1 >> 16) & 0x3f;
    int use_hi = (t0sz && t1sz) ? ((fp >> (64 - t1sz)) == ((1ull << t1sz) - 1))
                                : ((fp >> 48) != 0);
    uint64_t table = (use_hi ? E->ttbr1_el1 : E->ttbr0_el1) & 0xFFFFFFFFF000ull;
    static const int sh[4] = {39, 30, 21, 12};
    int top = (t0sz && t1sz) ? (((64 - (use_hi ? t1sz : t0sz)) <= 39) ? 1 : 0) : 0;
    note("[bt] lr=%016llx fp=%016llx ttbr%d=%016llx\n",
         (unsigned long long)lr, (unsigned long long)fp, use_hi,
         (unsigned long long)(use_hi ? E->ttbr1_el1 : E->ttbr0_el1));
    for (int i = 0; i < 14; i++) {
        /* 逐级翻译 fp -> pa */
        uint64_t t = table, pa = 0; int ok = 1;
        for (int lvl = top; lvl < 4; lvl++) {
            uint64_t idx = (fp >> sh[lvl]) & 0x1FF;
            if (t + idx * 8 + 8 > E->memsz) { ok = 0; break; }
            uint64_t d = 0;
            for (int b = 0; b < 8; b++)
                d |= (uint64_t)E->mem[t + idx * 8 + b] << (8 * b);
            if (!(d & 1)) { ok = 0; break; }
            if (lvl == 3 || !(d & 2)) {
                uint64_t mask = ~0ull << sh[lvl];
                pa = (d & mask & 0x0000FFFFFFFFFFFFull) |
                     (fp & ((1ull << sh[lvl]) - 1));
                break;
            }
            t = d & 0x0000FFFFFFFFF000ull;
        }
        if (!ok || pa + 16 > E->memsz) { note("[bt-%d] fp=%016llx -> 翻译失败\n", i, (unsigned long long)fp); break; }
        uint64_t nfp = 0, rlr = 0;
        for (int b = 0; b < 8; b++) nfp |= (uint64_t)E->mem[pa + b] << (8 * b);
        for (int b = 0; b < 8; b++) rlr |= (uint64_t)E->mem[pa + 8 + b] << (8 * b);
        note("[bt-%d] fp=%016llx ret=%016llx next_fp=%016llx\n",
             i, (unsigned long long)fp, (unsigned long long)rlr,
             (unsigned long long)nfp);
        if (!rlr || nfp <= fp) break;
        fp = nfp;
    }
}

static void dump_all(void) {
    note("\n==== W16 SIGSEGV FATAL DUMP ====\n");
    note("[aborts] total=%u（全部打印；小 far 重点标出）\n", g_ab_n);
    unsigned ab_st = 0;
    for (unsigned i = ab_st; i < g_ab_n; i++) {
        const struct ab *a = &g_ab[i];
        note("  [%2u] cyc=%llu elr=%llx far=%llx ec=%llx fsc=%llx "
             "wnr=%lld x0=%llx x2=%llx x4=%llx%s\n", i,
             (unsigned long long)a->cyc, (unsigned long long)a->elr,
             (unsigned long long)a->far,
             (unsigned long long)((a->esr >> 26) & 0x3F),
             (unsigned long long)(a->esr & 0x3F),
             (long long)((a->esr >> 6) & 1),
             (unsigned long long)a->x[0], (unsigned long long)a->x[2],
             (unsigned long long)a->x[4],
             a->far < 0x1000 ? "  <== FAR<4K" : "");
    }
    if (g_fatal) {
        const struct ab *a = g_fatal;
        note("\n[fatal ] cyc=%llu pc=%llx elr=%llx far=%llx esr=%llx\n",
             (unsigned long long)a->cyc, (unsigned long long)a->pc,
             (unsigned long long)a->elr, (unsigned long long)a->far,
             (unsigned long long)a->esr);
        note("[fatal ] x0=%016llx x1=%016llx x2=%016llx x3=%016llx x4=%016llx\n",
             (unsigned long long)a->x[0], (unsigned long long)a->x[1],
             (unsigned long long)a->x[2], (unsigned long long)a->x[3],
             (unsigned long long)a->x[4]);
        note("[fatal ] x0+x2=%016llx  x4-far=%llx  sp0=%016llx sp1=%016llx\n",
             (unsigned long long)(a->x[0] + a->x[2]),
             (unsigned long long)(a->x[4] - a->far),
             (unsigned long long)a->sp0, (unsigned long long)a->sp1);
        note("[fatal ] 其他 x: ");
        for (int i = 5; i < 29; i++)
            note("x%d=%llx ", i, (unsigned long long)a->x[i]);
        note("\n");
        print_backtrace(a->x[29], a->x[30]);

        /* 回卷专用指令流环：还原 fatal 所在 memset 调用的实际分支走向 */
        unsigned have = g_usnap_n < USNAP_CAP ? g_usnap_n : USNAP_CAP;
        unsigned st = (g_usnap_n - have) % USNAP_CAP;
        long fidx = -1;
        for (long k = (long)have - 1; k >= 0; k--) {
            if (g_usnaps[(st + k) % USNAP_CAP].cyc <= a->cyc) { fidx = k; break; }
        }
        long lo = fidx - 300; if (lo < 0) lo = 0;
        long hi = fidx + 60; if (hi > (long)have) hi = have;
        note("[usteps] total=%u，fatal 前最近索引=%ld（打印窗口 %ld..%ld）:\n",
             g_usnap_n, fidx, lo, hi);
        for (long k = lo; k < hi; k++) {
            const struct usnap *u = &g_usnaps[(st + k) % USNAP_CAP];
            note("  [u%3u] cyc=%llu pc=%llx insn=%08llx "
                 "x0=%llx x2=%llx x3=%llx x4=%llx\n", k,
                 (unsigned long long)u->cyc, (unsigned long long)u->pc,
                 (unsigned long long)u->insn, (unsigned long long)u->x0,
                 (unsigned long long)u->x2, (unsigned long long)u->x3,
                 (unsigned long long)u->x4);
        }
    }
    note("\n[memset-entry] total=%u:\n", g_ms_n);
    {
        unsigned have = g_ms_n < MS_CAP ? g_ms_n : MS_CAP;
        unsigned st = (g_ms_n - have) % MS_CAP;
        /* 打印 fatal 之前最近 8 次进入 memset 的实参 */
        int found = -1;
        for (int k = (int)have - 1; k >= 0; k--) {
            const struct msent *m = &g_ms[(st + k) % MS_CAP];
            if (!g_fatal || m->cyc <= g_fatal->cyc) { found = k; break; }
        }
        int lo = found - 7; if (lo < 0) lo = 0;
        for (int k = lo; k <= found; k++) {
            const struct msent *m = &g_ms[(st + k) % MS_CAP];
            note("  [%3u] cyc=%llu x0=%016llx x1=%llx x2=%llx x3=%llx "
                 "x0+x2=%016llx lr=%llx fp=%016llx%s\n", k,
                 (unsigned long long)m->cyc, (unsigned long long)m->x0,
                 (unsigned long long)m->x1, (unsigned long long)m->x2,
                 (unsigned long long)m->x3,
                 (unsigned long long)(m->x0 + m->x2),
                 (unsigned long long)m->lr, (unsigned long long)m->fp,
                 k == found ? "  <== fatal 前最近一次" : "");
        }
    }
    note("\n[trace] %llu 条（窗口 %llu..%llu）:\n",
         (unsigned long long)g_tr_n,
         (unsigned long long)TR_LO, (unsigned long long)TR_HI);
    for (unsigned k = 0; k < g_tr_n; k++) {
        const struct tr *t = &g_tr[k];
        /* 只打印异常边界、memset 区间、以及 eret/返回点附近 */
        int interesting = (t->pc >= 0x4a9c40ull && t->pc < 0x4a9d44ull) ||
                          t->insn == 0xd69f03e0ull ||
                          (t->cyc <= TR_LO + 400) ||
                          (t->cyc >= TR_HI - 400);
        if (!interesting) continue;
        note("  [t%5u] cyc=%llu pc=%llx el=%d insn=%08llx "
             "x0=%llx x2=%llx x3=%llx x4=%llx esr=%llx far=%llx elr=%llx\n", k,
             (unsigned long long)t->cyc, (unsigned long long)t->pc, t->el,
             (unsigned long long)t->insn, (unsigned long long)t->x0,
             (unsigned long long)t->x2, (unsigned long long)t->x3,
             (unsigned long long)t->x4, (unsigned long long)t->esr,
             (unsigned long long)t->far, (unsigned long long)t->elr);
    }
    if (g_fatal) {
        const struct ab *a = g_fatal;
        print_snap_chain("x4", a->snap_x4, a->x[4]);
        print_snap_chain("x2", a->snap_x2, a->x[2]);
        print_snap_chain("x0", a->snap_x0, a->x[0]);
    }
    note("==== END W16 DUMP ====\n");
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s boot vendor init [max]\n", argv[0]);
        return 2;
    }
    uint64_t max_insns = argc > 4 ? strtoull(argv[4], NULL, 0) : 800000000ull;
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
    g_ser = fopen("build/w16-init-serial.txt", "w");
    emu64_on_output(e, uart_out, NULL);
    g_prev_step = e->step_hook;
    g_prev_step_user = e->step_hook_user;
    emu64_set_step_hook(e, stephook, e);
    int rc = emu64_run(e, entry, max_insns);
    if (g_ser) fclose(g_ser);
    fprintf(stderr, "\n[w16-run rc=%d err=%d pc=%llx halted=%d cycles=%llu "
            "fault_addr=%llx el=%d snaps=%u]\n",
            rc, emu64_last_error(e), (unsigned long long)emu64_pc(e), e->halted,
            (unsigned long long)e->cycles, (unsigned long long)e->fault_addr,
            e->el & 3, g_snap_n);
    dump_all();
    return 0;
}
