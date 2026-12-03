/* diag_r39c.c — r39 探针三段：谁该写 [0x5efc70]？
 * 已证（r39b）：该全局全程零写入（仅 2 次读得 0 → stp [x0] far=8 kill）。
 * 本探针：
 *   1. 盯 va∈[0x5ef000,0x5f0000)（.data/.bss TLS 全局页）的每一次 EL0
 *      直接写入（打印 pc）；
 *   2. 首次观测到该页映射后，按 PA 盯整帧任意别名 VA 写入（r37 教训：
 *      别名写不落在同一 va 上）。
 * 限容各 128 条。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r39c tools/diag_r39c.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

static emu64 *E;
static armemu_machine *M;
static int n_va, n_pa;
#define MAX 128
static int pa_known;
static uint64_t pa_page;

static void hook(void *user) {
    armemu_machine_tick((armemu_machine *)user);   /* 设备模型链式推进 */
}

static void mem_cb(void *user, unsigned long va, unsigned long pa,
                   int bytes, unsigned long val, int is_write, int walked) {
    (void)user; (void)walked;
    /* 首次见到 .data TLS 全局页的访问 → 记录其 PA 帧（别名盯防基准） */
    if (!pa_known && (va & ~0xfffull) == 0x5ef000ull) {
        pa_page = pa & ~0xfffull;
        pa_known = 1;
    }
    if (is_write) {
        if ((va & ~0xfffull) == 0x5ef000ull && n_va++ < MAX)
            printf("[vaW] va=%lx b=%d val=%lx pc=%llx\n",
                   va, bytes, val, (unsigned long long)E->pc);
        if (pa_known && (pa & ~0xfffull) == pa_page && n_pa++ < MAX)
            printf("[paW] va=%lx pa=%lx b=%d val=%lx pc=%llx\n",
                   va, pa, bytes, val, (unsigned long long)E->pc);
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
    M = armemu_machine_default(e);
    emu64_set_step_hook(e, hook, M);
    emu64_set_mem_hook(e, mem_cb, NULL);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx vaW=%d paW=%d pa_page=%llx]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, n_va, n_pa,
           (unsigned long long)pa_page);
    emu64_free(e);
    return 0;
}
