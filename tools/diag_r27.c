/* diag_r27.c — r27：验证 SPSR/FPCR/FPSR 修复后的用户态路径。
 * ① 串口输出直打（拿到 Run /init 串口证据）；② step hook 记录最近
 * 32 条 EL0 用户 PC（环形），panic 命中 "Attempted to kill init" 时
 * dump，用于定位 init 的 SIGILL 落点（对照 init.elf addr2line）。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r27 tools/diag_r27.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define PANIC_ENTRY 0xffff800008cb8fe8ull
#define IMG_BASE 0x40000000ull
#define VA_OFF   0xffff800008000000ull

static int hits;
static uint64_t el0_pc[32];
static int el0_idx, el0_fill;

static void dump_ring(void) {
    printf("  最近 %d 条 EL0 用户 PC：\n", el0_fill);
    for (int i = 0; i < el0_fill; i++) {
        int k = (el0_idx - 1 - i + 32) & 31;
        printf("    [%+d] pc=%llx\n", -i, (unsigned long long)el0_pc[k]);
    }
}

static void out_cb(const char *s, void *user) {
    (void)user;
    fputs(s, stdout);
}

static void hook(void *user) {
    emu64 *e = user;
    if ((e->el & 3) == 0) {
        el0_pc[el0_idx] = e->pc;
        el0_idx = (el0_idx + 1) & 31;
        if (el0_fill < 32) el0_fill++;
    }
    if (e->pc != PANIC_ENTRY) return;
    if (hits++ > 5) return;
    printf("\n[panic hit %d] lr=%llx x0=%llx\n", hits,
           (unsigned long long)e->x[30], (unsigned long long)e->x[0]);
    dump_ring();
    fflush(stdout);
}

int main(int argc, char **argv) {
    unsigned long long budget = 30000000000ull;
    if (argc > 1) budget = strtoull(argv[1], 0, 0);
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
    emu64_on_output(e, out_cb, NULL);
    unsigned long long entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    emu64_set_step_hook(e, hook, e);
    setbuf(stdout, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    dump_ring();
    return 0;
}
