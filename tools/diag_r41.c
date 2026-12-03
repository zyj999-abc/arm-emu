/* diag_r41.c — r41 探针：far=0x5f04f8 的 fsc=0x2F 写权限中止重试环。
 * WnR 修复后 busybox 推进到 pc=404f00（__libc_start_main 之后），但写
 * 0x5f04f8（.data 页，先读映射 RO 零页后写）陷入权限中止重试环——盯
 * 每次重试的内核 PC 轨迹窗口与该 VA 的叶子 PTE 值变化。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r41 tools/diag_r41.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

#define TGT_VA 0x5f04f8ull
#define MAXW 3

static emu64 *E;
static armemu_machine *M;
static int prev_el = 1;
static int win, cap, n_pc;
static uint64_t pcs[2000];
static int n_leaf;
static int n_2f;

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    int el = e->el & 3;
    if (prev_el == 0 && el == 1) {
        unsigned ec = (e->esr_el1 >> 26) & 0x3f;
        if (ec == 0x24 && e->far_el1 == TGT_VA && win < MAXW) {
            win++; cap = 1; n_pc = 0;
            uint64_t desc[4] = {0};
            int got = armemu_dbg_walk_dump(e, TGT_VA, desc);
            uint64_t leaf = got ? desc[3] : 0;
            n_leaf++;
            printf("[2f %d] esr=%llx leaf=%llx (bit6=%llx bit7=%llx pfn=%llx "
                   "special=%llx) sp0=%llx\n",
                   n_leaf, (unsigned long long)e->esr_el1,
                   (unsigned long long)leaf,
                   (unsigned long long)((leaf >> 6) & 1),
                   (unsigned long long)((leaf >> 7) & 1),
                   (unsigned long long)(leaf >> 12),
                   (unsigned long long)((leaf >> 56) & 1),
                   (unsigned long long)e->sp[0]);
        }
    }
    if (cap && el == 1) {
        if (n_pc < 2000) pcs[n_pc++] = e->pc;
    }
    if (cap && el == 0) {
        cap = 0;
        printf("  [trace n=%d]", n_pc);
        for (int i = 0; i < n_pc; i++) {
            if (!(i & 7)) printf("\n   ");
            printf(" %llx", (unsigned long long)pcs[i]);
        }
        printf("\n");
    }
    prev_el = el;
}

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

int main(int argc, char **argv) {
    unsigned long long budget = argc > 1 ? strtoull(argv[1], 0, 0) : 3000000000ull;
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
    E = e;
    M = armemu_machine_default(e);
    emu64_set_step_hook(e, hook, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    (void)n_2f;
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx windows=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, win);
    emu64_free(e);
    return 0;
}
