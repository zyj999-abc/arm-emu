/* diag_r42e.c — r42 探针 v5：每次 far=0x5f04f8 的 fsc=0x2F 写中止注入后，
 * 抓内核 EL1 处理全程 PC 轨迹直到返回 EL0（限 4 个窗口），定位
 * wp_page_copy 后新 RW PTE 未写入 42fc5f80 槽位的卡点。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r42e tools/diag_r42e.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

#define TGT_VA 0x5f04f8ull
#define MAXW 4

static armemu_machine *M;
static int prev_el = 1, cap, n_pc, win;
static uint64_t pcs[6000];

static void dump(void) {
    printf("  [el1 trace n=%d]", n_pc);
    for (int i = 0; i < n_pc; i++) {
        if (!(i & 7)) printf("\n   ");
        printf(" %llx", (unsigned long long)pcs[i]);
    }
    printf("\n");
}

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    int el = e->el & 3;
    if (prev_el == 0 && el == 1) {
        unsigned ec = (e->esr_el1 >> 26) & 0x3f;
        if (ec == 0x24 && e->far_el1 == TGT_VA) {
            win++;
            if (win <= MAXW) { cap = 1; n_pc = 0; printf("[2f #%d]\n", win); }
            else cap = 0;
        }
    }
    if (cap && el == 1) {
        if (n_pc < 6000) pcs[n_pc++] = e->pc;
    }
    if (cap && el == 0) {   /* ERET 回用户：本轮结束 */
        cap = 0;
        dump();
        n_pc = 0;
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
    M = armemu_machine_default(e);
    emu64_set_step_hook(e, hook, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx win=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, win);
    emu64_free(e);
    return 0;
}
