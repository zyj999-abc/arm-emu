/* diag_l4b_time.c — 波14：ACK sched_clock 之后长段静默的 PC 采样定位。
 *
 * 用法: ./build/diag_l4b_time <boot.img> <vendor_boot.img> <init_boot.img> \
 *                              [max_insns] [start_insns] [system.map]
 *
 * 输出（stderr）:
 *   [mile  N cyc=...] pc=<sym> t0ctl=.. t0val=.. ris=.. gic.ctlr=.. pmr=.. pend=.. en=.. cntpctl=.. cntpcval=.. daif=..
 *   [mmio timer/gicc 事件]（限前若干条，含周期）
 *   [irq-enter] EL1 IRQ 向量进入计数
 *   结束时: 运行结果 + 串口尾部 + 里程碑 PC 序列 + PC 直方图 TopN(符号化)
 *           + 最近采样窗口去重 PC + 设备快照 + 停顿检测
 *
 * 目的: 判定 1.2e9–2e9+ 区间是「慢速推进」还是「停滞等待」，并给出热点函数。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>

#include "arm64.h"
#include "arm64_internal.h"
#include "machine.h"

#define TIMER_BASE_DEF 0x0A004000ull
#define GICD_BASE_DEF  0x08000000ull
#define GICC_BASE_DEF  0x08010000ull

static emu64 *E;
static armemu_machine *M;
static FILE *g_serial;
static char g_serbuf[1 << 16];
static size_t g_serlen;

static void uart_out(const char *buf, void *user) {
    (void)user;
    if (!g_serial) return;
    fputs(buf, g_serial);
    fflush(g_serial);
    size_t n = strlen(buf);
    if (g_serlen + n < sizeof(g_serbuf)) {
        memcpy(g_serbuf + g_serlen, buf, n);
        g_serlen += n;
        g_serbuf[g_serlen] = 0;
    } else {
        /* 只保留尾部，避免无界增长 */
        size_t keep = sizeof(g_serbuf) / 2;
        memmove(g_serbuf, g_serbuf + g_serlen - keep, keep);
        g_serlen = keep;
        memcpy(g_serbuf + g_serlen, buf, n <= keep ? n : keep);
        g_serlen += n <= keep ? n : keep;
        g_serbuf[g_serlen] = 0;
    }
}

/* ---------------- System.map 符号表 ---------------- */
static uint64_t *S_ADDR;
static char   **S_NAME;
static int      S_N;

static int load_map(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "[map] open fail %s\n", path); return -1; }
    int cap = 8;
    S_ADDR = malloc(sizeof(uint64_t) * cap);
    S_NAME = malloc(sizeof(char *) * cap);
    char line[512];
    while (fgets(line, sizeof line, f)) {
        unsigned long long a;
        char nm[256];
        if (sscanf(line, "%llx %255s", &a, nm) != 2) continue;
        if (S_N == cap) {
            cap *= 2;
            S_ADDR = realloc(S_ADDR, sizeof(uint64_t) * cap);
            S_NAME = realloc(S_NAME, sizeof(char *) * cap);
        }
        S_ADDR[S_N] = a;
        S_NAME[S_N] = (char *)malloc(strlen(nm) + 1);
        memcpy(S_NAME[S_N], nm, strlen(nm) + 1);
        S_N++;
    }
    fclose(f);
    fprintf(stderr, "[map] N=%d first=%llx last=%llx\n", S_N,
            (unsigned long long)S_ADDR[0], (unsigned long long)S_ADDR[S_N - 1]);
    return 0;
}

/* 符号名 + 偏移；未知返回 "?" */
static const char *sym_of(uint64_t va, uint64_t *off) {
    if (!S_N) { if (off) *off = 0; return "?"; }
    int lo = 0, hi = S_N - 1, best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        if (S_ADDR[mid] <= va) { best = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    if (best < 0) { if (off) *off = 0; return "?"; }
    if (off) *off = va - S_ADDR[best];
    return S_NAME[best];
}

static int pc_cmp(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* ---------------- 采样 ---------------- */
#define SAMPLE_STRIDE   (1u << 13)          /* 每 8192 步一个样本 */
#define RING_CAP        (1u << 17)          /* 131072 样本 ≈ 覆盖 512Mi 步 */
#define MILE_STRIDE     (1ull << 24)        /* 每 16Mi 步一个里程碑 */
#define MILE_CAP        256

static uint64_t g_ring[RING_CAP];
static uint32_t g_ring_n;
static uint64_t g_start;
#define SYNC_CAP 4096
static struct { uint64_t cyc, esr, far, insn; } g_sync[SYNC_CAP];
static uint32_t g_sync_n;
#define PCRING 512
static uint64_t g_pcring[PCRING];
static uint32_t g_pcring_n;
static uint64_t g_tlo, g_thi;
static uint64_t g_dense_n;

static uint64_t g_mile_pc[MILE_CAP];
static uint64_t g_mile_cyc[MILE_CAP];
static int      g_mile_n;

static uint64_t g_last_pc;
static uint64_t g_same_run;                 /* 连续同 PC 样本计数 */
static uint64_t g_max_same_run;
static uint64_t g_max_same_pc;

static uint64_t g_irq_enter, g_sync_enter_el1;
static uint64_t g_last_vbar;
static uint64_t g_prev_raw_pc;
static uint64_t g_intclr_wr, g_iar_rd, g_gic_ctlr_wr, g_tctrl_wr, g_tload_wr, g_tris_rd, g_tval_rd;
static uint64_t g_brk_non800, g_uart_dr, g_eoir_wr, g_wfi;
static uint64_t g_iar_id[128];
static uint64_t g_last_print_cyc;

/* SP804 全寄存器写追踪 */
#define TW_CAP 96
static uint64_t g_tw_off[0x20];
static struct { uint64_t cyc, off, val, pc; } g_tw[TW_CAP];
static unsigned g_tw_n;

static void note_event(const char *fmt, ...);

/* 关键符号首次到达观测 */
static const char *KEYS[] = {
    "time_init", "console_init", "sched_init", "rest_init",
    "kernel_init", "do_basic_setup", "calibrate_delay", "panic",
    "timekeeping_update", "tick_periodic", "scheduler_tick",
    "rcu_sched_clock_irq", "update_process_times", "hrtimer_interrupt",
    "tick_sched_timer", "arch_cpu_idle", "default_idle_call", "schedule_idle",
    "cpu_startup_entry", "smp_init", "bringup", "clocksource_register_hz",
    "perf_event_init", "vprintk_emit", "console_unlock", "serial8250",
};
static uint64_t KEY_ADDR[sizeof(KEYS)/sizeof(KEYS[0])];
static int KEY_HIT[sizeof(KEYS)/sizeof(KEYS[0])];
static int sym_match(const char *name, const char *key) {
    if (!strcmp(name, key)) return 1;
    /* kallsyms_extract 保留类型前缀（T/t/W/w/D/B/b），剥一层后再比 */
    if ((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= 'a' && name[0] <= 'z'))
        if (!strcmp(name + 1, key)) return 1;
    return 0;
}

static void load_keys(void) {
    for (unsigned i = 0; i < sizeof(KEYS)/sizeof(KEYS[0]); i++) {
        KEY_ADDR[i] = 0; KEY_HIT[i] = 0;
        for (int k = 0; k < S_N; k++)
            if (sym_match(S_NAME[k], KEYS[i])) { KEY_ADDR[i] = S_ADDR[k]; break; }
    }
}
static uint64_t rd_u64_pa(emu64 *e, uint64_t pa) {
    if (pa + 8 > e->memsz || (pa & 7)) return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
    return v;
}

/* 与 core mmu_walk_core 同语义的 TCR 自适应翻译（探针用） */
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
        uint64_t desc = rd_u64_pa(e, table + (size_t)((va >> sh[n]) & 0x1FF) * 8);
        if (!(desc & 1)) return -1;
        if (n == 3 || !(desc & 2)) {
            uint64_t mask = ~0ull << sh[n];
            *pa_out = (desc & mask & 0x0000FFFFFFFFFFFFull)
                      | (va & ((1ull << sh[n]) - 1));
            return 0;
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
    return -1;
}

static uint64_t host_rd_u64(uint64_t va) {
    uint64_t pa;
    if (va >= 0xFFFFFFC008000000ull && va < 0xFFFFFFC008000000ull + E->memsz)
        return rd_u64_pa(E, va - 0xFFFFFFC008000000ull + 0x40000000ull);
    if (va2pa(E, va, &pa) != 0) return 0;
    return rd_u64_pa(E, pa);
}

static void note_key(uint64_t pc, uint64_t cyc) {
    for (unsigned i = 0; i < sizeof(KEYS)/sizeof(KEYS[0]); i++)
        if (KEY_ADDR[i] && !KEY_HIT[i] && pc == KEY_ADDR[i]) {
            KEY_HIT[i] = 1;
            note_event("[reach %s] cyc=%llu\n", KEYS[i], (unsigned long long)cyc);
        }
}

static void note_event(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

/* 函数入口计数（采样点命中） */
static const char *WATCH[] = {
    "sp804_timer_interrupt", "tick_handle_periodic", "update_process_times",
    "scheduler_tick", "hrtimer_interrupt", "arch_timer_handler_phys",
    "arch_timer_handler_virt", "gic_handle_irq", "gic_eoi_irq",
    "handle_fasteoi_irq", "calibrate_delay", "rest_init", "kernel_init",
    "panic", "console_init", "do_basic_setup", "cpu_startup_entry",
    "vprintk_emit", "console_unlock", "tick_sched_timer", "tick_periodic",
};
static uint64_t W_ADDR[sizeof(WATCH)/sizeof(WATCH[0])];
static uint64_t W_CNT[sizeof(WATCH)/sizeof(WATCH[0])];
static uint64_t W_PREV[sizeof(WATCH)/sizeof(WATCH[0])];

/* 每步精确入口计数（小集合，开销可接受） */
static const char *HOT[] = {
    "gic_handle_irq", "generic_handle_domain_irq", "handle_fasteoi_irq",
    "handle_irq_event", "__handle_irq_event_percpu", "sp804_timer_interrupt",
    "tick_handle_periodic", "update_process_times", "scheduler_tick",
    "arch_timer_handler_phys", "arch_timer_handler_virt",
};
static uint64_t HOT_ADDR[sizeof(HOT)/sizeof(HOT[0])];
static uint64_t HOT_CNT[sizeof(HOT)/sizeof(HOT[0])];
static int HOT_INIT;
static void load_hot(void) {
    for (unsigned i = 0; i < sizeof(HOT)/sizeof(HOT[0]); i++) {
        HOT_ADDR[i] = 0; HOT_CNT[i] = 0;
        for (int k = 0; k < S_N; k++)
            if (sym_match(S_NAME[k], HOT[i])) { HOT_ADDR[i] = S_ADDR[k]; break; }
    }
}
static int W_INIT;
static void load_watch(void) {
    for (unsigned i = 0; i < sizeof(WATCH)/sizeof(WATCH[0]); i++) {
        W_ADDR[i] = 0; W_CNT[i] = 0; W_PREV[i] = 0;
        for (int k = 0; k < S_N; k++)
            if (sym_match(S_NAME[k], WATCH[i])) { W_ADDR[i] = S_ADDR[k]; break; }
    }
}

static void snapshot(const char *tag, uint64_t cyc, uint64_t pc) {
    uint64_t o;
    const char *nm = sym_of(pc, &o);
    uint64_t t0ctl = 0, t0val = 0, t0ris = 0, gctlr = 0, gpmr = 0, e0 = 0, p0 = 0, p1 = 0;
    armemu_machine_dbg(M, "t0.control", &t0ctl);
    armemu_machine_dbg(M, "t0.value", &t0val);
    armemu_machine_dbg(M, "t0.ris", &t0ris);
    armemu_machine_dbg(M, "gic.ctlr", &gctlr);
    armemu_machine_dbg(M, "gic.pmr", &gpmr);
    armemu_machine_dbg(M, "gic.enable.0", &e0);
    armemu_machine_dbg(M, "gic.pending.0", &p0);
    armemu_machine_dbg(M, "gic.pending.1", &p1);
    note_event("[%s cyc=%llu] pc=%s+0x%llx t0ctl=%llx t0val=%llx t0ris=%llx "
               "gctlr=%llx pmr=%llx en0=%llx pend0=%llx pend1=%llx "
               "cntpctl=%llx cntpcval=%llx cntvctl=%llx cntvcval=%llx daif=%x irqpen=%d\n",
               tag, (unsigned long long)cyc, nm, (unsigned long long)o,
               (unsigned long long)t0ctl, (unsigned long long)t0val,
               (unsigned long long)t0ris, (unsigned long long)gctlr,
               (unsigned long long)gpmr, (unsigned long long)e0,
               (unsigned long long)p0, (unsigned long long)p1,
               (unsigned long long)E->cntp_ctl, (unsigned long long)E->cntp_cval,
               (unsigned long long)E->cntv_ctl, (unsigned long long)E->cntv_cval,
               (unsigned)(E->daif & 0xF), E->irq_pending);
}

static void hook(void *user);
static void (*g_prev_step)(void *) = NULL;
static void *g_prev_step_user = NULL;

static void combined_hook(void *user) {
    if (g_prev_step) g_prev_step(g_prev_step_user);
    hook(user);
}

/* mem hook：观测 timer/GICC MMIO 语义证据 */
static void memhook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    (void)user; (void)va; (void)bytes; (void)walked;
    static int n_ev;
    /* GICC IAR 读：内核确实在取中断 */
    if (!is_write && pa == GICC_BASE_DEF + 0x0C) {
        g_iar_rd++;
        uint64_t p0 = 0, p1 = 0, e0 = 0, e1 = 0, pmr = 0, ctlr = 0;
        armemu_machine_dbg(M, "gic.pending.0", &p0);
        armemu_machine_dbg(M, "gic.pending.1", &p1);
        armemu_machine_dbg(M, "gic.enable.0", &e0);
        armemu_machine_dbg(M, "gic.enable.1", &e1);
        armemu_machine_dbg(M, "gic.pmr", &pmr);
        armemu_machine_dbg(M, "gic.ctlr", &ctlr);
        if (n_ev++ < 20)
            note_event("[mmio iar rd cyc=%llu pc=%llx va=%llx x19=%llx pend=%llx/%llx en=%llx/%llx pmr=%llx ctlr=%llx]\n",
                       (unsigned long long)E->cycles, (unsigned long long)E->pc,
                       (unsigned long long)va, (unsigned long long)E->x[19],
                       (unsigned long long)p0, (unsigned long long)p1,
                       (unsigned long long)e0, (unsigned long long)e1,
                       (unsigned long long)pmr, (unsigned long long)ctlr);
    }
    if (is_write && pa == GICC_BASE_DEF + 0x10) g_eoir_wr++;
    if (is_write && pa == 0x09000000ull) {
        g_uart_dr++;
        g_last_print_cyc = E->cycles;
    }
    if (is_write && pa == GICC_BASE_DEF + 0x00) {
        g_gic_ctlr_wr++;
        if (n_ev++ < 40)
            note_event("[mmio gicc ctlr wr cyc=%llu val=%llx]\n",
                       (unsigned long long)E->cycles, (unsigned long long)val);
    }
    if (is_write && pa == TIMER_BASE_DEF + 0x00) { g_tload_wr++; if (n_ev++ < 20) note_event("[mmio t0 LOAD wr cyc=%llu val=%llx]\n", (unsigned long long)E->cycles, (unsigned long long)val); }
    if (is_write && pa == TIMER_BASE_DEF + 0x08) { g_tctrl_wr++;  if (n_ev++ < 20) note_event("[mmio t0 CTRL wr cyc=%llu val=%llx]\n", (unsigned long long)E->cycles, (unsigned long long)val); }
    if (is_write && pa == TIMER_BASE_DEF + 0x0C) { g_intclr_wr++; if (n_ev++ < 40) note_event("[mmio t0 INTCLR wr cyc=%llu pc=%llx]\n", (unsigned long long)E->cycles, (unsigned long long)E->pc); }
    if (!is_write && pa == TIMER_BASE_DEF + 0x10) { g_tris_rd++; }
    if (!is_write && pa == TIMER_BASE_DEF + 0x04) { g_tval_rd++; }
    if (is_write && pa >= TIMER_BASE_DEF && pa < TIMER_BASE_DEF + 0x200) {
        unsigned off = (unsigned)(pa - TIMER_BASE_DEF);
        if (off < 0x20) g_tw_off[off]++;
        if (g_tw_n < TW_CAP) {
            g_tw[g_tw_n].cyc = E->cycles; g_tw[g_tw_n].off = off;
            g_tw[g_tw_n].val = val;     g_tw[g_tw_n].pc  = E->pc;
            g_tw_n++;
        }
    }
    /* GICD 使能/屏蔽/挂起/配置写追踪 */
    if (is_write && pa >= GICD_BASE_DEF && pa < GICD_BASE_DEF + 0x1000) {
        static int n_gic;
        if (n_gic++ < 120)
            note_event("[gicd wr cyc=%llu off=0x%llx val=%llx pc=%llx]\n",
                       (unsigned long long)E->cycles,
                       (unsigned long long)(pa - GICD_BASE_DEF),
                       (unsigned long long)val, (unsigned long long)E->pc);
    }
    /* handle_irq_event 的 INPROGRESS 置位/清除指令逐一取证 */
    if (is_write && (E->pc == 0xffffffc008145d80ull || E->pc == 0xffffffc008145dd0ull)) {
        note_event("[inprogress-%s cyc=%llu pc=%llx va=%llx pa=%llx val=%llx walked=%d]\n",
                   E->pc == 0xffffffc008145d80ull ? "set" : "clr",
                   (unsigned long long)E->cycles, (unsigned long long)E->pc,
                   (unsigned long long)va, (unsigned long long)pa,
                   (unsigned long long)val, walked);
    }
}

static void hook(void *user) {
    emu64 *e = user;
    uint64_t cyc = e->cycles;
    uint64_t pc = e->pc;

    /* 异常向量进入统计：hook 看到的是「已执行完向量首指令、pc 已前进」的地址，
     * 因此按区间沿跳变计数。EL1h IRQ=vbar+0x280；EL1h sync=+0x200。 */
    if (e->vbar_el1 != g_last_vbar) g_last_vbar = e->vbar_el1;
    if (g_last_vbar) {
        int in_irq = (pc >= g_last_vbar + 0x280 && pc < g_last_vbar + 0x2C0);
        int was_irq = (g_prev_raw_pc >= g_last_vbar + 0x280 && g_prev_raw_pc < g_last_vbar + 0x2C0);
        if (in_irq && !was_irq) g_irq_enter++;
        int in_sync = (pc >= g_last_vbar + 0x200 && pc < g_last_vbar + 0x240);
        int was_sync = (g_prev_raw_pc >= g_last_vbar + 0x200 && g_prev_raw_pc < g_last_vbar + 0x240);
        if (in_sync && !was_sync) g_sync_enter_el1++;
    }
    g_prev_raw_pc = pc;
    if ((e->cur_insn & 0xFFE0001Fu) == 0xD4200000u) {
        uint32_t imm = (e->cur_insn >> 5) & 0xFFFF;
        if (imm != 0x800) g_brk_non800++;
    }
    if (e->cur_insn == 0xD503207Fu) g_wfi++;
    note_key(pc, cyc);
    g_pcring[g_pcring_n++ % PCRING] = pc;
    if (HOT_INIT)
        for (unsigned j = 0; j < sizeof(HOT)/sizeof(HOT[0]); j++)
            if (HOT_ADDR[j] && pc == HOT_ADDR[j]) HOT_CNT[j]++;
    /* 信号/undef 源头取证 */
    if (pc == 0xffffffc008026b00ull) {
        static int n_du;
        uint64_t regs = e->x[0];
        if (n_du++ < 10)
            fprintf(stderr, "[do_undefinstr cyc=%llu regs=%llx f8=%llx pc=%llx pstate=%llx]\n",
                    (unsigned long long)cyc, (unsigned long long)regs,
                    (unsigned long long)host_rd_u64(regs + 0xf8),
                    (unsigned long long)host_rd_u64(regs + 0x100),
                    (unsigned long long)host_rd_u64(regs + 0x108));
    }
    if ((pc == 0xffffffc008026454ull || pc == 0xffffffc0080cea60ull) &&
        (e->x[0] & 0xffff) == 4) {
        static int n_sf;
        if (n_sf++ < 10) {
            fprintf(stderr, "[force_sig=SIGILL cyc=%llu pc=%llx el=%d]\n",
                    (unsigned long long)cyc, (unsigned long long)e->pc, e->el & 3);
            unsigned n = g_pcring_n < PCRING ? g_pcring_n : PCRING;
            unsigned st = (g_pcring_n - n) % PCRING;
            unsigned skip = n > 24 ? n - 24 : 0;
            for (unsigned i = skip; i < n; i++)
                fprintf(stderr, "   sig-pc %llx\n",
                        (unsigned long long)g_pcring[(st + i) % PCRING]);
        }
    }
    if (pc == 0xffffffc0080be7d8ull) {
        static int n_ge;
        if (n_ge++ < 10)
            fprintf(stderr, "[do_group_exit cyc=%llu code=%llx]\n",
                    (unsigned long long)cyc, (unsigned long long)e->x[0]);
    }
    /* EL0 同步异常入口（undef/abort）取证：定位 init SIGILL 的具体指令 */
    {
        static uint64_t prev_pc2;
        int in_lo = g_last_vbar && pc >= g_last_vbar + 0x400ull && pc < g_last_vbar + 0x440ull;
        int was_lo = g_last_vbar && prev_pc2 >= g_last_vbar + 0x400ull && prev_pc2 < g_last_vbar + 0x440ull;
        if (in_lo && !was_lo) {
            uint64_t upc = e->elr_el[1];
            uint64_t pa = 0; uint8_t b[4] = {0,0,0,0};
            if (va2pa(e, upc, &pa) == 0 && pa + 4 <= e->memsz) {
                b[0]=e->mem[pa]; b[1]=e->mem[pa+1]; b[2]=e->mem[pa+2]; b[3]=e->mem[pa+3];
            }
            fprintf(stderr, "[el0-sync-entry cyc=%llu ec=%llu esr=%llx far=%llx elr=%llx bytes=%02x%02x%02x%02x]\n",
                    (unsigned long long)cyc, (unsigned long long)(e->esr_el1 >> 26),
                    (unsigned long long)e->esr_el1, (unsigned long long)e->far_el1,
                    (unsigned long long)upc, b[0], b[1], b[2], b[3]);
            if (g_sync_n < SYNC_CAP) {
                g_sync[g_sync_n].cyc = cyc; g_sync[g_sync_n].esr = e->esr_el1;
                g_sync[g_sync_n].far = e->far_el1; g_sync[g_sync_n].insn = e->cur_insn;
            }
            g_sync_n++;
        }
        prev_pc2 = pc;
    }
    /* preempt_schedule_irq 入口前置条件取证 */
    if (pc == 0xffffffc009038ef4ull || pc == 0xffffffc009038f00ull) {
        static int n_ps;
        if (n_ps++ < 20)
            fprintf(stderr, "[preempt-chk %llx cyc=%llu sp_el0=%llx precnt=%llx daif=%x x30=%llx]\n",
                    (unsigned long long)pc, (unsigned long long)cyc,
                    (unsigned long long)e->sp[0],
                    (unsigned long long)(e->sp[0] ? host_rd_u64(e->sp[0] + 0x10) : 0),
                    (unsigned)(e->daif & 0xF), (unsigned long long)e->x[30]);
    }
    /* set_next_event_phys：观察 cntpct 与请求的 delta（定位负 delta 来源） */
    if (pc == 0xffffffc008c01a84ull) {
        static int n_sne;
        if (n_sne++ < 20)
            fprintf(stderr, "[set-next cyc=%llu x9(cntpct)=%llx x0(delta)=%llx x10=%llx]\n",
                    (unsigned long long)cyc, (unsigned long long)e->x[9],
                    (unsigned long long)e->x[0], (unsigned long long)e->x[10]);
    }
    /* ARM generic timer 系统寄存器写追踪（定位比较器到期后 CVAL 是否被重编） */
    {
        uint32_t p = e->cur_insn & 0xFFFFFFE0u;
        if (!((p ^ 0xD51BE200u) & 0xFFFFFFE0u) || !((p ^ 0xD51BE240u) & 0xFFFFFFE0u) ||
            !((p ^ 0xD51BE220u) & 0xFFFFFFE0u) || !((p ^ 0xD51BE300u) & 0xFFFFFFE0u) ||
            !((p ^ 0xD51BE340u) & 0xFFFFFFE0u) || !((p ^ 0xD51BE320u) & 0xFFFFFFE0u)) {
            static int n_sr;
            unsigned rt = e->cur_insn & 31;
            if (n_sr++ < 60)
                fprintf(stderr, "[timer-sr wr cyc=%llu pc=%llx pat=%08x rt=%u val=%llx]\n",
                        (unsigned long long)cyc, (unsigned long long)e->pc, p, rt,
                        (unsigned long long)e->x[rt]);
        }
    }
    /* 密集轨迹：用于锁定 tick 路径内的具体循环 */
    if (cyc >= g_tlo && cyc <= g_thi && g_dense_n < 40000) {
        if (pc == 0xffffffc0082a5114ull) {
            static int ln;
            if (ln++ < 20)
                fprintf(stderr, "[loop cyc=%llu x21=%llx m0=%llx m8=%llx m10=%llx m18=%llx x25=%llx x24=%llx tp=%llx w74=%llx]\n",
                        (unsigned long long)cyc,
                        (unsigned long long)e->x[21],
                        (unsigned long long)host_rd_u64(e->x[21]),
                        (unsigned long long)host_rd_u64(e->x[21] + 8),
                        (unsigned long long)host_rd_u64(e->x[21] + 0x10),
                        (unsigned long long)host_rd_u64(e->x[21] + 0x18),
                        (unsigned long long)e->x[25], (unsigned long long)e->x[24],
                        (unsigned long long)e->tpidr_el1,
                        (unsigned long long)host_rd_u64(e->x[25] + 0x74));
        }
        fprintf(stderr, "[dense %llu cyc=%llu pc=%llx]\n",
                (unsigned long long)g_dense_n, (unsigned long long)cyc,
                (unsigned long long)pc);
        g_dense_n++;
    }
    /* handle_irq_event 入口后的逐指令轨迹（限 300 条），定位丢失清除指令的分叉 */
    static int tr_on, tr_n;
    if (pc == 0xffffffc008145d40ull) { tr_on = 1; tr_n = 0; }
    if (tr_on) {
        if (pc == 0xffffffc008145dc4ull || pc == 0xffffffc008145dd0ull)
            fprintf(stderr, "[evt-hit cyc=%llu pc=%llx]\n",
                    (unsigned long long)cyc, (unsigned long long)pc);
        if (tr_n++ < 20000)
            fprintf(stderr, "[evt %d cyc=%llu pc=%llx]\n", tr_n,
                    (unsigned long long)cyc, (unsigned long long)pc);
        else tr_on = 0;
    }

    if (cyc < g_start) return;

    /* 采样环：stride 8192 */
    if ((cyc & (SAMPLE_STRIDE - 1)) == 0) {
        g_ring[g_ring_n++ % RING_CAP] = pc;
        if (pc == g_last_pc) {
            g_same_run++;
            if (g_same_run > g_max_same_run) { g_max_same_run = g_same_run; g_max_same_pc = pc; }
        } else {
            g_same_run = 0;
            g_last_pc = pc;
        }
        if (W_INIT) {
            for (unsigned i = 0; i < sizeof(WATCH)/sizeof(WATCH[0]); i++)
                if (W_ADDR[i] && pc == W_ADDR[i]) {
                    W_CNT[i]++;
                    if (i == 9) {   /* handle_fasteoi_irq：dump desc/action 状态 */
                        uint64_t desc = e->x[0];
                        uint64_t act = host_rd_u64(desc + 0x78);
                        uint64_t ist = host_rd_u64(desc + 0x84);
                        uint64_t v8  = host_rd_u64(desc + 0xfc);
                        uint64_t d40 = host_rd_u64(desc + 0x40);
                        uint64_t d48 = host_rd_u64(desc + 0x48);
                        uint64_t st0 = host_rd_u64(desc);
                        uint64_t h0 = act ? host_rd_u64(act) : 0;
                        uint64_t h1 = act ? host_rd_u64(act + 8) : 0;
                        uint64_t h2 = act ? host_rd_u64(act + 0x10) : 0;
                        static int n_hit;
                        if (n_hit++ < 12)
                            fprintf(stderr, "[fasteoi desc=%llx act=%llx handler=%llx devid=%llx a10=%llx "
                                    "istate=%llx f84=%llx d40=%llx d48=%llx state=%llx]\n",
                                    (unsigned long long)desc, (unsigned long long)act,
                                    (unsigned long long)h0, (unsigned long long)h1,
                                    (unsigned long long)h2, (unsigned long long)ist,
                                    (unsigned long long)v8, (unsigned long long)d40,
                                    (unsigned long long)d48, (unsigned long long)st0);
                    }
                }
        }
    }
    /* 每 134M 步报告一次事件增量 */
    static uint64_t next_rep;
    if (cyc >= next_rep) {
        next_rep = cyc + (1ull << 27);
        uint64_t risv = 0;
        armemu_machine_dbg(M, "t0.ris", &risv);
        fprintf(stderr, "[rep cyc=%llu] irq_enter=%llu iar_rd=%llu eoir_wr=%llu "
                "uart_dr=%llu intclr=%llu isr=%llu tickper=%llu upt=%llu sched=%llu "
                "fasteoi=%llu gichandle=%llu t0ris=%llx\n",
                (unsigned long long)cyc,
                (unsigned long long)g_irq_enter, (unsigned long long)g_iar_rd,
                (unsigned long long)g_eoir_wr, (unsigned long long)g_uart_dr,
                (unsigned long long)g_intclr_wr,
                (unsigned long long)W_CNT[0], (unsigned long long)W_CNT[1],
                (unsigned long long)W_CNT[2], (unsigned long long)W_CNT[3],
                (unsigned long long)W_CNT[9], (unsigned long long)W_CNT[7],
                (unsigned long long)risv);
    }
    /* 里程碑 */
    static uint64_t next_mile;
    if (cyc >= next_mile) {
        next_mile = cyc + MILE_STRIDE;
        if (g_mile_n < MILE_CAP) {
            g_mile_cyc[g_mile_n] = cyc;
            g_mile_pc[g_mile_n] = e->pc;
            g_mile_n++;
        }
        snapshot("mile", cyc, e->pc);
    }
}

static uint8_t *readf(const char *p, size_t *sz) {
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(n);
    if (fread(b, 1, n, f) != (size_t)n) exit(2);
    fclose(f);
    *sz = n;
    return b;
}

/* 直方图：把采样 PC 聚合到符号（含偏移桶，超过 4K 的偏移折到函数级） */
static void histogram(void) {
    unsigned n = g_ring_n < RING_CAP ? g_ring_n : RING_CAP;
    if (!n) { fprintf(stderr, "[hist] no samples\n"); return; }
    /* 简单计数：用地址排序后线性扫描聚合同符号 */
    uint64_t *tmp = malloc(sizeof(uint64_t) * n);
    for (unsigned i = 0; i < n; i++) tmp[i] = g_ring[i];
    /* 插入排序太慢；用 qsort */
    qsort(tmp, n, sizeof(uint64_t), pc_cmp);
    fprintf(stderr, "[hist] samples=%u window=[cyc %llu .. %llu]\n", n,
            (unsigned long long)(E->cycles - (uint64_t)n * SAMPLE_STRIDE),
            (unsigned long long)E->cycles);
    /* 聚合：相同符号合并；只打印计数前 40 */
    typedef struct { const char *name; uint64_t cnt; uint64_t lo, hi; } Ent;
    Ent *ents = malloc(sizeof(Ent) * (n + 1));
    int ne = 0;
    for (unsigned i = 0; i < n;) {
        uint64_t va = tmp[i];
        const char *nm = sym_of(va, NULL);
        uint64_t j = i;
        uint64_t lo = va, hi = va;
        while (j < n && strcmp(sym_of(tmp[j], NULL), nm) == 0) {
            if (tmp[j] < lo) lo = tmp[j];
            if (tmp[j] > hi) hi = tmp[j];
            j++;
        }
        ents[ne].name = nm; ents[ne].cnt = j - i; ents[ne].lo = lo; ents[ne].hi = hi;
        ne++;
        i = j;
    }
    /* 按计数排序（选择前 40 即可，n 大但 ne 有限） */
    for (int i = 0; i < ne && i < 40; i++) {
        int best = i;
        for (int j = i + 1; j < ne; j++) if (ents[j].cnt > ents[best].cnt) best = j;
        Ent t = ents[i]; ents[i] = ents[best]; ents[best] = t;
        uint64_t off = ents[i].lo - S_ADDR[0];
        (void)off;
        fprintf(stderr, "  %8llu  %-40s [0x%llx..0x%llx]\n",
                (unsigned long long)ents[i].cnt, ents[i].name,
                (unsigned long long)ents[i].lo, (unsigned long long)ents[i].hi);
    }
    fprintf(stderr, "[hist] distinct syms=%d\n", ne);
    free(ents);
    free(tmp);
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s boot vendor init [max] [start] [system.map]\n", argv[0]);
        return 2;
    }
    uint64_t max_insns = argc > 4 ? strtoull(argv[4], NULL, 0) : 2400000000ull;
    g_start = argc > 5 ? strtoull(argv[5], NULL, 0) : 1200000000ull;
    if (argc > 7) g_tlo = strtoull(argv[7], NULL, 0);
    if (argc > 8) g_thi = strtoull(argv[8], NULL, 0);
    const char *map = argc > 6 ? argv[6] : "build/w13-ack-system.map";
    load_map(map);
    load_keys();
    load_watch();
    load_hot();
    W_INIT = 1;
    HOT_INIT = 1;

    size_t bs, vs, is;
    uint8_t *boot = readf(argv[1], &bs);
    uint8_t *vb = readf(argv[2], &vs);
    uint8_t *ib = readf(argv[3], &is);
    const uint64_t memsz = 0x40000000ull + (1ull << 30) + (64ull << 20);
    emu64 *e = emu64_new(memsz);
    E = e;
    uint64_t entry;
    if (armemu_boot_android_setup(e, boot, bs, vb, vs, ib, is, NULL, 0, &entry) != 0) {
        fprintf(stderr, "setup fail\n");
        return 1;
    }
    /* 挂默认机器（UART/timer/GIC），并把其 step hook 链到我们的采样 hook 之前 */
    M = armemu_machine_default(e);
    g_prev_step = e->step_hook;
    g_prev_step_user = e->step_hook_user;
    e->out_cb = uart_out;
    g_serial = fopen("build/w14-serial.txt", "w");
    emu64_set_mem_hook(e, memhook, e);
    /* 组合 hook：先机器 tick（保留原 step hook），再采样 */
    emu64_set_step_hook(e, combined_hook, e);

    int rc = emu64_run(e, entry, max_insns);
    fprintf(stderr, "\n[run rc=%d err=%d pc=%llx halted=%d cycles=%llu fault_addr=%llx el=%d]\n",
            rc, emu64_last_error(e), (unsigned long long)emu64_pc(e), e->halted,
            (unsigned long long)e->cycles, (unsigned long long)e->fault_addr, e->el & 3);
    fprintf(stderr, "[events] irq_vec_enter=%llu sync_vec_enter=%llu iar_rd=%llu "
            "intclr_wr=%llu tload_wr=%llu tctrl_wr=%llu tris_rd=%llu tval_rd=%llu "
            "brk_non800=%llu uart_dr=%llu last_print_cyc=%llu eoir_wr=%llu wfi=%llu\n",
            (unsigned long long)g_irq_enter, (unsigned long long)g_sync_enter_el1,
            (unsigned long long)g_iar_rd, (unsigned long long)g_intclr_wr,
            (unsigned long long)g_tload_wr, (unsigned long long)g_tctrl_wr,
            (unsigned long long)g_tris_rd, (unsigned long long)g_tval_rd,
            (unsigned long long)g_brk_non800, (unsigned long long)g_uart_dr,
            (unsigned long long)g_last_print_cyc, (unsigned long long)g_eoir_wr,
            (unsigned long long)g_wfi);
    fprintf(stderr, "[iar ids]");
    for (int i = 0; i < 128; i++)
        if (g_iar_id[i]) fprintf(stderr, " id%d=%llu", i, (unsigned long long)g_iar_id[i]);
    fprintf(stderr, "\n");
    fprintf(stderr, "[keys]");
    for (unsigned i = 0; i < sizeof(KEYS)/sizeof(KEYS[0]); i++)
        if (KEY_ADDR[i]) fprintf(stderr, " %s=%d", KEYS[i], KEY_HIT[i]);
    fprintf(stderr, "\n");
    fprintf(stderr, "[watch counts]");
    for (unsigned i = 0; i < sizeof(WATCH)/sizeof(WATCH[0]); i++)
        fprintf(stderr, " %s=%llu", WATCH[i], (unsigned long long)W_CNT[i]);
    fprintf(stderr, "\n");
    fprintf(stderr, "[hot exact-entry counts]");
    for (unsigned i = 0; i < sizeof(HOT)/sizeof(HOT[0]); i++)
        fprintf(stderr, " %s=%llu", HOT[i], (unsigned long long)HOT_CNT[i]);
    fprintf(stderr, "\n");
    fprintf(stderr, "[timer wr offs]");
    for (unsigned o = 0; o < 0x20; o++)
        if (g_tw_off[o]) fprintf(stderr, " 0x%x=%llu", o, (unsigned long long)g_tw_off[o]);
    fprintf(stderr, "\n[timer wr trace]");
    for (unsigned i = 0; i < g_tw_n; i++)
        fprintf(stderr, " [cyc=%llu off=0x%llx val=%llx pc=%llx]",
                (unsigned long long)g_tw[i].cyc, (unsigned long long)g_tw[i].off,
                (unsigned long long)g_tw[i].val, (unsigned long long)g_tw[i].pc);
    fprintf(stderr, "\n");
    fprintf(stderr, "[el0-sync total=%llu last 80]\n", (unsigned long long)g_sync_n);
    {
        unsigned n = g_sync_n < SYNC_CAP ? g_sync_n : SYNC_CAP;
        unsigned st = (g_sync_n - n) % SYNC_CAP;
        unsigned skip = n > 80 ? n - 80 : 0;
        for (unsigned i = skip; i < n; i++) {
            unsigned k = (st + i) % SYNC_CAP;
            fprintf(stderr, "  cyc=%llu esr=%llx ec=%llu far=%llx insn=%08x\n",
                    (unsigned long long)g_sync[k].cyc,
                    (unsigned long long)g_sync[k].esr,
                    (unsigned long long)(g_sync[k].esr >> 26),
                    (unsigned long long)g_sync[k].far,
                    (unsigned)g_sync[k].insn);
        }
    }
    fprintf(stderr, "[pcring last 512]\n");
    {
        unsigned n = g_pcring_n < PCRING ? g_pcring_n : PCRING;
        unsigned st = (g_pcring_n - n) % PCRING;
        for (unsigned i = 0; i < n; i++)
            fprintf(stderr, "  %llx\n", (unsigned long long)g_pcring[(st + i) % PCRING]);
    }
    fprintf(stderr, "[stuck] max_same_run=%llu pc=%llx (%s)\n",
            (unsigned long long)g_max_same_run,
            (unsigned long long)g_max_same_pc,
            sym_of(g_max_same_pc, NULL));

    fprintf(stderr, "\n[milestones]\n");
    for (int i = 0; i < g_mile_n; i++)
        fprintf(stderr, "  [%3d] cyc=%llu %s\n", i,
                (unsigned long long)g_mile_cyc[i],
                sym_of(g_mile_pc[i], NULL));

    /* 最近采样窗口去重 PC（最多 64 个不同值，按出现顺序） */
    {
        unsigned n = g_ring_n < RING_CAP ? g_ring_n : RING_CAP;
        unsigned st = (g_ring_n - n) % RING_CAP;
        uint64_t seen[64]; int ns = 0;
        fprintf(stderr, "\n[recent distinct pcs in sample window]\n");
        for (unsigned i = 0; i < n; i++) {
            uint64_t pc = g_ring[(st + i) % RING_CAP];
            int dup = 0;
            for (int k = 0; k < ns; k++) if (seen[k] == pc) { dup = 1; break; }
            if (!dup && ns < 64) {
                seen[ns++] = pc;
                uint64_t off;
                fprintf(stderr, "  %s+0x%llx\n", sym_of(pc, &off), (unsigned long long)off);
            }
        }
    }

    histogram();
    snapshot("final", e->cycles, e->pc);

    fprintf(stderr, "\n[serial tail]\n%s\n[serial len=%zu]\n", g_serbuf, g_serlen);
    if (g_serial) fclose(g_serial);
    return 0;
}
