/* diag_w16_reboot.c — 波16：定位 init 模块加载后 reboot(bootloader) 的发起点。
 *
 * 记录 EL0 全部 SVC（尤其 __NR_reboot=143）的用户返回地址（ELR_EL1）、
 * x0..x3 与此前最近 48 个 EL0 用户 PC；若命中 reboot 则落盘供符号化。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "arm64.h"
#include "arm64_internal.h"
#include "machine.h"

static emu64 *E;
static FILE *g_ser;
static emu64 *g_e;
static char g_tail[512];
static size_t g_tail_n;
static void uart_out(const char *buf, void *user) {
    (void)user;
    if (g_ser) fputs(buf, g_ser);
    /* 输出可能按任意分片到达：维护尾部缓冲以跨片匹配关键字 */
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
    if (strstr(g_tail, "Restarting") || strstr(g_tail, "Reboot failed")) {
        fprintf(stderr, "[uart cyc=%llu tail=%s]\n", (unsigned long long)g_e->cycles, g_tail);
        g_tail[0] = 0; g_tail_n = 0;
    }
}

#define RING 512
static struct { uint64_t cyc, pc, el, x8, x0, x1, x2, x3; } g_ring[RING];
static unsigned g_ring_n;

#define SVC_CAP 512
struct svc_rec { uint64_t cyc, elr, x8, x0, x1, x2, x3; uint64_t pre[RING]; unsigned pre_n; };
static struct svc_rec g_svc[SVC_CAP];
static unsigned g_svc_n;

#define PCCHG 256
struct pc_chg { uint64_t cyc, pc; int el; };
static struct pc_chg g_pcchg[PCCHG];
static unsigned g_pcchg_n;
static uint64_t g_last_pc = ~(uint64_t)0;

static void (*g_prev_step)(void *);
static void *g_prev_step_user;

/* VA->PA（与核心 mmu_walk 同语义；仅供信号现场回溯） */
static int w16_va2pa(emu64 *e, uint64_t va, uint64_t *pa) {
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

static void w16_bt(emu64 *e, uint64_t fp) {
    fprintf(stderr, "  [bt] fp=%llx\n", (unsigned long long)fp);
    for (int i = 0; i < 12; i++) {
        uint64_t pa;
        if (w16_va2pa(e, fp, &pa) != 0 || pa + 16 > e->memsz) {
            fprintf(stderr, "  [bt-%d] fp=%llx -> 翻译失败\n", i, (unsigned long long)fp);
            break;
        }
        uint64_t nfp = 0, lr = 0;
        for (int b = 0; b < 8; b++) {
            nfp |= (uint64_t)e->mem[pa + b] << (8 * b);
            lr |= (uint64_t)e->mem[pa + 8 + b] << (8 * b);
        }
        fprintf(stderr, "  [bt-%d] fp=%llx ret=%llx next_fp=%llx\n", i,
                (unsigned long long)fp, (unsigned long long)lr,
                (unsigned long long)nfp);
        if (!lr || nfp <= fp) break;
        fp = nfp;
    }
}

/* init!InstallRebootSignalHandlers 的 lambda 入口（信号处理器）：
 * 命中即记录 signum(x0)/lr/fp，用于定性是哪个致命信号触发重启。 */
static uint64_t g_handler_pc = 0x314300ull;
static int g_handler_logged;

static void stephook(void *user) {
    (void)user;
    if (g_prev_step) g_prev_step(g_prev_step_user);
    if (E->pc != g_last_pc) {
        unsigned i = g_pcchg_n % PCCHG;
        g_pcchg[i].cyc = E->cycles; g_pcchg[i].pc = E->pc; g_pcchg[i].el = E->el & 3;
        g_pcchg_n++;
        g_last_pc = E->pc;
    }
    /* 只留 EL0 用户 PC（异常向量入口除外） */
    if ((E->el & 3) == 0) {
        unsigned i = g_ring_n % RING;
        g_ring[i].cyc = E->cycles; g_ring[i].pc = E->pc;
        g_ring[i].el = E->el & 3; g_ring[i].x8 = E->x[8];
        g_ring[i].x0 = E->x[0]; g_ring[i].x1 = E->x[1];
        g_ring[i].x2 = E->x[2]; g_ring[i].x3 = E->x[3];
        g_ring_n++;
    }
    /* 抓 __NR_reboot(143)，以及 >423M 步后的全部系统调用（定位重启发起点） */
    /* EL0 未定义指令注入（SIGILL 来源）：EL0->EL1 且 ESR.EC=0、ELR 为用户 VA。
     * 注入走 emu64_run 的 direct-inject 路径（不经 step_hook），故在向量首指令
     * 执行后的第一次 hook 里检测来源 EL 跳变。 */
    static int prev_el = -1;
    if ((E->esr_el1 >> 26) == 0 && (E->el & 3) == 1 && prev_el == 0 &&
        E->elr_el[1] < 0x80000000ull) {
        uint64_t uva = E->elr_el[1], upa = 0;
        uint32_t uinsn = 0;
        if (w16_va2pa(E, uva, &upa) == 0 && upa + 4 <= E->memsz) {
            uinsn = (uint32_t)E->mem[upa] |
                    ((uint32_t)E->mem[upa + 1] << 8) |
                    ((uint32_t)E->mem[upa + 2] << 16) |
                    ((uint32_t)E->mem[upa + 3] << 24);
        }
        fprintf(stderr,
                "[undef-el0] cyc=%llu elr=%llx esr=%llx insn_iss=%08llx "
                "insn_mem=%08x x0=%llx x1=%llx x2=%llx\n",
                (unsigned long long)E->cycles,
                (unsigned long long)E->elr_el[1],
                (unsigned long long)E->esr_el1,
                (unsigned long long)(E->esr_el1 & 0x1FFFFFF),
                uinsn,
                (unsigned long long)E->x[0], (unsigned long long)E->x[1],
                (unsigned long long)E->x[2]);
        unsigned nn = g_ring_n < 48 ? g_ring_n : 48;
        unsigned ss = (g_ring_n - nn) % RING;
        fprintf(stderr, "  pre-el0:");
        for (unsigned j = 0; j < nn; j++)
            fprintf(stderr, " %llx", (unsigned long long)g_ring[(ss + j) % RING].pc);
        fprintf(stderr, "\n");
    }
    prev_el = E->el & 3;
    /* InitAborter(msg)：读出 FirstStageMain 的 LOG(FATAL) 文本 */
    if (E->pc == 0x319278ull && (E->el & 3) == 0) {
        uint64_t p = E->x[0], pa;
        fprintf(stderr, "[init-abort] cyc=%llu msg_ptr=%llx\n",
                (unsigned long long)E->cycles, (unsigned long long)p);
        if (w16_va2pa(E, p, &pa) == 0 && pa < E->memsz) {
            char buf[256];
            size_t k = 0;
            while (k < sizeof buf - 1 && pa + k < E->memsz) {
                char c = (char)E->mem[pa + k];
                if (!c) break;
                buf[k++] = c;
            }
            buf[k] = 0;
            fprintf(stderr, "[init-abort] msg=\"%s\"\n", buf);
        }
    }
    if (!g_handler_logged && E->pc == g_handler_pc && (E->el & 3) == 0) {
        g_handler_logged = 1;
        fprintf(stderr, "[sig-handler] cyc=%llu signum(x0)=%llx lr=%llx fp=%llx "
                "x1=%llx x2=%llx x3=%llx\n",
                (unsigned long long)E->cycles, (unsigned long long)E->x[0],
                (unsigned long long)E->x[30], (unsigned long long)E->x[29],
                (unsigned long long)E->x[1], (unsigned long long)E->x[2],
                (unsigned long long)E->x[3]);
        unsigned nn = g_ring_n < 48 ? g_ring_n : 48;
        unsigned ss = (g_ring_n - nn) % RING;
        fprintf(stderr, "  pre-el0:");
        for (unsigned j = 0; j < nn; j++)
            fprintf(stderr, " %llx", (unsigned long long)g_ring[(ss + j) % RING].pc);
        fprintf(stderr, "\n");
        w16_bt(E, E->x[29]);
    }
    if (E->cur_insn == 0xD4000001u &&
        (E->x[8] == 143 || E->cycles > 421500000ull) &&
        ((E->esr_el1 >> 26) & 0x3F) == 0x15 && g_svc_n < SVC_CAP) {
        unsigned n = g_ring_n < RING ? g_ring_n : RING;
        unsigned st = (g_ring_n - n) % RING;
        struct svc_rec *s = &g_svc[g_svc_n++];
        s->cyc = E->cycles; s->elr = E->elr_el[1];
        s->x8 = E->x[8]; s->x0 = E->x[0]; s->x1 = E->x[1];
        s->x2 = E->x[2]; s->x3 = E->x[3]; s->pre_n = n;
        for (unsigned k = 0; k < n; k++) s->pre[k] = g_ring[(st + k) % RING].pc;
    }
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s boot vendor init [max]\n", argv[0]); return 2; }
    uint64_t max_insns = argc > 4 ? strtoull(argv[4], NULL, 0) : 480000000ull;
    size_t bs, vs, is; uint8_t *boot, *vb, *ib; FILE *f;
    f = fopen(argv[1], "rb"); fseek(f, 0, SEEK_END); bs = ftell(f); fseek(f, 0, SEEK_SET);
    boot = malloc(bs); if (fread(boot, 1, bs, f) != bs) return 2; fclose(f);
    f = fopen(argv[2], "rb"); fseek(f, 0, SEEK_END); vs = ftell(f); fseek(f, 0, SEEK_SET);
    vb = malloc(vs); if (fread(vb, 1, vs, f) != vs) return 2; fclose(f);
    f = fopen(argv[3], "rb"); fseek(f, 0, SEEK_END); is = ftell(f); fseek(f, 0, SEEK_SET);
    ib = malloc(is); if (fread(ib, 1, is, f) != is) return 2; fclose(f);

    const uint64_t memsz = 0x40000000ull + (1ull << 30) + (64ull << 20);
    emu64 *e = emu64_new(memsz); E = e; g_e = e;
    uint64_t entry;
    if (armemu_boot_android_setup(e, boot, bs, vb, vs, ib, is, NULL, 0, &entry) != 0) return 1;
    armemu_machine *m = armemu_machine_default(e);
    /* 波17：可选第 5 参 raw image，作为 virtio-blk 后端（--disk） */
    if (argc > 5 && argv[5][0] &&
        armemu_machine_blk_attach(m, argv[5]) != 0) {
        fprintf(stderr, "blk attach failed: %s\n", argv[5]);
        return 2;
    }
    g_ser = fopen("build/w16-reboot-serial.txt", "w");
    emu64_on_output(e, uart_out, NULL);
    g_prev_step = e->step_hook; g_prev_step_user = e->step_hook_user;
    emu64_set_step_hook(e, stephook, e);
    int rc = emu64_run(e, entry, max_insns);
    if (g_ser) fclose(g_ser);
    fprintf(stderr, "\n[w16-reboot rc=%d err=%d pc=%llx cycles=%llu svc=%u]\n",
            rc, emu64_last_error(e), (unsigned long long)emu64_pc(e),
            (unsigned long long)e->cycles, g_svc_n);
    for (unsigned k = 0; k < g_svc_n; k++) {
        const struct svc_rec *s = &g_svc[k];
        fprintf(stderr, "[svc %u] cyc=%llu elr=%llx x8=%llx x0=%llx x1=%llx "
                "x2=%llx x3=%llx\n", k, (unsigned long long)s->cyc,
                (unsigned long long)s->elr, (unsigned long long)s->x8,
                (unsigned long long)s->x0, (unsigned long long)s->x1,
                (unsigned long long)s->x2, (unsigned long long)s->x3);
        fprintf(stderr, "  pre:");
        for (unsigned j = 0; j < s->pre_n; j++)
            fprintf(stderr, " %llx", (unsigned long long)s->pre[j]);
        fprintf(stderr, "\n");
    }
    {
        unsigned n = g_pcchg_n < PCCHG ? g_pcchg_n : PCCHG;
        unsigned st = (g_pcchg_n - n) % PCCHG;
        unsigned start = n > 48 ? n - 48 : 0;
        fprintf(stderr, "[pcchg] total=%u，最后 %u 次 PC 变化:\n", g_pcchg_n, n - start);
        for (unsigned k = start; k < n; k++) {
            const struct pc_chg *c = &g_pcchg[(st + k) % PCCHG];
            fprintf(stderr, "  cyc=%llu pc=%llx el=%d\n",
                    (unsigned long long)c->cyc, (unsigned long long)c->pc, c->el);
        }
    }
    return 0;
}
