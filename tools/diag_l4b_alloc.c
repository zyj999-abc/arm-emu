/* diag_l4b_alloc.c — 波13：ACK __rmqueue_pcplist UBSan trap 现场取证。
 *
 * 用法: ./build/diag_l4b_alloc <boot.img> <vendor_boot.img> <init_boot.img>
 *
 * 观测:
 *   [rmq-in]   get_page_from_freelist 调用 __rmqueue_pcplist 的入参
 *              (zone, order, migratetype, alloc_flags)
 *   [trap-pre] 执行 0xffffffc008341cdc（无条件 b 到 brk#0x5512）前的寄存器，
 *              含被检查的 free_list 地址/内容
 *   [trap]     首个非 0x800 的 brk：寄存器、PC 环、该 PC 处实际字节、
 *              va2pa 解析与 free_area 全量快照
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>

#include "arm64.h"
#include "arm64_internal.h"

#define ZONE_VA      0xffffffc009dc9a00ull   /* contig_page_data = node_zones[0] */
#define FREE_AREA_OFF 0xc0                   /* struct zone.free_area */
#define FREE_AREA_SZ  0x68                   /* sizeof(struct free_area) */
#define MIGRATE_TYPES 6

#define TRAP_PRE  0xffffffc008341cdcull
#define RMQ_CALL  0xffffffc008342d90ull
#define AP_ENTRY  0xffffffc008342784ull
#define NSLAB_CALL 0xffffffc0083640ccull

static emu64 *E;
static void uart_out(const char *buf, void *user) {
    (void)user;
    fputs(buf, stderr);
}
static int g_events;

static uint64_t rd_u64(emu64 *e, uint64_t pa) {
    if (pa + 8 > e->memsz || (pa & 7)) return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
    return v;
}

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

static void ev(const char *fmt, ...) {
    if (g_events++ >= 2000) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

#define RING 4096
static uint64_t g_ring[RING];
static unsigned g_rn;
static int g_trap_done;

static void dump_free_area(emu64 *e) {
    fprintf(stderr, "---- free_area snapshot @zone=%llx ----\n",
            (unsigned long long)ZONE_VA);
    for (int o = 0; o < 11; o++) {
        uint64_t fa = ZONE_VA + FREE_AREA_OFF + (uint64_t)o * FREE_AREA_SZ;
        uint64_t pa;
        fprintf(stderr, "order %2d @%llx:", o, (unsigned long long)fa);
        if (va2pa(e, fa, &pa) != 0 || pa + FREE_AREA_SZ > e->memsz) {
            fprintf(stderr, " <unmapped>\n");
            continue;
        }
        for (int m = 0; m < MIGRATE_TYPES; m++) {
            uint64_t nx = rd_u64(e, pa + (uint64_t)m * 16);
            uint64_t pv = rd_u64(e, pa + (uint64_t)m * 16 + 8);
            fprintf(stderr, " [%d]%llx/%llx", m,
                    (unsigned long long)nx, (unsigned long long)pv);
        }
        uint32_t nr = 0;
        for (int i = 0; i < 4; i++)
            nr |= (uint32_t)rd_u64(e, pa + 0x60 + i * 8) << (8 * i);
        /* nr_free 是 u32，位于 free_area+0x60；上面按 8B 读会串位，改按字节 */
        nr = 0;
        for (int i = 0; i < 4; i++)
            nr |= (uint32_t)e->mem[pa + 0x60 + i] << (8 * i);
        fprintf(stderr, " nr_free=%x\n", nr);
    }
}

static void dump_state(emu64 *e) {
    fprintf(stderr, "==== L4B alloc trap @pc=%llx ====\n",
            (unsigned long long)e->pc);
    fprintf(stderr, "cur_insn=%08x fault_addr=%llx\n", e->cur_insn,
            (unsigned long long)e->fault_addr);
    unsigned n = g_rn < RING ? g_rn : RING;
    unsigned st = (g_rn - n) % RING;
    fprintf(stderr, "recent pcs (newest first):\n");
    for (unsigned i = 0; i < n; i++)
        fprintf(stderr, "  %llx\n",
                (unsigned long long)g_ring[(st + i) % RING]);
    for (int i = 0; i < 31; i++)
        fprintf(stderr, "x%d=%llx%s", i, (unsigned long long)e->x[i],
                (i % 4 == 3) ? "\n" : " ");
    fprintf(stderr, "sp=%llx\n", (unsigned long long)e->sp[e->el & 3]);
    {
        static const uint64_t vas[] = { 0xffffffc008341cc4ull, 0xffffffc008341cc8ull,
            0xffffffc008341cccull, 0xffffffc008341cd0ull, 0xffffffc008341cd4ull,
            0xffffffc008341cd8ull, 0xffffffc008341cdcull };
        for (unsigned q = 0; q < sizeof(vas)/sizeof(vas[0]); q++) {
            uint64_t pa;
            if (va2pa(e, vas[q], &pa) == 0 && pa + 4 <= e->memsz)
                fprintf(stderr, "bytes@%llx: %02x %02x %02x %02x\n",
                        (unsigned long long)vas[q], e->mem[pa], e->mem[pa+1],
                        e->mem[pa+2], e->mem[pa+3]);
        }
    }
    {
        uint64_t pa;
        if (va2pa(e, e->pc, &pa) == 0 && pa + 16 <= e->memsz)
            fprintf(stderr, "pc bytes @pa=%llx: %02x %02x %02x %02x\n",
                    (unsigned long long)pa, e->mem[pa], e->mem[pa + 1],
                    e->mem[pa + 2], e->mem[pa + 3]);
        else
            fprintf(stderr, "pc va2pa failed\n");
    }
    /* x8/x10/x13/x28/x25/x24/x22 + sp 槽 */
    {
        uint64_t spv = e->sp[e->el & 3];
        uint64_t pa, v;
        fprintf(stderr, "sp=%llx\n", (unsigned long long)spv);
        if (va2pa(e, spv + 0x20, &pa) == 0) {
            v = rd_u64(e, pa);
            fprintf(stderr, "[sp+0x20]=%llx", (unsigned long long)v);
            uint64_t pa2;
            if (va2pa(e, v, &pa2) == 0 && pa2 + 8 <= e->memsz)
                fprintf(stderr, " -> *=[%llx]\n", (unsigned long long)rd_u64(e, pa2));
            else
                fprintf(stderr, " (unmapped)\n");
        }
        if (va2pa(e, e->x[8], &pa) == 0 && pa + 16 <= e->memsz) {
            fprintf(stderr, "x8=%llx pa=%llx next=%llx prev=%llx\n",
                    (unsigned long long)e->x[8], (unsigned long long)pa,
                    (unsigned long long)rd_u64(e, pa),
                    (unsigned long long)rd_u64(e, pa + 8));
        } else {
            fprintf(stderr, "x8=%llx <va2pa fail>\n",
                    (unsigned long long)e->x[8]);
        }
    }
    dump_free_area(e);
    fflush(stderr);
}

static uint64_t g_can_pa, g_can_val;
static uint64_t g_fr_pa;
static uint64_t g_smp_save_pa;
static long g_smp_save_ev;
static uint64_t g_fp, g_fp_prev;
static int g_fp_on, g_fp_logged, g_fp_bad_logged, g_fp_zero_logged;
static long g_fr_wr;
static long g_can_seen;
static uint64_t g_lo = 0xffffff8002002f3cull, g_hi = 0xffffff8002002f3full;
static uint64_t g_target_va;
static long g_writes;
static void memhook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    (void)bytes; (void)walked; (void)user;
    if (g_smp_save_pa && pa == g_smp_save_pa) {
        if (++g_smp_save_ev <= 30)
            fprintf(stderr, "[smp-save-ev] pc=%llx wr=%d va=%llx val=%llx\n",
                    (unsigned long long)E->pc, is_write, (unsigned long long)va,
                    (unsigned long long)val);
    }
    if (g_fr_pa && pa == g_fr_pa) {
        if (++g_fr_wr <= 40)
            fprintf(stderr, "[frame-ev] pc=%llx wr=%d va=%llx pa=%llx val=%llx bytes=%d\n",
                    (unsigned long long)E->pc, is_write, (unsigned long long)va,
                    (unsigned long long)pa, (unsigned long long)val, bytes);
    }
    static long can_ev;
    if (g_can_pa && pa == g_can_pa && can_ev < 100) {
        if (++g_can_seen <= 40)
            fprintf(stderr, "[canary-%s] pc=%llx val=%llx\n",
                    is_write ? "wr" : "rd", (unsigned long long)E->pc,
                    (unsigned long long)val);
    }
    if (!is_write) return;
    if (va >= g_lo && va < g_hi) {
        if (++g_writes <= 200)
            fprintf(stderr, "[wr] pc=%llx va=%llx pa=%llx val=%llx\n",
                    (unsigned long long)E->pc, (unsigned long long)va,
                    (unsigned long long)pa, (unsigned long long)val);
    }
    if (g_target_va && va == g_target_va)
        fprintf(stderr, "[WR-AF] pc=%llx val=%llx\n",
                (unsigned long long)E->pc, (unsigned long long)val);
}

static void hook(void *user) {
    emu64 *e = user;
    g_ring[g_rn++ % RING] = e->pc;

    static int n_ap;
    if (n_ap < 20 && e->pc == AP_ENTRY) {
        n_ap++;
        fprintf(stderr, "[ap-entry %d] gfp=%llx order=%llx x30=%llx\n",
                n_ap, (unsigned long long)e->x[0],
                (unsigned long long)(e->x[1] & 0xffff),
                (unsigned long long)e->x[30]);
    }
    {
        if (e->pc == 0xffffffc0080560c8ull) {
            g_fp = e->x[29]; g_fp_on = 1; g_fp_prev = g_fp;
            fprintf(stderr, "[kvm fp] %llx\n", (unsigned long long)g_fp);
        }
        if (g_fp_on && !g_fp_bad_logged && e->pc >= 0xffffffc0080560a0ull &&
            e->pc < 0xffffffc008056558ull && e->x[29] != g_fp) {
            g_fp_bad_logged = 1;
            fprintf(stderr, "[fp-bad-return] pc=%llx x29=%llx expected=%llx\n",
                    (unsigned long long)e->pc, (unsigned long long)e->x[29],
                    (unsigned long long)g_fp);
        }
        if (g_fp_on && e->x[29] == 0) {
            static long fpz;
            if (fpz++ < 2000)
                fprintf(stderr, "[fp-zero] pc=%llx prevpc=%llx\n",
                        (unsigned long long)e->pc,
                        (unsigned long long)g_ring[(g_rn + RING - 2) % RING]);
        }
        if (g_fp_on && !g_fp_logged && e->x[29] != g_fp) {
            g_fp_logged = 1;
            fprintf(stderr, "[fp-clobber] pc=%llx prev=%llx now=%llx\n",
                    (unsigned long long)e->pc, (unsigned long long)g_fp_prev,
                    (unsigned long long)e->x[29]);
        }
        g_fp_prev = e->x[29];
        if (e->pc >= 0xffffffc0080560a0ull && e->pc < 0xffffffc008056370ull) {
            uint64_t prev = g_ring[(g_rn + RING - 2) % RING];
            if (!(prev >= 0xffffffc0080560a0ull && prev < 0xffffffc008056370ull)) {
                static int rcnt;
                if (rcnt++ < 80)
                    fprintf(stderr, "[reenter-kvm] pc=%llx prev=%llx x29=%llx\n",
                            (unsigned long long)e->pc, (unsigned long long)prev,
                            (unsigned long long)e->x[29]);
            }
        }
        if (e->pc == 0xffffffc008056114ull || e->pc == 0xffffffc0080561e4ull ||
            e->pc == 0xffffffc008056360ull || e->pc == 0xffffffc008056364ull) {
            fprintf(stderr, "[kvm-marker %llx] x29=%llx x2=%llx x8=%llx x9=%llx nzcv=%x\n",
                    (unsigned long long)e->pc, (unsigned long long)e->x[29],
                    (unsigned long long)(e->x[2] & 0xffffffff),
                    (unsigned long long)e->x[8], (unsigned long long)e->x[9], e->nzcv);
        }
        if (e->pc == 0xffffffc0080560e0ull) {
            uint64_t va = e->x[29] - 8, pa;
            if (va2pa(e, va, &pa) == 0) {
                g_fr_pa = pa;
                fprintf(stderr, "[frame-canary-store] va=%llx pa=%llx val=%llx\n",
                        (unsigned long long)va, (unsigned long long)pa,
                        (unsigned long long)e->x[8]);
            }
        }
        if (e->pc == 0xffffffc0081ac154ull) {
            uint64_t sp0 = e->sp[e->el & 3], va = sp0 - 0x20, pa;
            if (va2pa(e, va, &pa) == 0) {
                g_smp_save_pa = pa;
                fprintf(stderr, "[smp-save-init] sp0=%llx va=%llx x29=%llx lr=%llx\n",
                        (unsigned long long)sp0, (unsigned long long)va,
                        (unsigned long long)e->x[29], (unsigned long long)e->x[30]);
            }
        }
        if (e->pc == 0xffffffc0081ac2ecull || e->pc == 0xffffffc0081ac2f4ull) {
            fprintf(stderr, "[smp-epi %llx] sp=%llx x29=%llx\n",
                    (unsigned long long)e->pc,
                    (unsigned long long)e->sp[e->el & 3],
                    (unsigned long long)e->x[29]);
        }
        if (e->pc == 0xffffffc0080561c8ull || e->pc == 0xffffffc00805ee3cull ||
            e->pc == 0xffffffc00805ee5cull) {
            fprintf(stderr, "[irqfd %llx] x29=%llx sp=%llx\n",
                    (unsigned long long)e->pc, (unsigned long long)e->x[29],
                    (unsigned long long)e->sp[e->el & 3]);
        }
        if (e->pc == 0xffffffc0086f8cb4ull || e->pc == 0xffffffc0086fa18cull ||
            e->pc == 0xffffffc0086fa19cull) {
            fprintf(stderr, "[blake2s %llx] x29=%llx x30=%llx\n",
                    (unsigned long long)e->pc, (unsigned long long)e->x[29],
                    (unsigned long long)e->x[30]);
        }
        if (e->pc == 0xffffffc0080561dcull) {
            uint64_t fp = e->x[29], va = fp - 8, pa, memv = 0;
            int ok = va2pa(e, va, &pa) == 0;
            if (ok && pa + 8 <= e->memsz)
                for (int i = 0; i < 8; i++) memv |= (uint64_t)e->mem[pa + i] << (8*i);
            fprintf(stderr, "[kvm chk] x29=%llx va=%llx pa=%llx memval=%llx g_fr_pa=%llx\n",
                    (unsigned long long)fp, (unsigned long long)va,
                    (unsigned long long)pa, (unsigned long long)memv,
                    (unsigned long long)g_fr_pa);
        }
        if (e->pc == 0xffffffc0080560dcull || e->pc == 0xffffffc0080561dcull) {
            uint64_t memv = 0;
            if (g_can_pa + 8 <= e->memsz)
                for (int i = 0; i < 8; i++) memv |= (uint64_t)e->mem[g_can_pa + i] << (8*i);
            fprintf(stderr, "[kvm canary %llx] x8=%llx x9=%llx mem@pa=%llx\n",
                    (unsigned long long)e->pc, (unsigned long long)e->x[8],
                    (unsigned long long)e->x[9], (unsigned long long)memv);
        }
        if (e->pc == 0xffffffc0080560a0ull) {
            uint64_t va = e->sp[0] + 0x5b8ull, pa;
            if (va2pa(e, va, &pa) == 0 && pa + 8 <= e->memsz) {
                g_can_pa = pa; g_can_val = rd_u64(e, pa);
                fprintf(stderr, "[canary-init] va=%llx pa=%llx val=%llx\n",
                        (unsigned long long)va, (unsigned long long)pa,
                        (unsigned long long)g_can_val);
            }
        }
        if (e->pc == 0xffffffc009032534ull) {
            uint64_t va = e->sp[0] + 0x5b8ull, pa, ref = 0;
            uint64_t fp = e->x[29], loc = 0;
            if (va2pa(e, va, &pa) == 0 && pa + 8 <= e->memsz) ref = rd_u64(e, pa);
            if (va2pa(e, fp - 8, &pa) == 0 && pa + 8 <= e->memsz) loc = rd_u64(e, pa);
            fprintf(stderr, "[stack-chk-fail] task_canary=%llx frame_canary=%llx sp_el0=%llx\n",
                    (unsigned long long)ref, (unsigned long long)loc,
                    (unsigned long long)e->sp[0]);
        }
        {
        static const uint64_t pcs2[] = {0xffffffc0080f2b44ull, 0xffffffc0080f2e7cull,
            0xffffffc0080f2b7cull, 0xffffffc00801ab58ull, 0xffffffc009028de0ull};
        static const char *nm[] = {"emergency_restart","kernel_restart",
            "kernel_restart_prepare","machine_restart","panic"};
        for (unsigned q=0;q<sizeof(pcs2)/sizeof(pcs2[0]);q++) if (e->pc==pcs2[q]) {
            fprintf(stderr,"[enter %s] x0=%llx x30=%llx\n", nm[q],
                (unsigned long long)e->x[0], (unsigned long long)e->x[30]);
            if (q == 4) {
                uint64_t pa;
                if (va2pa(e, e->x[0], &pa) == 0 && pa + 96 <= e->memsz) {
                    char buf[97]; memcpy(buf, e->mem + pa, 96); buf[96] = 0;
                    fprintf(stderr, "[panic fmt] %s\n", buf);
                fprintf(stderr, "[panic args] x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx\n",
                        (unsigned long long)e->x[1], (unsigned long long)e->x[2],
                        (unsigned long long)e->x[3], (unsigned long long)e->x[4],
                        (unsigned long long)e->x[5]);
                }
                uint64_t fp = e->x[29];
                fprintf(stderr, "[panic fp-chain]\n");
                for (int k = 0; k < 20 && fp; k++) {
                    uint64_t p2, nfp = 0, lr = 0;
                    if (va2pa(e, fp, &p2) == 0 && p2 + 16 <= e->memsz) {
                        nfp = rd_u64(e, p2); lr = rd_u64(e, p2 + 8);
                    }
                    fprintf(stderr, "  [%d] fp=%llx ret=%llx\n", k,
                            (unsigned long long)fp, (unsigned long long)lr);
                    fp = nfp;
                }
            }
            break;
        }
        }
    }
    {
        static const uint64_t pcs[] = {0xffffffc00836517cull,0xffffffc008365190ull,
            0xffffffc00836519cull,0xffffffc0083651a0ull,0xffffffc0083651a4ull,
            0xffffffc0083651a8ull,0xffffffc0083651acull,0xffffffc0083651b0ull,
            0xffffffc0083651b4ull};
        for (unsigned q=0;q<sizeof(pcs)/sizeof(pcs[0]);q++) if (e->pc==pcs[q]) {
            static int cnt;
            if (cnt++ < 200)
                fprintf(stderr,"[calc pc=%llx] w8=%llx w9=%llx w10=%llx w11=%llx w17=%llx\n",
                    (unsigned long long)e->pc,(unsigned long long)(e->x[8]&0xffffffff),
                    (unsigned long long)(e->x[9]&0xffffffff),(unsigned long long)(e->x[10]&0xffffffff),
                    (unsigned long long)(e->x[11]&0xffffffff),(unsigned long long)(e->x[17]&0xffff));
            break;
        }
    }
    static int n_ns;
    if (n_ns < 40 && e->pc == NSLAB_CALL) {
        uint64_t sp = e->x[19];
        uint64_t pa, v;
        char nm[48]; nm[0] = 0;
        if (va2pa(e, sp + 0x60, &pa) == 0 && pa + 8 <= e->memsz) {
            uint64_t np = rd_u64(e, pa);
            if (va2pa(e, np, &pa) == 0 && pa + 47 <= e->memsz)
                memcpy(nm, e->mem + pa, 47), nm[47] = 0;
        }
        uint32_t af = 0, fl = 0;
        if (va2pa(e, sp + 0x3c, &pa) == 0 && pa + 4 <= e->memsz)
            for (int i = 0; i < 4; i++) af |= (uint32_t)e->mem[pa+i] << (8*i);
        if (va2pa(e, sp + 0x8, &pa) == 0 && pa + 4 <= e->memsz)
            for (int i = 0; i < 4; i++) fl |= (uint32_t)e->mem[pa+i] << (8*i);
        n_ns++;
        {
            uint64_t pa;
            if (va2pa(e, sp + 0x3c, &pa) == 0) g_target_va = sp + 0x3c;
        }
        fprintf(stderr, "[newslab %d] s=%llx allocgfp=%llx allocflags=%x flags=%x name=%s\n",
                n_ns, (unsigned long long)sp, (unsigned long long)(e->x[1] & 0xffffffff),
                af, fl, nm);
    }
    static int n_rmq;
    if (n_rmq < 30 && e->pc == RMQ_CALL) {
        n_rmq++;
        fprintf(stderr, "[rmq-in %d] zone=%llx order=%llx mt=%llx af=%llx\n",
                n_rmq, (unsigned long long)e->x[0],
                (unsigned long long)(e->x[1] & 0xffff),
                (unsigned long long)(e->x[2] & 0xff),
                (unsigned long long)(e->x[3] & 0xffffffff));
    }
    if (!g_trap_done && e->pc == TRAP_PRE) {
        uint64_t spv = e->sp[e->el & 3];
        uint64_t p20 = 0;
        uint64_t pa;
        if (va2pa(e, spv + 0x20, &pa) == 0) p20 = rd_u64(e, pa);
        fprintf(stderr,
                "[trap-pre] x8=%llx x10=%llx x13=%llx w28=%llx w25=%llx "
                "w24=%llx x22=%llx [sp+0x20]=%llx\n",
                (unsigned long long)e->x[8], (unsigned long long)e->x[10],
                (unsigned long long)e->x[13],
                (unsigned long long)(e->x[28] & 0xffff),
                (unsigned long long)(e->x[25] & 0xff),
                (unsigned long long)(e->x[24] & 0xffff),
                (unsigned long long)e->x[22], (unsigned long long)p20);
        uint64_t pa8;
        if (va2pa(e, e->x[8], &pa8) == 0)
            fprintf(stderr, "[trap-pre] mem[x8]=%llx/%llx pa=%llx\n",
                    (unsigned long long)rd_u64(e, pa8),
                    (unsigned long long)rd_u64(e, pa8 + 8),
                    (unsigned long long)pa8);
        ev("");
    }
    /* 任意 brk（非 BUG/WARN 的 0x800）即停 */
    if (!g_trap_done && (e->cur_insn & 0xFFE0001Fu) == 0xD4200000u) {
        uint32_t imm = (e->cur_insn >> 5) & 0xFFFF;
        if (imm != 0x800) {
            g_trap_done = 1;
            fprintf(stderr, "[trap] pc=%llx brk #%x\n",
                    (unsigned long long)e->pc, imm);
            dump_state(e);
            e->halted = 1;
        }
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

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s boot vendor init\n", argv[0]); return 2; }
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
    e->out_cb = uart_out;
    emu64_set_mem_hook(e, memhook, e);
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, entry, 400000000ull);
    fprintf(stderr, "[run rc=%d err=%d pc=%llx halted=%d]\n", rc,
            emu64_last_error(e), (unsigned long long)emu64_pc(e), e->halted);
    if (!g_trap_done) dump_state(e);
    return 0;
}
