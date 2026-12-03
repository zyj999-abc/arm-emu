/* diag_r38f.c — r38 探针第六段：别名 PTE 槽位写入者定位。
 * r38a 实测：anon va=0x32b174b8 的 L3 PTE 槽 = PA 0x437bd8b8，
 * .data va=0x5f84c0 的 L3 PTE 槽 = PA 0x437befc0，两者叶子值同为
 * 0x160000041f73fc3（帧 0x41f73000）。r38d 只见 set_pte 写后一者。
 * 本探针盯两个槽位 PA 的任意宽度写：pc/el/val——锁定「谁把别名帧
 * 写进了 anon va 的 PTE」（fork copy_page_range 是直写 str，不经
 * __set_pte_at.constprop，须 PA 级观测）。限容各 32 条。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r38f tools/diag_r38f.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

#define ANON_PTE 0x437bd8b8ull
#define DATA_PTE 0x437befc0ull
static emu64 *E;
static int na, nd;
#define MAX 32

static void mem_cb(void *user, unsigned long va, unsigned long pa,
                   int bytes, unsigned long val, int is_write, int walked) {
    (void)user; (void)walked;
    if (!is_write) return;
    if (pa == ANON_PTE || (pa > ANON_PTE - 8 && pa < ANON_PTE + 8)) {
        if (na++ < MAX)
            printf("[ANON-PTE pa=%llx va=%llx b=%d val=%llx pc=%llx el=%d off=%llx]\n",
                   (unsigned long long)pa, (unsigned long long)va, bytes,
                   (unsigned long long)val, (unsigned long long)E->pc, E->el,
                   (unsigned long long)(E->pc - 0xffff800008000000ull));
    } else if (pa == DATA_PTE) {
        if (nd++ < MAX)
            printf("[DATA-PTE pa=%llx va=%llx b=%d val=%llx pc=%llx el=%d off=%llx]\n",
                   (unsigned long long)pa, (unsigned long long)va, bytes,
                   (unsigned long long)val, (unsigned long long)E->pc, E->el,
                   (unsigned long long)(E->pc - 0xffff800008000000ull));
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
    emu64_set_mem_hook(e, mem_cb, NULL);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx anon=%d data=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, na, nd);
    emu64_free(e);
    return 0;
}
