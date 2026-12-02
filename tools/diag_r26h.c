/* diag_r26h.c — r26：check_and_switch_context 进入时 lr=0，导致
 * cpu_do_switch_mm 尾调返回 0。在入口沿 x29 帧指针链回溯调用栈，
 * 定位 lr=0 的第一层。同时记录进入时 pc/lr 与上一条 pc。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r26h tools/diag_r26h.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define CS_ENTRY 0xffff80000803c460ull
static uint64_t prev_pc = 0, prev2 = 0;
static int hits;

static void hook(void *user) {
    emu64 *e = user;
    if (e->pc == CS_ENTRY && hits < 3) {
        hits++;
        printf("[check&switch hit %d] lr=%llx x29=%llx (prev pc=%llx %llx)\n",
               hits, (unsigned long long)e->x[30], (unsigned long long)e->x[29],
               (unsigned long long)prev2, (unsigned long long)prev_pc);
        if (e->x[30] == 0) {
            /* 沿帧指针链回溯：fp 链在 x29 */
            uint64_t fp = e->x[29];
            for (int d = 0; d < 12 && fp; d++) {
                uint64_t pa = 0x40000000ull + (fp - 0xffff800008000000ull);
                if (pa + 16 > e->memsz) break;
                uint64_t nfp = 0, nlr = 0, v;
                for (int i = 0; i < 8; i++) v = e->mem[pa + i], nfp |= v << (8 * i);
                for (int i = 0; i < 8; i++) v = e->mem[pa + 8 + i], nlr |= v << (8 * i);
                printf("   frame[%d] fp=%llx lr=%llx\n", d,
                       (unsigned long long)fp, (unsigned long long)nlr);
                if (nfp <= fp) break;
                fp = nfp;
            }
        }
        fflush(stdout);
    }
    prev2 = prev_pc; prev_pc = e->pc;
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
    return 0;
}
