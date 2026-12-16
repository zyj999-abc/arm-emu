/* diag_l4b_mmu.c — 波12 L4b：定位 ACK(VA_BITS=39) 在 fixmap 路径上的
 * 页表遍历/写入缺口。
 *
 * 用法: ./build/diag_l4b_mmu <boot.img> <vendor_boot.img> <init_boot.img>
 *
 * 输出（stderr，重定向到 build/）:
 *   [sysreg] TCR/TTBR/SCTLR 变化事件
 *   [mem-fallback] MMU 打开后仍走 legacy 回落的高位 VA 访问（含 VA/PA/PC）
 *   停住后倾倒: sctlr/tcr/ttbr/根表项/DTB 相关描述符/回溯链
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>

#include "arm64.h"
#include "arm64_internal.h"

#define DTB_PA_HINT 0x42eb0000ull
#define STUCK_LO   0xffffffc009af5d00ull
#define STUCK_HI   0xffffffc009af5e40ull

static emu64 *E;
static int g_events;

static uint64_t rd_u64(emu64 *e, uint64_t pa) {
    if (pa + 8 > e->memsz || (pa & 7)) return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
    return v;
}

/* 与 core mmu_walk_core 同语义（TCR 自适应、块描述符） */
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
    if (g_events++ >= 400) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static uint64_t prev_tcr = ~0ull, prev_ttbr0 = ~0ull, prev_ttbr1 = ~0ull,
                prev_sctlr = ~0ull, prev_mair = ~0ull;

static void check_stuck(emu64 *e);
static void dump_state(void);
static int g_faulted;
static uint64_t g_pcring[128];
static unsigned g_pcn;

static void note_pc(emu64 *e) {
    g_pcring[g_pcn++ % 128] = e->pc;
}

static void hook(void *user) {
    emu64 *e = user;
    if (e->tcr_el1 != prev_tcr) {
        uint64_t o = prev_tcr;
        prev_tcr = e->tcr_el1;
        if (o != ~0ull)
            ev("[sysreg] tcr %llx -> %llx (t0sz=%llu t1sz=%llu) pc=%llx\n",
               (unsigned long long)o, (unsigned long long)e->tcr_el1,
               (unsigned long long)(e->tcr_el1 & 0x3f),
               (unsigned long long)((e->tcr_el1 >> 16) & 0x3f),
               (unsigned long long)e->pc);
    }
    if (e->ttbr0_el1 != prev_ttbr0) {
        uint64_t o = prev_ttbr0;
        prev_ttbr0 = e->ttbr0_el1;
        ev("[sysreg] ttbr0 %llx -> %llx pc=%llx\n",
           (unsigned long long)o, (unsigned long long)e->ttbr0_el1,
           (unsigned long long)e->pc);
    }
    if (e->ttbr1_el1 != prev_ttbr1) {
        uint64_t o = prev_ttbr1;
        prev_ttbr1 = e->ttbr1_el1;
        ev("[sysreg] ttbr1 %llx -> %llx pc=%llx\n",
           (unsigned long long)o, (unsigned long long)e->ttbr1_el1,
           (unsigned long long)e->pc);
    }
    if (e->sctlr_el1 != prev_sctlr) {
        uint64_t o = prev_sctlr;
        prev_sctlr = e->sctlr_el1;
        ev("[sysreg] sctlr %llx -> %llx pc=%llx%s\n",
           (unsigned long long)o, (unsigned long long)e->sctlr_el1,
           (unsigned long long)e->pc,
           (e->sctlr_el1 & 1) ? "  <<< MMU ON" : "");
    }
    check_stuck(e);
    note_pc(e);
    {
        static int n_ap, n_call;
        if (n_ap < 20 && e->pc == 0xffffffc008342784ull) {
            fprintf(stderr, "[ap-entry %d] gfp=%llx order=%llx nid=%llx nm=%llx\n",
                    n_ap++, (unsigned long long)e->x[0],
                    (unsigned long long)e->x[1], (unsigned long long)e->x[2],
                    (unsigned long long)e->x[3]);
        }
        if (n_call < 20 && e->pc == 0xffffffc008342d90ull) {
            fprintf(stderr, "[rmq-call %d] x0(zone)=%llx x1=%llx x2=%llx "
                    "x3=%llx x4=%llx x5=%llx\n", n_call++,
                    (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                    (unsigned long long)e->x[2], (unsigned long long)e->x[3],
                    (unsigned long long)e->x[4], (unsigned long long)e->x[5]);
        }
    }
    if (!g_faulted && e->last_err == ARMEMU_ERR_ILLEGAL_INSN) {
        g_faulted = 1;
        dump_state();
        e->halted = 1;
    }
    if (e->mair_el1 != prev_mair) {
        prev_mair = e->mair_el1;
        ev("[sysreg] mair=%llx pc=%llx\n", (unsigned long long)e->mair_el1,
           (unsigned long long)e->pc);
    }
}

static int g_stuck_hits;
static int g_dumped;
static void check_stuck(emu64 *e) {
    if (!g_dumped && e->pc >= STUCK_LO && e->pc < STUCK_HI) {
        if (++g_stuck_hits >= 2000) {
            g_dumped = 1;
            dump_state();
            e->halted = 1;
        }
    }
}

static void memhook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    (void)user; (void)bytes; (void)val;
    if (!(E->sctlr_el1 & 1)) return;
    /* 高位内核 VA 仍走回落：说明 mmu_walk 失败——正是 fixmap/非恒等映射路径 */
    if (!walked && va >= 0xffffff0000000000ull) {
        static int n;
        if (n++ < 40)
            ev("[mem-fallback] pc=%llx va=%llx -> pa=%llx wr=%d\n",
               (unsigned long long)E->pc, (unsigned long long)va,
               (unsigned long long)pa, is_write);
    }
    /* 命中 DTB 物理页的读访问（无论是否 walked），用于反推 fixmap VA */
    if (!is_write && pa >= DTB_PA_HINT && pa < DTB_PA_HINT + 0x10000) {
        static int m;
        if (m++ < 40)
            ev("[dtb-read] pc=%llx va=%llx pa=%llx walked=%d\n",
               (unsigned long long)E->pc, (unsigned long long)va,
               (unsigned long long)pa, walked);
    }
}

/* ---- 从 TTBR1 根向下 DFS，找出覆盖某物理地址的 VA 路径 ----
 * n 为自顶向下的级别：shifts[n]={39,30,21,12}[n]，块大小=shifts[n]。 */
static int g_paths;
static uint64_t g_target_pa;
static uint64_t g_root;
static const int g_shifts[4] = {39, 30, 21, 12};

static void dfs(uint64_t table, int n, uint64_t va_prefix) {
    if (g_paths >= 12) return;
    for (int i = 0; i < 512; i++) {
        uint64_t desc = rd_u64(E, table + (size_t)i * 8);
        if (!(desc & 1)) continue;
        uint64_t nv = va_prefix | ((uint64_t)i << g_shifts[n]);
        if (!(desc & 2)) { /* block */
            int bbits = g_shifts[n];
            uint64_t base = desc & 0x0000FFFFFFFFF000ull &
                            (0x0000FFFFFFFFFFFFull & (~0ull << bbits));
            if (g_target_pa >= base &&
                g_target_pa < base + (1ull << bbits)) {
                if (g_paths < 12)
                    printf("  [dfs] block n=%d va=%llx desc=%llx "
                           "(target=%llx)\n", n, (unsigned long long)nv,
                           (unsigned long long)desc,
                           (unsigned long long)g_target_pa);
                g_paths++;
            }
            continue;
        }
        if (n < 3) {
            uint64_t child = desc & 0x0000FFFFFFFFF000ull;
            dfs(child, n + 1, nv);
        } else { /* page */
            uint64_t base = desc & 0x0000FFFFFFFFF000ull;
            if (g_target_pa >= base && g_target_pa < base + 0x1000) {
                printf("  [dfs] page n=3 va=%llx desc=%llx\n",
                       (unsigned long long)nv, (unsigned long long)desc);
                g_paths++;
            }
        }
    }
}

static void dump_state(void) {
    emu64 *e = E;
    uint64_t tcr = e->tcr_el1;
    uint64_t root = e->ttbr1_el1 & 0xFFFFFFFFF000ull;
    fprintf(stderr, "==== L4B MMU state @pc=%llx ====\n",
            (unsigned long long)e->pc);
    fprintf(stderr, "el=%d sctlr=%llx tcr=%llx t0sz=%llu t1sz=%llu "
            "ttbr0=%llx ttbr1=%llx mair=%llx\n",
            e->el & 3, (unsigned long long)e->sctlr_el1,
            (unsigned long long)tcr,
            (unsigned long long)(tcr & 0x3f),
            (unsigned long long)((tcr >> 16) & 0x3f),
            (unsigned long long)e->ttbr0_el1,
            (unsigned long long)e->ttbr1_el1,
            (unsigned long long)e->mair_el1);
    fprintf(stderr, "cur_insn=%08x fault_addr=%llx last_err=%d\n",
            e->cur_insn, (unsigned long long)e->fault_addr, e->last_err);
    {
        unsigned n = g_pcn < 128 ? g_pcn : 128;
        unsigned st = (g_pcn - n) % 128;
        fprintf(stderr, "recent pcs:\n");
        for (unsigned i = n; i > 0; i--)
            fprintf(stderr, "  %llx\n",
                    (unsigned long long)g_pcring[(st + i - 1) % 128]);
    }
    for (int i = 0; i < 31; i++)
        fprintf(stderr, "x%d=%llx%s", i, (unsigned long long)e->x[i],
                (i % 4 == 3) ? "\n" : " ");
    fprintf(stderr, "sp=%llx\n", (unsigned long long)e->sp[e->el & 3]);
    /* 根表所有非零项 */
    fprintf(stderr, "root(ttbr1)=%llx nonzero entries:\n",
            (unsigned long long)root);
    int shown = 0;
    for (int i = 0; i < 512 && shown < 24; i++) {
        uint64_t d = rd_u64(e, root + (size_t)i * 8);
        if (d) {
            fprintf(stderr, "  root[%d]=%llx\n", i, (unsigned long long)d);
            shown++;
        }
    }
    {
        static const uint64_t vas[] = {
            0xffffffc00912308cull, 0xffffffc009123090ull,
            0xffffffc009dc9a00ull, 0xffffffc009dc9ed0ull,
            0xffffffc009dc9ef8ull, 0xffffffc009dc9f00ull,
            0xffffffc009e56000ull, 0xffffffc009c4a000ull,
        };
        for (unsigned k = 0; k < sizeof(vas) / sizeof(vas[0]); k++) {
            uint64_t pa;
            fprintf(stderr, "mem %llx pa=%llx:",
                    (unsigned long long)vas[k],
                    (unsigned long long)(va2pa(e, vas[k], &pa) == 0 ? pa : 0));
            if (va2pa(e, vas[k], &pa) != 0 || pa + 8 > e->memsz) {
                fprintf(stderr, " <unmapped>\n");
                continue;
            }
            uint64_t dpa = vas[k] - 0xffffffbfc8000000ull;
            for (int j = 0; j < 8; j++) {
                uint64_t direct = (dpa + (size_t)j * 8 + 8 <= e->memsz)
                                  ? rd_u64(e, dpa + (size_t)j * 8) : 0;
                fprintf(stderr, " %llx/%llx",
                        (unsigned long long)rd_u64(e, pa + (size_t)j * 8),
                        (unsigned long long)direct);
            }
            fprintf(stderr, "\n");
        }
    }
    {
        static const uint64_t pas[] = { 0x4112308cull, 0x41123094ull,
                                        0x41123068ull };
        for (unsigned k = 0; k < sizeof(pas) / sizeof(pas[0]); k++) {
            fprintf(stderr, "rawpa %llx:", (unsigned long long)pas[k]);
            if (pas[k] + 32 <= e->memsz)
                for (int j = 0; j < 8; j++)
                    fprintf(stderr, " %llx",
                            (unsigned long long)rd_u64(e, pas[k] + j * 8));
            fprintf(stderr, "\n");
        }
    }
    uint64_t spv = e->sp[e->el & 3];
    fprintf(stderr, "stack @%llx:\n", (unsigned long long)spv);
    for (int i = 0; i < 24; i++) {
        uint64_t a = spv + (uint64_t)i * 8, pa, val = 0;
        if (va2pa(e, a, &pa) == 0 && pa + 8 <= e->memsz)
            val = rd_u64(e, pa);
        fprintf(stderr, "  sp+%02x va=%llx val=%llx\n", i * 8,
                (unsigned long long)a, (unsigned long long)val);
    }
    {
        uint64_t fp = e->x[29], n = 0;
        fprintf(stderr, "fp-chain from x29=%llx:\n",
                (unsigned long long)fp);
        while (fp && n++ < 16) {
            uint64_t pa, nfp = 0, lr = 0;
            int ok = va2pa(e, fp, &pa) == 0 && pa + 16 <= e->memsz;
            if (ok) {
                nfp = rd_u64(e, pa);
                lr = rd_u64(e, pa + 8);
            }
            fprintf(stderr, "  [%d] fp=%llx ret=%llx\n", (int)n - 1,
                    (unsigned long long)fp, (unsigned long long)lr);
            fp = nfp;
        }
    }
    /* 用当前解释器语义（TCR 自适应）dump 已知关键 VA */
    uint64_t vas[] = { e->pc, 0xffffff8000000000ull + 0x40000000ull,
                       0xffffffc008000000ull };
    for (unsigned k = 0; k < sizeof(vas) / sizeof(vas[0]); k++) {
        uint64_t d[4];
        int rc = armemu_dbg_walk_dump(e, vas[k], d);
        fprintf(stderr, "curwalk va=%llx rc=%d desc=%llx/%llx/%llx/%llx\n",
                (unsigned long long)vas[k], rc,
                (unsigned long long)d[0], (unsigned long long)d[1],
                (unsigned long long)d[2], (unsigned long long)d[3]);
    }
    /* DFS 找 DTB 的物理页 VA 映射 */
    uint64_t t1sz = (tcr >> 16) & 0x3f;
    uint64_t vb = 64 - t1sz;
    int ntop = (vb <= 39 && t1sz) ? 1 : 0;   /* 自顶向下首级：39→shift30 */
    fprintf(stderr, "tg0=%llu tg1=%llu va_bits1=%llu ntop=%d\n",
            (unsigned long long)((tcr >> 14) & 3),
            (unsigned long long)((tcr >> 30) & 3),
            (unsigned long long)vb, ntop);
    g_target_pa = DTB_PA_HINT;
    g_root = root;
    fprintf(stderr, "DFS from root for target pa=%llx:\n",
            (unsigned long long)g_target_pa);
    g_paths = 0;
    dfs(root, ntop, 0);
    if (!g_paths) fprintf(stderr, "  (no path found)\n");
    fflush(stderr);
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
    emu64_set_mem_hook(e, memhook, e);
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, entry, 200000000ull);
    fprintf(stderr, "[run rc=%d err=%d pc=%llx halted=%d]\n", rc,
            emu64_last_error(e), (unsigned long long)emu64_pc(e), e->halted);
    if (!g_dumped) {
        g_stuck_hits = 1;
        dump_state();
    }
    return 0;
}
