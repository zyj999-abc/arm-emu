/* diag_hist26.c — r26：boot-r26（300 亿预算）rc=1 err=0 停点
 * 0xffff800008c8c240 = __delay（bl __delay_cycles 读计数器循环），比 r25c
 * 停点仅前进 208 字节，PCI quirks 区推进极慢。判定是否有低效空转热点：
 * 全局 4K 页粒度 PC 直方图，结束时打印 top-32。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_hist26 tools/diag_hist26.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define NPAGE 65536
static unsigned long long pages[NPAGE];
static unsigned long long pagekey[NPAGE];

static void hook(void *user) {
    emu64 *e = user;
    unsigned long long key = e->pc >> 12;
    unsigned h = (unsigned)((key * 2654435761u) & (NPAGE - 1));
    for (int probe = 0; probe < 8; probe++) {
        unsigned i = (h + probe * 1021) & (NPAGE - 1);
        if (pages[i] == 0) { pagekey[i] = key; break; }
        if (pagekey[i] == key) { pages[i]++; return; }
    }
    pages[h]++;
}

int main(int argc, char **argv) {
    unsigned long long budget = 5000000000ull;
    if (argc > 1) budget = strtoull(argv[1], 0, 0);
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, NULL, NULL);
    unsigned long long total_before = 0;
    (void)total_before;
    unsigned long long entry;
    if (armemu_boot_setup(e, img, sz, dtb, dsz, &entry) != 0) { printf("setup fail\n"); return 1; }
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, entry, budget);
    printf("[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    /* top-32 热点页 */
    for (int top = 0; top < 32; top++) {
        unsigned long long best = 0; int bi = -1;
        for (int i = 0; i < NPAGE; i++)
            if (pages[i] > best) { best = pages[i]; bi = i; }
        if (bi < 0 || best == 0) break;
        printf("hot %2d: %016llx+%03x %llu\n", top,
               0xffff800008000000ull + (pagekey[bi] << 12), 0, best);
        pages[bi] = 0;
    }
    return 0;
}
