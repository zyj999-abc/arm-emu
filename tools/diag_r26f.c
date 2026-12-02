/* diag_r26f.c — r26：带 initrd 的 boot 在 vgaarb 后 err=1 pc=0 停机（printk
 * "[0.771484" 打印中途死）。抓停机前 64 条 PC 环形缓冲 + 寄存器现场，定位
 * 野跳转（BLR 0/RET 0）来源。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r26f tools/diag_r26f.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define RING 64
static uint64_t ring[RING];
static unsigned ri;

static void hook(void *user) {
    emu64 *e = user;
    ring[ri++ % RING] = e->pc;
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
    printf("[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    printf("x0=%llx x1=%llx x29=%llx sp=%llx lr=%llx\n",
           (unsigned long long)e->x[0], (unsigned long long)e->x[1],
           (unsigned long long)e->x[29], (unsigned long long)e->sp[e->el & 3],
           (unsigned long long)e->x[30]);
    printf("== last pcs:\n");
    for (unsigned k = 0; k < RING; k++) {
        uint64_t pc = ring[(ri + k) % RING];
        if (pc) printf("  %llx\n", (unsigned long long)pc);
    }
    return 0;
}
