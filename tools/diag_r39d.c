/* diag_r39d.c — r39 探针四段：kill 后 dump 用户页 0x5ef000（TLS 全局页，
 * PA 实测 0x420da000）与 busybox ELF RW 段文件字节对拍——
 * r39c 已证 [0x5efc70] 全程零写入，但 ELF 镜像初值=0x5f84c0（.data 段映射
 * 载入），故页内容丢失 = 内核 execve 装载（文件页缺页/page cache）问题。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r39d tools/diag_r39d.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

static void hook(void *user) { armemu_machine_tick((armemu_machine *)user); }
static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

static int walk_pa(emu64 *e, uint64_t va, uint64_t *pa_out) {
    uint64_t root = (va >> 48) ? e->ttbr1_el1 : e->ttbr0_el1;
    root &= 0xFFFFFFFFF000ull;
    if (!root) return -1;
    static const int shifts[4] = {39, 30, 21, 12};
    uint64_t table = root, desc = 0;
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t p = table + ((va >> shifts[lvl]) & 0x1FF) * 8;
        if (p + 8 > e->memsz) return -1;
        desc = 0;
        for (int i = 7; i >= 0; i--) desc = (desc << 8) | e->mem[p + i];
        if (!(desc & 1)) return -1;
        if (lvl == 3 || !(desc & 2)) {
            int bb = (lvl == 3 || lvl == 0) ? 12 : shifts[lvl];
            *pa_out = (desc & (~0ull << bb) & 0x0000FFFFFFFFFFFFull) | (va & ((1ull << bb) - 1));
            return 0;
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
    return -1;
}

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
    f = fopen("build/l4/rootfs/usr/bin/busybox", "rb");   /* ELF 原文件对拍基准 */
    fseek(f, 0, SEEK_END); long bsz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *bb = malloc(bsz); if (fread(bb, 1, bsz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, out_cb, NULL);
    armemu_machine *m = armemu_machine_default(e);
    emu64_set_step_hook(e, hook, m);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    uint64_t pa;
    printf("[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e), (unsigned long long)e->pc);
    if (walk_pa(e, 0x5ef000, &pa) != 0) { printf("[walk fail]\n"); return 0; }
    printf("[page 0x5ef000 -> pa=%llx]\n", (unsigned long long)pa);
    /* 对拍：页内 4096B vs 文件偏移 0x1df000（VA-0x5e8d80+0x1d8d80） */
    long foff = 0x1d8d80 + (0x5ef000 - 0x5e8d80);
    int zero = 0, match = 0, diff = 0, first = -1;
    for (int i = 0; i < 4096; i++) {
        uint8_t m8 = e->mem[pa + i];
        uint8_t f8 = (foff + i < bsz) ? bb[foff + i] : 0;
        if (m8 == 0) zero++;
        if (m8 == f8) match++; else { diff++; if (first < 0) first = i; }
    }
    printf("[cmp] zero=%d match=%d diff=%d first_diff_off=0x%x\n", zero, match, diff, first);
    if (first >= 0) {
        printf("[@first] file:"); for (int i = first; i < first + 16 && i < 4096; i++) printf(" %02x", bb[foff + i]);
        printf("\n[@first] mem :"); for (int i = first; i < first + 16 && i < 4096; i++) printf(" %02x", e->mem[pa + i]);
        printf("\n");
    }
    printf("[c70] mem qword =");
    for (int i = 7; i >= 0; i--) printf(" %02x", e->mem[pa + 0xc70 + i]);
    printf("\n");
    emu64_free(e);
    return 0;
}
