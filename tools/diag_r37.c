/* diag_r37.c — r37 探针：r36 结论链复核。r37 实测：init 自环写
 * （pc=4677f8，[0x5f84c0]=0x5f84c0）后、callee(46780c) 入口与首条
 * stp 之间值即被清零，且无任何 va=0x5f84c0 的 hook 可见写——清零者
 * 非 dc zva，而是非对齐/更宽写或直写路径。本探针：
 *   1. 盯 PA ∈ [0x41f734b8, 0x41f734d0) 任意宽度写（覆盖 0x5f84c0
 *      未对齐/STP 16B 形态），打印 pc/sp/val；
 *   2. tight 窗口（467808..467848，EL0）逐步 peek + sp。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r37 tools/diag_r37.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

#define LO 0x41f734b8ull
#define HI 0x41f734d0ull
static emu64 *E;
static int w_hits;
#define WMAX 256

static void mem_cb(void *user, unsigned long va, unsigned long pa,
                   int bytes, unsigned long val, int is_write, int walked) {
    (void)user; (void)walked;
    if (is_write && pa + (unsigned long)bytes > LO && pa < HI) {
        if (w_hits++ < WMAX)
            fprintf(stderr, "[ZEROER] va=%llx pa=%llx bytes=%d val=%llx pc=%llx sp=%llx\n",
                    (unsigned long long)va, (unsigned long long)pa, bytes,
                    (unsigned long long)val, (unsigned long long)E->pc,
                    (unsigned long long)E->sp[0]);
    }
}

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    if (e->pc >= 0x467808ull && e->pc <= 0x467848ull && e->el == 0) {
        static int tight;
        if (tight++ < 64) {
            unsigned long long v = 0;
            for (int i = 7; i >= 0; i--) v = (v << 8) | e->mem[0x41f734c0ull + i];
            fprintf(stderr, "[tight pc=%llx sp=%llx] qword=%llx\n",
                    (unsigned long long)e->pc, (unsigned long long)e->sp[0], v);
        }
    }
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
    emu64_set_step_hook(e, hook, e);
    emu64_set_mem_hook(e, mem_cb, NULL);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx w_hits=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, w_hits);
    emu64_free(e);
    return 0;
}
