/* diag_w36_sample.c — 波36：Android 长跑归因采样器
 *
 * 用途：以 Android boot 镜像组合跑一段预算，按 step_hook 周期采样 PC/EL，
 * 统计 MMU 遍历/访存计数（需 -DARMEMU_MMU_STATS 编译本文件与 core），
 * 输出：吞吐、walk/read/write 计数、EL 占比、PC 直方图 TopN（可符号化）、
 * 里程碑时间线。用于定位「9e9 cycles 只有 ~3M insn/s」的热点构成。
 *
 * 编译（core 源码直编，避免 lib 未重编误差）：
 *   clang -std=c11 -O1 -g -w -DARMEMU_MMU_STATS \
 *     -DARMEMU_PHYS_BASE=0x40000000 -DARMEMU_DRAM_MB=1024 -Icore \
 *     -o build/diag_w36_sample tools/diag_w36_sample.c \
 *     core/arm64.c core/machine.c core/boot.c core/virtio.c core/virtio_net.c -lm
 *
 * 用法：
 *   build/diag_w36_sample <boot> <vendor_boot> <init_boot> <disk> <disk2> \
 *                         <max_insns> <jit> <tag> [system.map]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

#include "arm64.h"
#include "arm64_internal.h"
#include "machine.h"

#define HBINS (1u << 20)
struct hbin {
    uint64_t key;              /* pc>>4 */
    uint32_t c[4];             /* 各 EL 采样数 */
    uint32_t used;
};
static struct hbin *HB;
static emu64 *E;
static uint64_t g_sample_every = 4096;
static uint64_t g_hook_calls;
static uint64_t g_samples;
static uint64_t g_el_trans;
static uint8_t g_last_el = 0xFF;

#define TL_MAX 4096
static struct { uint64_t cyc, pc; uint8_t el; } TL[TL_MAX];
static int TL_N;

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void (*g_prev_hook)(void *);
static void *g_prev_user;
static void hook(void *user) {
    (void)user;
    if (g_prev_hook) g_prev_hook(g_prev_user);   /* 链回 machine_step，保持设备语义 */
    g_hook_calls++;
    uint8_t el = E->el & 3;
    if (g_last_el != 0xFF && el != g_last_el) g_el_trans++;
    g_last_el = el;
    if ((g_hook_calls % g_sample_every) != 0) return;
    uint64_t pc = E->pc;
    uint64_t key = pc >> 4;
    uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 44) & (HBINS - 1);
    for (;;) {
        if (!HB[h].used) {
            HB[h].used = 1; HB[h].key = key; HB[h].c[0]=HB[h].c[1]=HB[h].c[2]=HB[h].c[3]=0;
            break;
        }
        if (HB[h].key == key) break;
        h = (h + 1) & (HBINS - 1);
    }
    HB[h].c[el]++;
    g_samples++;
    uint64_t cyc = E->cycles;
    if (TL_N < TL_MAX && (TL_N == 0 || cyc - TL[TL_N - 1].cyc >= (1u << 23))) {
        TL[TL_N].cyc = cyc; TL[TL_N].pc = pc; TL[TL_N].el = el; TL_N++;
    }
}

static const char *SYM_NAME;
static uint64_t *SYM_ADDR;
static char **SYM_TXT;
static int SYM_N;

static int load_map(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int cap = 4096;
    SYM_ADDR = malloc(sizeof(uint64_t) * cap);
    SYM_TXT = malloc(sizeof(char *) * cap);
    char line[512];
    while (fgets(line, sizeof line, f)) {
        unsigned long long a; char t, nm[256];
        if (sscanf(line, "%llx %c %255s", &a, &t, nm) != 3) continue;
        if (SYM_N == cap) {
            cap *= 2;
            SYM_ADDR = realloc(SYM_ADDR, sizeof(uint64_t) * cap);
            SYM_TXT = realloc(SYM_TXT, sizeof(char *) * cap);
        }
        SYM_ADDR[SYM_N] = a;
        SYM_TXT[SYM_N] = strdup(nm);
        SYM_N++;
    }
    fclose(f);
    return 0;
}
static const char *sym_lookup(uint64_t pc) {
    int lo = 0, hi = SYM_N - 1, ans = -1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        if (SYM_ADDR[mid] <= pc) { ans = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    if (ans < 0) return "";
    static char buf[320];
    snprintf(buf, sizeof buf, "%s+%#llx", SYM_TXT[ans],
             (unsigned long long)(pc - SYM_ADDR[ans]));
    return buf;
}

static uint8_t *readf(const char *p, size_t *sz) {
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(n ? n : 1);
    if (fread(b, 1, n, f) != (size_t)n) exit(2);
    fclose(f);
    *sz = (size_t)n;
    return b;
}

static char g_ser[1 << 16];
static size_t g_serlen;
static void uart_out(const char *s, void *u) {
    (void)u;
    size_t n = strlen(s);
    if (g_serlen + n < sizeof g_ser) {
        memcpy(g_ser + g_serlen, s, n);
        g_serlen += n; g_ser[g_serlen] = 0;
    }
}

int main(int argc, char **argv) {
    if (argc < 8) {
        fprintf(stderr, "usage: %s boot vb ib disk disk2 max jit tag [map]\n", argv[0]);
        return 2;
    }
    size_t bs, vs, is, ds = 0;
    uint8_t *boot = readf(argv[1], &bs);
    uint8_t *vb = readf(argv[2], &vs);
    uint8_t *ib = readf(argv[3], &is);
    uint64_t max = strtoull(argv[6], NULL, 0);
    int jit = atoi(argv[7]);
    if (argc > 9 && load_map(argv[9]) != 0) fprintf(stderr, "[map] 打开失败 %s\n", argv[9]);
    const char *sev = getenv("SAMPLE_EVERY");
    if (sev) g_sample_every = strtoull(sev, NULL, 0);

    const uint64_t memsz = 0x40000000ull + (1ull << 30) + (64ull << 20);
    E = emu64_new(memsz);
    HB = calloc(HBINS, sizeof(struct hbin));
    armemu_machine *m = armemu_machine_default(E);
    if (argv[4][0] && armemu_machine_blk_attach(m, argv[4]) != 0) { fprintf(stderr, "blk fail\n"); return 2; }
    if (argv[5][0] && armemu_machine_blk2_attach(m, argv[5]) != 0) { fprintf(stderr, "blk2 fail\n"); return 2; }
    uint64_t entry;
    if (armemu_boot_android_setup(E, boot, bs, vb, vs, ib, is, NULL, 0, &entry) != 0) {
        fprintf(stderr, "setup fail\n"); return 2;
    }
    emu64_on_output(E, uart_out, NULL);
    g_prev_hook = E->step_hook; g_prev_user = E->step_hook_user;
    emu64_set_step_hook(E, hook, E);
    emu64_set_jit(E, jit);
    double t0 = now_s();
    int rc = emu64_run(E, entry, max);
    double wall = now_s() - t0;
    uint64_t cyc = emu64_cycles(E);
    uint64_t lk=0, hit=0, tr=0, wl=0, fw=0, dw=0, wm=0, wf=0, rd=0, wr=0;
    uint64_t jf = armemu_jit_flushes(E);
    uint64_t th=0, tm=0, tep=0; uint32_t tp=0;
    armemu_jit_stats(E, &lk, &hit, &tr);
    armemu_tlb_stats(E, &th, &tm, &tep, &tp);
    armemu_mmu_stats(E, &wl, &fw, &dw, &wm, &wf, &rd, &wr);
    printf("[summary] rc=%d err=%d cycles=%llu wall=%.3f insn_per_s=%.1f jit=%d "
           "lookups=%llu hits=%llu trans=%llu flushes=%llu\n",
           rc, emu64_last_error(E), (unsigned long long)cyc, wall,
           wall ? cyc / wall : 0.0, jit,
           (unsigned long long)lk, (unsigned long long)hit, (unsigned long long)tr,
           (unsigned long long)jf);
    printf("[tlb] hits=%llu misses=%llu epoch=%llu pt_pages=%u\n",
           (unsigned long long)th, (unsigned long long)tm,
           (unsigned long long)tep, tp);
    printf("[mmu] walks=%llu fetch_walks=%llu data_walks=%llu walk_mem=%llu "
           "faults=%llu reads=%llu writes=%llu\n",
           (unsigned long long)wl, (unsigned long long)fw, (unsigned long long)dw,
           (unsigned long long)wm, (unsigned long long)wf,
           (unsigned long long)rd, (unsigned long long)wr);
    /* EL 占比 + 直方图 TopN */
    uint64_t tot[4] = {0,0,0,0};
    for (uint32_t i = 0; i < HBINS; i++)
        if (HB[i].used)
            for (int k = 0; k < 4; k++) tot[k] += HB[i].c[k];
    printf("[el] samples=%llu EL0=%llu EL1=%llu EL2=%llu EL3=%llu transitions=%llu "
           "hook_calls=%llu sample_every=%llu\n",
           (unsigned long long)g_samples, (unsigned long long)tot[0],
           (unsigned long long)tot[1], (unsigned long long)tot[2],
           (unsigned long long)tot[3], (unsigned long long)g_el_trans,
           (unsigned long long)g_hook_calls, (unsigned long long)g_sample_every);
    /* 选择 Top 40：简单插入排序（bins 中 used 数通常远小于 HBINS） */
    uint32_t nu = 0;
    for (uint32_t i = 0; i < HBINS; i++) if (HB[i].used) nu++;
    uint32_t *idx = malloc(sizeof(uint32_t) * (nu ? nu : 1));
    uint32_t k = 0;
    for (uint32_t i = 0; i < HBINS; i++) if (HB[i].used) idx[k++] = i;
    for (uint32_t i = 1; i < nu; i++) {
        uint32_t v = idx[i]; int64_t j = (int64_t)i - 1;
        uint32_t vs = HB[v].c[0]+HB[v].c[1]+HB[v].c[2]+HB[v].c[3];
        while (j >= 0) {
            uint32_t js = HB[idx[j]].c[0]+HB[idx[j]].c[1]+HB[idx[j]].c[2]+HB[idx[j]].c[3];
            if (js >= vs) break;
            idx[j+1] = idx[j]; j--;
        }
        idx[j+1] = v;
    }
    printf("[hist] bins=%u top:\n", nu);
    for (uint32_t i = 0; i < nu && i < 40; i++) {
        struct hbin *b = &HB[idx[i]];   /* 插入排序后为降序 */
        uint64_t pc = b->key << 4;
        uint32_t s = b->c[0]+b->c[1]+b->c[2]+b->c[3];
        printf("  %8.2f%% n=%u pc=%#llx el0=%u el1=%u el2=%u el3=%u %s\n",
               100.0 * s / (g_samples ? g_samples : 1), s,
               (unsigned long long)pc, b->c[0], b->c[1], b->c[2], b->c[3],
               SYM_N ? sym_lookup(pc) : "");
    }
    printf("[timeline] every 8M cycles:\n");
    for (int i = 0; i < TL_N; i++)
        printf("  cyc=%llu pc=%#llx el=%u %s\n",
               (unsigned long long)TL[i].cyc, (unsigned long long)TL[i].pc,
               TL[i].el, SYM_N ? sym_lookup(TL[i].pc) : "");
    {
        uint64_t v;
        const char *names[] = {"blk.reads","blk.writes","blk.flush",
                              "blk.errors","blk.bytes", NULL};
        printf("[dev] ");
        for (int i = 0; names[i]; i++) {
            if (armemu_machine_dbg(m, names[i], &v) == 0)
                printf("%s=%llu ", names[i], (unsigned long long)v);
        }
        printf("\n");
    }
    printf("[serial-tail]\n%s\n", g_ser);
    emu64_free(E);
    return 0;
}
