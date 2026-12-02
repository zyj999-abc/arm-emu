/* diag_r26c.c — r26：三次长跑（100/300/300 亿@54MHz）均停在 __delay 区域
 * 且控制台零新增输出。抓 __delay 入口（0xffff800008c8c1e8 paciasp）的
 * lr 直方图定位外层轮询调用者 + 全局 4K 页直方图（修正版：直接用 pc 本值）。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r26c tools/diag_r26c.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define NPAGE 65536
#define DELAY_ENTRY 0xffff800008c8c1e8ull
#define UDELAY_ENTRY 0xffff800008c8c2c4ull  /* __const_udelay */
static unsigned long long pages[NPAGE];
static unsigned long long pagekey[NPAGE];
static unsigned long long lrs[64], lrcnt[64];
static unsigned long long ulrs[64], ulrcnt[64];

static void hook(void *user) {
    emu64 *e = user;
    unsigned long long pc = e->pc;
    unsigned long long key = pc >> 12;
    unsigned h = (unsigned)((key * 2654435761u) & (NPAGE - 1));
    for (int probe = 0; probe < 8; probe++) {
        unsigned i = (h + probe * 1021) & (NPAGE - 1);
        if (pages[i] == 0) { pagekey[i] = key; break; }
        if (pagekey[i] == key) { pages[i]++; goto lr; }
    }
    pages[h]++;
lr:
    if (pc == DELAY_ENTRY) {
        unsigned long long lr = e->x[30];
        for (int k = 0; k < 64; k++) {
            if (lrs[k] == lr) { lrcnt[k]++; return; }
            if (lrcnt[k] == 0) { lrs[k] = lr; lrcnt[k] = 1; return; }
        }
    }
    if (pc == UDELAY_ENTRY) {
        unsigned long long lr = e->x[30];
        for (int k = 0; k < 64; k++) {
            if (ulrs[k] == lr) { ulrcnt[k]++; return; }
            if (ulrcnt[k] == 0) { ulrs[k] = lr; ulrcnt[k] = 1; return; }
        }
    }
}

int main(int argc, char **argv) {
    unsigned long long budget = 2000000000ull;
    if (argc > 1) budget = strtoull(argv[1], 0, 0);
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, NULL, NULL);
    unsigned long long entry;
    if (armemu_boot_setup(e, img, sz, dtb, dsz, &entry) != 0) { printf("setup fail\n"); return 1; }
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, entry, budget);
    printf("[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    printf("== __delay entry lr top-8:\n");
    for (int top = 0; top < 8; top++) {
        unsigned long long best = 0; int bi = -1;
        for (int k = 0; k < 64; k++) if (lrcnt[k] > best) { best = lrcnt[k]; bi = k; }
        if (bi < 0 || best == 0) break;
        printf("  lr %016llx %llu\n", lrs[bi], best);
        lrcnt[bi] = 0;
    }
    printf("== const_udelay entry lr top-8:\n");
    for (int top = 0; top < 8; top++) {
        unsigned long long best = 0; int bi = -1;
        for (int k = 0; k < 64; k++) if (ulrcnt[k] > best) { best = ulrcnt[k]; bi = k; }
        if (bi < 0 || best == 0) break;
        printf("  lr %016llx %llu\n", ulrs[bi], best);
        ulrcnt[bi] = 0;
    }
    printf("== page top-16:\n");
    for (int top = 0; top < 16; top++) {
        unsigned long long best = 0; int bi = -1;
        for (int i = 0; i < NPAGE; i++) if (pages[i] > best) { best = pages[i]; bi = i; }
        if (bi < 0 || best == 0) break;
        printf("  page %016llx %llu\n", pagekey[bi] << 12, best);
        pages[bi] = 0;
    }
    return 0;
}
