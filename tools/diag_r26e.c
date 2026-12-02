/* diag_r26e.c — r26：__const_udelay 全部调用者 = panic（0xffff800008cb8fe8，
 * kernel/panic.c），内核在某处 panic 后进入 panic 的 mdelay 自旋且消息未上屏。
 * 在 panic 入口抓 x0(fmt 字符串)/x1 与 lr，还原 panic 原因。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r26e tools/diag_r26e.c \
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
static void hook(void *user) {
    emu64 *e = user;
    if (e->pc != PANIC_ENTRY) return;
    if (hits++ > 5) return;   /* 只记前 6 次 */
    printf("[panic hit %d] lr=%llx\n", hits, (unsigned long long)e->x[30]);
    uint64_t fmt = e->x[0];
    printf("  x0=%llx x1=%llx x2=%llx\n", (unsigned long long)e->x[0],
           (unsigned long long)e->x[1], (unsigned long long)e->x[2]);
    if (fmt > VA_OFF && fmt < VA_OFF + 0x2000000ull) {
        uint64_t off = IMG_BASE + (fmt - VA_OFF);
        printf("  fmt: ");
        for (int i = 0; i < 120; i++) {
            char c = (char)e->mem[off + i];
            if (c == 0) break;
            putchar(c == '\n' ? ' ' : c);
        }
        printf("\n");
        /* x1 若为字符串指针也打 */
        if (e->x[1] > VA_OFF && e->x[1] < VA_OFF + 0x2000000ull) {
            uint64_t o1 = IMG_BASE + (e->x[1] - VA_OFF);
            printf("  x1s: ");
            for (int i = 0; i < 120; i++) {
                char c = (char)e->mem[o1 + i];
                if (c == 0) break;
                putchar(c == '\n' ? ' ' : c);
            }
            printf("\n");
        }
    }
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
    emu64_on_output(e, NULL, NULL);
    unsigned long long entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, entry, budget);
    printf("[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    return 0;
}
