/* diag_w20_sym.c — 波20：Android linker 符号名字节污染取证
 *
 * 用法: ./build/diag_w20_sym <boot> <vendor_boot> <init_boot> <disk> [max]
 * env:
 *   W20_STOP=1       串口出现 "cannot locate symbol" 即停机（默认开）
 *   W20_RANGES=hex   逗号分隔的 pa:sz 监视段；命中写访问时打印 PC 环与旧字节
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "arm64.h"
#include "arm64_internal.h"
#include "machine.h"

#define RING 4096
static uint64_t g_ring[RING];
static unsigned g_rn;
static void (*g_prev)(void *);
static void *g_prev_user;

static emu64 *E;
static int g_stopped;

struct range { uint64_t pa, sz; } g_ranges[16];
int g_nranges;

static const char *g_pats[] = {
    "_ZN7android4base17G",
    "setexeccon",
    "_ZNSt3__19to_stringEi",
    "cannot locate symbol",
};

static void step_hook(void *user) {
    emu64 *e = user;
    if (g_prev) g_prev(g_prev_user);
    g_ring[g_rn % RING] = e->pc;
    g_rn++;
}

static int g_trace_rw;
static int g_cross;
static int g_hist;
struct hslot { uint64_t pc, va, pa, val; int bytes, wr; uint32_t n; uint8_t dat[16]; } g_hist_tab[512];
static int g_hist_n;
static void hist_add(uint64_t pc, uint64_t va, uint64_t pa, int bytes,
                     uint64_t val, int wr) {
    for (int i = 0; i < g_hist_n; i++)
        if (g_hist_tab[i].pc == pc) {
            g_hist_tab[i].n++; g_hist_tab[i].va = va; g_hist_tab[i].pa = pa;
            g_hist_tab[i].bytes = bytes; g_hist_tab[i].val = val; g_hist_tab[i].wr = wr;
            for (int k = 0; k < 16 && k < bytes; k++) g_hist_tab[i].dat[k] = E->mem[pa + k];
            return;
        }
    if (g_hist_n < 512) {
        g_hist_tab[g_hist_n].pc = pc; g_hist_tab[g_hist_n].va = va;
        g_hist_tab[g_hist_n].pa = pa; g_hist_tab[g_hist_n].bytes = bytes;
        g_hist_tab[g_hist_n].val = val; g_hist_tab[g_hist_n].wr = wr;
        for (int k = 0; k < 16 && k < bytes; k++) g_hist_tab[g_hist_n].dat[k] = E->mem[pa + k];
        g_hist_tab[g_hist_n].n = 1; g_hist_n++;
    }
}
static void hist_dump(void) {
    for (int i = 0; i < g_hist_n; i++) {
        for (int j = i + 1; j < g_hist_n; j++)
            if (g_hist_tab[j].n > g_hist_tab[i].n) {
                struct hslot t = g_hist_tab[i]; g_hist_tab[i] = g_hist_tab[j]; g_hist_tab[j] = t;
            }
    }
    int n = g_hist_n < 32 ? g_hist_n : 32;
    fprintf(stderr, "[hist] distinct=%d top:\n", g_hist_n);
    for (int i = 0; i < n; i++) {
        fprintf(stderr, "[hist] pc=%llx n=%u %s va=%llx pa=%llx sz=%d val=%llx\n",
                (unsigned long long)g_hist_tab[i].pc, g_hist_tab[i].n,
                g_hist_tab[i].wr ? "W" : "R",
                (unsigned long long)g_hist_tab[i].va,
                (unsigned long long)g_hist_tab[i].pa,
                g_hist_tab[i].bytes, (unsigned long long)g_hist_tab[i].val);
        fprintf(stderr, "      dat:");
        for (int k = 0; k < g_hist_tab[i].bytes && k < 16; k++)
            fprintf(stderr, "%02x", g_hist_tab[i].dat[k]);
        fprintf(stderr, "\n");
    }
}
static void memhook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    (void)user; (void)va; (void)walked;
    if (g_cross) {
        uint64_t off = pa & 0xfffull;
        int crossing = (off + bytes > 0x1000);
        int user_low = ((E->el & 3) == 0) && va < 0x800000000000ull;
        int hit = 0;
        if (!is_write && user_low) {
            uint8_t b[16];
            int n = bytes < 16 ? bytes : 16;
            for (int j = 0; j < n; j++) b[j] = E->mem[pa + j];
            for (int j = 0; j + 18 <= n; j++)
                if (!memcmp(b + j, "_ZN7android4base17", 18)) { hit = 1; break; }
            for (int j = 0; j + 6 <= n; j++)
                if (!memcmp(b + j, "Executabl", 9)) { hit = 1; break; }
        }
        if (hit) {
            static int nc;
            if (nc++ < 80)
                fprintf(stderr, "[w20-sym %d] R pc=%llx el=%u va=%llx pa=%llx "
                        "sz=%d cross=%d data=", nc, (unsigned long long)E->pc,
                        (unsigned)(E->el & 3), (unsigned long long)va,
                        (unsigned long long)pa, bytes, crossing);
            if (nc <= 80) {
                for (int j = 0; j < bytes && j < 32; j++)
                    fprintf(stderr, "%02x", E->mem[pa + j]);
                fprintf(stderr, "\n");
            }
        }
        int near = user_low && va >= 0x55555556a000ull && va < 0x55555556d000ull;
        if (user_low && crossing) hist_add(E->pc, va, pa, bytes, val, is_write);
        if (near) {
            static int nn;
            if (nn++ < 200)
                fprintf(stderr, "[w20-x %d] %s pc=%llx el=%u va=%llx pa=%llx "
                        "sz=%d val=%llx walked=%d cross=%d\n", nn,
                        is_write ? "W" : "R", (unsigned long long)E->pc,
                        (unsigned)(E->el & 3), (unsigned long long)va,
                        (unsigned long long)pa, bytes,
                        (unsigned long long)val, walked, crossing);
        }
    }
    if (!is_write && !g_trace_rw) return;
    for (int i = 0; i < g_nranges; i++) {
        uint64_t lo = g_ranges[i].pa, hi = lo + g_ranges[i].sz;
        if (pa + bytes < lo || pa >= hi) continue;
            static int n;
            if ((is_write || g_trace_rw) && n++ < 80) {
            fprintf(stderr, "[w20-w %d] pc=%llx el=%u va=%llx pa=%llx sz=%d "
                    "val=%016llx\n", n, (unsigned long long)E->pc,
                    (unsigned)(E->el & 3), (unsigned long long)va,
                    (unsigned long long)pa, bytes, (unsigned long long)val);
            fprintf(stderr, "    old:");
            for (int j = 0; j < bytes && j < 16; j++)
                fprintf(stderr, " %02x", E->mem[pa + j]);
            fprintf(stderr, "  new:");
            for (int j = 0; j < bytes && j < 16; j++)
                fprintf(stderr, " %02x", (unsigned)((val >> (8 * j)) & 0xff));
            fprintf(stderr, "\n");
            unsigned nn = g_rn < 24 ? g_rn : 24;
            unsigned st = (g_rn - nn) % RING;
            for (unsigned k = 0; k < nn; k++)
                fprintf(stderr, "    ring %llx\n",
                        (unsigned long long)g_ring[(st + k) % RING]);
        }
        break;
    }
}

static void out_cb(const char *text, void *user) {
    (void)user;
    static char buf[65536];
    static size_t len;
    size_t n = strlen(text);
    if (len + n < sizeof(buf) - 1) {
        memcpy(buf + len, text, n);
        len += n;
        buf[len] = 0;
    }
    if (!g_stopped && strstr(buf, "cannot locate symbol")) {
        g_stopped = 1;
        E->halted = 1;
        fprintf(stderr, "[w20-stop] hit marker, cycles=%llu pc=%llx\n",
                (unsigned long long)E->cycles, (unsigned long long)E->pc);
    }
}

static uint8_t *readf(const char *p, size_t *sz) {
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f);
    uint8_t *b = malloc(n);
    if (fread(b, 1, n, f) != (size_t)n) exit(2);
    fclose(f);
    *sz = n;
    return b;
}

static uint64_t rd64(emu64 *e, uint64_t pa) {
    if ((pa & 7) || pa + 8 > e->memsz) return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
    return v;
}

static uint64_t g_targets[32]; static int g_ntarget;
static int g_paths;
static const int g_shifts[4] = {39, 30, 21, 12};
static void dfs(uint64_t table, int n, uint64_t va_prefix) {
    if (g_paths >= 32) return;
    for (int i = 0; i < 512; i++) {
        uint64_t desc = rd64(E, table + (size_t)i * 8);
        if (!(desc & 1)) continue;
        uint64_t nv = va_prefix | ((uint64_t)i << g_shifts[n]);
        if (!(desc & 2)) {
            int bbits = g_shifts[n];
            uint64_t base = desc & 0x0000FFFFFFFFF000ull &
                            (0x0000FFFFFFFFFFFFull & (~0ull << bbits));
            for (int t = 0; t < g_ntarget; t++)
                if (g_targets[t] >= base &&
                    g_targets[t] < base + (1ull << bbits)) {
                    printf("  [dfs] block n=%d va=%llx target=%llx\n", n,
                           (unsigned long long)nv, (unsigned long long)g_targets[t]);
                    g_paths++;
                }
            continue;
        }
        if (n < 3) dfs(desc & 0x0000FFFFFFFFF000ull, n + 1, nv);
        else {
            uint64_t base = desc & 0x0000FFFFFFFFF000ull;
            for (int t = 0; t < g_ntarget; t++)
                if (g_targets[t] >= base && g_targets[t] < base + 0x1000) {
                    printf("  [dfs] page n=3 va=%llx target=%llx\n",
                           (unsigned long long)nv, (unsigned long long)g_targets[t]);
                    g_paths++;
                }
        }
    }
}

static void dfs_root(int top) {
    uint64_t tcr = E->tcr_el1;
    uint64_t root = E->ttbr0_el1 & 0xFFFFFFFFF000ull;
    g_paths = 0;
    dfs(root, top, 0);
}

static void scan(void) {
    const uint8_t *m = E->mem;
    size_t sz = E->memsz;
    for (unsigned p = 0; p < sizeof(g_pats) / sizeof(g_pats[0]); p++) {
        const char *pat = g_pats[p];
        size_t pl = strlen(pat);
        int hits = 0;
        printf("[scan pat=%s]\n", pat);
        for (size_t i = 0; i + pl <= sz; i++) {
            if (memcmp(m + i, pat, pl) != 0) continue;
            if (hits++ >= 16) break;
            printf("  hit pa=%zx:", i);
            for (int j = -16; j < 96; j++) {
                uint8_t c = (i + j < sz) ? m[i + j] : 0;
                if (j >= 0) printf("%02x ", c);
            }
            printf("\n           ");
            for (int j = -16; j < 96; j++) {
                if (j < 0) continue;
                uint8_t c = (i + j < sz) ? m[i + j] : 0;
                putchar((c >= 0x20 && c < 0x7f) ? c : '.');
            }
            printf("\n");
            if (g_ntarget < 32) g_targets[g_ntarget++] = i;
        }
        printf("  total=%d\n", hits);
    }
    /* 用 TTBR0 根找命中 PA 的 user VA */
    uint64_t tcr = E->tcr_el1, t0sz = tcr & 0x3f;
    uint64_t root = E->ttbr0_el1 & 0xFFFFFFFFF000ull;
    printf("[mmu] el=%u sctlr=%llx tcr=%llx t0sz=%llu ttbr0=%llx root=%llx "
           "targets=%d\n", (unsigned)(E->el & 3),
           (unsigned long long)E->sctlr_el1, (unsigned long long)tcr,
           (unsigned long long)t0sz, (unsigned long long)E->ttbr0_el1,
           (unsigned long long)root, g_ntarget);
    if (root && t0sz) {
        int va_bits = 64 - (int)t0sz;
        printf("[dfs] try top=0\n");
        dfs_root(0);
        printf("[dfs] paths(top0)=%d\n", g_paths);
        printf("[dfs] try top=1\n");
        dfs_root(1);
        printf("[dfs] paths(top1)=%d\n", g_paths);
        (void)va_bits;
    }
    uint64_t dbg_root = E->ttbr0_el1 & 0xFFFFFFFFF000ull;
    fprintf(stderr, "[ptdbg] ttbr0=%llx tcr=%llx sctlr=%llx el=%u\n",
            (unsigned long long)E->ttbr0_el1, (unsigned long long)E->tcr_el1,
            (unsigned long long)E->sctlr_el1, (unsigned)(E->el & 3));
    for (int i = 0; i < 8; i++)
        fprintf(stderr, "[ptdbg] root[%d]=%llx\n", i,
                (unsigned long long)rd64(E, dbg_root + (size_t)i * 8));
    const uint64_t walk_vas[] = {
        0x55555556afedull, 0x55555556b000ull, 0x7ff7fa7080ull,
        0x5555557528ull, 0x7ff7fe9000ull, 0x555555554000ull,
    };
    for (unsigned k = 0; k < sizeof(walk_vas) / sizeof(walk_vas[0]); k++) {
        uint64_t d[4];
        int rc = armemu_dbg_walk_dump(E, walk_vas[k], d);
        fprintf(stderr, "[walk] va=%llx rc=%d desc=%llx/%llx/%llx/%llx\n",
                (unsigned long long)walk_vas[k], rc,
                (unsigned long long)d[0], (unsigned long long)d[1],
                (unsigned long long)d[2], (unsigned long long)d[3]);
    }
    const char *hx = getenv("W20_FINDHEX");
    if (hx) {
        size_t n = strlen(hx) / 2;
        uint8_t pat[64];
        for (size_t i = 0; i < n && i < 64; i++) {
            char b[3] = { hx[i * 2], hx[i * 2 + 1], 0 };
            pat[i] = (uint8_t)strtoul(b, NULL, 16);
        }
        int hits = 0;
        for (size_t i = 0; i + n <= E->memsz; i++) {
            if (memcmp(E->mem + i, pat, n)) continue;
            if (hits++ >= 8) break;
            printf("[hexhit %d] pa=%zx\n", hits, i);
            char fn[256];
            snprintf(fn, sizeof(fn), "build/w20-code-%zx.bin", i);
            FILE *f = fopen(fn, "wb");
            size_t lo = i > 256 ? i - 256 : 0;
            size_t hi = i + 512; if (hi > E->memsz) hi = E->memsz;
            fwrite(E->mem + lo, 1, hi - lo, f); fclose(f);
            printf("[hexhit] wrote %s (pa %zx..%zx)\n", fn,
                   (unsigned long long)lo, (unsigned long long)hi);
        }
    }
    const char *dp = getenv("W20_DUMP");
    if (dp) {
        char *tmp = strdup(dp), *colon = strchr(tmp, ':');
        if (colon) {
            *colon = 0;
            uint64_t pa = strtoull(tmp, NULL, 16);
            uint64_t len = strtoull(colon + 1, NULL, 16);
            char fn[256];
            snprintf(fn, sizeof(fn), "build/w20-dump-%llx.bin", (unsigned long long)pa);
            FILE *f = fopen(fn, "wb");
            if (f) { fwrite(E->mem + pa, 1, len, f); fclose(f);
                     printf("[dump] wrote %s len=%llx\n", fn, (unsigned long long)len); }
        }
        free(tmp);
    }
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: %s boot vendor init disk [max]\n", argv[0]);
        return 2;
    }
    size_t bs, vs, is;
    uint8_t *boot = readf(argv[1], &bs);
    uint8_t *vb = readf(argv[2], &vs);
    uint8_t *ib = readf(argv[3], &is);
    uint64_t max_insns = argc > 5 ? strtoull(argv[5], NULL, 0) : 900000000ull;
    g_trace_rw = getenv("W20_RW") ? atoi(getenv("W20_RW")) : 0;
    g_cross = getenv("W20_CROSS") ? atoi(getenv("W20_CROSS")) : 0;
    g_hist = getenv("W20_HIST") ? atoi(getenv("W20_HIST")) : 0;
    const char *rg = getenv("W20_RANGES");
    if (rg) {
        char *tmp = strdup(rg), *save = NULL;
        for (char *tok = strtok_r(tmp, ",", &save); tok && g_nranges < 16;
             tok = strtok_r(NULL, ",", &save)) {
            char *colon = strchr(tok, ':');
            if (!colon) continue;
            *colon = 0;
            g_ranges[g_nranges].pa = strtoull(tok, NULL, 16);
            g_ranges[g_nranges].sz = strtoull(colon + 1, NULL, 16);
            g_nranges++;
        }
        free(tmp);
    }
    int do_stop = getenv("W20_STOP") ? atoi(getenv("W20_STOP")) : 1;

    const uint64_t memsz = 0x40000000ull + (1ull << 30) + (64ull << 20);
    emu64 *e = emu64_new(memsz);
    E = e;
    armemu_machine *m = armemu_machine_default(e);
    if (armemu_machine_blk_attach(m, argv[4]) != 0) return 2;
    uint64_t entry;
    if (armemu_boot_android_setup(e, boot, bs, vb, vs, ib, is, NULL, 0, &entry) != 0)
        return 1;
    g_prev = e->step_hook;
    g_prev_user = e->step_hook_user;
    emu64_set_step_hook(e, step_hook, e);
    emu64_set_mem_hook(e, memhook, e);
    emu64_on_output(e, do_stop ? out_cb : NULL, NULL);

    int rc = emu64_run(e, entry, max_insns);
    fprintf(stderr, "[w20-run] rc=%d err=%d halted=%d cycles=%llu pc=%llx "
            "ranges=%d\n", rc, emu64_last_error(e), e->halted,
            (unsigned long long)e->cycles, (unsigned long long)emu64_pc(e),
            g_nranges);
    scan();
    if (g_hist) hist_dump();
    return 0;
}
