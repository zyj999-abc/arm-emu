/* diag_r42f.c — r42 探针 v6：/init 启动后（第 12 次 ERET-EL0 起）对 EL0 PC
 * 采样直方图（限容 top 输出），定位 init 静默挂死的用户态循环 PC。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r42f tools/diag_r42f.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static armemu_machine *M;
static int prev_el = 1, n_eret;
static int sampling, sampled;
static uint64_t cnt[1024];
static uint64_t key[1024];
static int nkey;
static long long budget;

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    int el = e->el & 3;
    if (prev_el == 0 && el == 1) n_eret++;
    prev_el = el;
    if (!sampling && n_eret >= 15 && el == 0) { sampling = 1; budget = -600000000LL; }
    if (sampling && el == 0) {
        if (budget > 0) { sampling = 0; return; }
        budget++;
        int j = (int)(((e->pc >> 4) * 2654435761u) & 1023);
        if (key[j] == e->pc) { cnt[j]++; }
        else {
            /* 线性探查替换最简单：直接找 */
            int found = 0;
            for (int i = 0; i < nkey && i < 1024; i++)
                if (key[i] == e->pc) { cnt[i]++; found = 1; break; }
            if (!found && nkey < 1024) { key[nkey] = e->pc; cnt[nkey] = 1; nkey++; }
        }
    }
    if (sampling && el == 1) {
        /* 回内核：输出直方图（按次数排序 top16）后停止采样 */
        if (nkey) {
            for (int r = 0; r < 16; r++) {
                int best = -1; long long bv = -1;
                for (int i = 0; i < nkey; i++)
                    if (cnt[i] > bv) { bv = cnt[i]; best = i; }
                if (best < 0 || cnt[best] <= 0) break;
                printf("[top] pc=%llx n=%lld\n", (unsigned long long)key[best],
                       (long long)cnt[best]);
                cnt[best] = 0;
            }
        }
        sampling = 0;
    }
}

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

static void dump_hist(void) {
    long long sum = 0;
    for (int i = 0; i < nkey; i++) sum += (long long)cnt[i];
    fprintf(stderr, "[dump] nkey=%d sum=%lld sampling=%d\n", nkey, sum, sampling);
    for (int r = 0; r < 16; r++) {
        int best = -1; long long bv = -1;
        for (int i = 0; i < nkey; i++)
            if (cnt[i] > bv) { bv = cnt[i]; best = i; }
        if (best < 0 || cnt[best] <= 0) break;
        printf("[top] pc=%llx n=%lld\n", (unsigned long long)key[best],
               (long long)cnt[best]);
        cnt[best] = 0;
    }
}

int main(int argc, char **argv) {
    unsigned long long b = argc > 1 ? strtoull(argv[1], 0, 0) : 4000000000ull;
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    f = fopen("build/rootfs.cpio.gz", "rb"); fseek(f, 0, SEEK_END); long isz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *ird = malloc(isz); if (fread(ird, 1, isz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, out_cb, NULL);
    M = armemu_machine_default(e);
    emu64_set_step_hook(e, hook, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, b);
    printf("\n[rc=%d err=%d pc=%llx nkey=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, nkey);
    printf("[insn@4025f0]=%08x\n",
           *(uint32_t *)(e->mem + 0x4025f0));
    dump_hist();
    emu64_free(e);
    return 0;
}
