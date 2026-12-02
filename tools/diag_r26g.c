/* diag_r26g.c — r26：带 initrd 的 boot 在 check_and_switch_context→cpu_switch_mm
 * 的 ret 跳 0（lr=0）。记录 (pc,lr) 大环形缓冲，定位 lr 首次被清 0 的指令。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r26g tools/diag_r26g.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define RING 8192
static uint64_t rpc[RING], rlr[RING];
static unsigned ri;
static unsigned long long total;

static void hook(void *user) {
    emu64 *e = user;
    total++;
    /* 只在 lr==0 且位于内核文本时记录“可疑步”，避免全量存储：
     * 同时维护滚动环以便回看上下文 */
    unsigned i = ri++ % RING;
    rpc[i] = e->pc;
    rlr[i] = e->x[30];
}

int main(void) {
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    f = fopen("build/initramfs.cpio", "rb"); fseek(f, 0, SEEK_END); long isz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *ird = malloc(isz); if (fread(ird, 1, isz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, NULL, NULL);
    unsigned long long entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, entry, 100000000000ull);
    printf("[rc=%d err=%d pc=%llx total=%llu]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc, total);
    /* 回扫：找最后一段 lr==0 的起点（lr 从非 0 变 0 的第一条） */
    unsigned j = (ri - 1) % RING;
    printf("== tail lr values:\n");
    for (unsigned k = 0; k < 200; k++) {
        unsigned idx = (ri + RING - 1 - k) % RING;
        if (rlr[idx] == 0 && rpc[idx] != 0) {
            /* 打 lr==0 的窗口起点 */
            printf("first lr==0 in tail at step -%u: pc=%llx\n", k,
                   (unsigned long long)rpc[idx]);
            for (int m = -6; m <= 6; m++) {
                unsigned idx2 = (idx + RING + m) % RING;
                printf("  [%+d] pc=%llx lr=%llx\n", m,
                       (unsigned long long)rpc[idx2],
                       (unsigned long long)rlr[idx2]);
            }
            break;
        }
    }
    return 0;
}
