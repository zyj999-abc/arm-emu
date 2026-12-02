/* diag_r26k.c — r26：内核已跳入用户态 /init 入口（pc=0x1001000）即 err=1。
 * dump el/ttbr/sctlr，手动翻译 0x1001000（TTBR0/1 各试），并搜索 init.elf
 * 代码段（build/init.elf offset 0x1000 起 74 字节）在客户机内存中的落点。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r26k tools/diag_r26k.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

static void walk(emu64 *e, const char *tag, uint64_t ttbr, uint64_t va) {
    uint64_t t = ttbr & 0x0000FFFFFFFFF000ull, desc = t;
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t tbl = desc & 0x0000FFFFFFFFF000ull;
        uint64_t idx = (va >> (39 - 9 * lvl)) & 0x1FF;
        uint64_t de = tbl + idx * 8;
        if (de + 8 > e->memsz) { printf("[%s] walk OOB\n", tag); return; }
        desc = 0;
        for (int i = 0; i < 8; i++) desc |= (uint64_t)e->mem[de + i] << (8 * i);
        if (!(desc & 1)) { printf("[%s] invalid @L%d\n", tag, lvl); return; }
        if (desc & 2) continue;
        uint64_t pa;
        if (lvl < 3)
            pa = (desc & 0x000FFFFFFFE000ull) | (va & ((1ull << (48 - 9*(2-lvl))) - 1));
        else
            pa = (desc & 0x0000FFFFFFFFF000ull) | (va & 0xFFF);
        printf("[%s] va=%llx pa=%llx\n", tag, (unsigned long long)va,
               (unsigned long long)pa);
        return;
    }
    printf("[%s] walk end\n", tag);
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
    f = fopen("build/init.elf", "rb"); fseek(f, 0, SEEK_END); long esz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *elf = malloc(esz); if (fread(elf, 1, esz, f) <= 0) return 1; fclose(f);

    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, NULL, NULL);
    unsigned long long entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    int rc = emu64_run(e, entry, 100000000000ull);
    printf("[rc=%d err=%d pc=%llx el=%d ttbr0=%llx ttbr1=%llx sctlr=%llx]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, (int)e->el,
           (unsigned long long)e->ttbr0_el1, (unsigned long long)e->ttbr1_el1,
           (unsigned long long)e->sctlr_el1);
    /* 搜索 init.elf 代码段（offset 0x1000 起 74 字节）在客户机内存的落点 */
    unsigned char *code = elf + 0x1000;
    long pa = -1;
    for (long a = 0; a + 74 <= (long)e->memsz; a++) {
        if (e->mem[a] == code[0] && memcmp(e->mem + a, code, 74) == 0) {
            pa = a;
            break;
        }
    }
    printf("[init-code] pa=%s%llx\n", pa < 0 ? "未找到 " : "",
           pa < 0 ? 0ull : (unsigned long long)pa);
    if (pa >= 0) {
        /* 从该 PA 反查：哪个 VA 映射到这里（扫 TTBR0 用户空间）——先看 0x1001000 翻译 */
        walk(e, "uva-0x1001000", e->ttbr0_el1, 0x1001000);
    }
    walk(e, "kva-0x1001000", e->ttbr1_el1, 0x1001000);
    /* dump pgd 前几项与 TCR */
    printf("[tcr_el1] t0sz=%llu t1sz=%llu\n",
           (unsigned long long)(64 - ((e->tcr_el1 >> 0) & 0x3F)),
           (unsigned long long)(64 - ((e->tcr_el1 >> 16) & 0x3F)));
    {
        uint64_t pgd_pa = e->ttbr0_el1 & 0x0000FFFFFFFFF000ull;
        printf("[pgd0 @%llx]\n", (unsigned long long)pgd_pa);
        for (int i = 0; i < 8; i++) {
            uint64_t d = 0;
            for (int k = 0; k < 8; k++)
                d |= (uint64_t)e->mem[pgd_pa + i * 8 + k] << (8 * k);
            printf("  pgd[%d] = %016llx\n", i, (unsigned long long)d);
        }
        /* 内核 pgd（TTBR1）前 2 项对照 */
        uint64_t pgd1 = e->ttbr1_el1 & 0x0000FFFFFFFFF000ull;
        for (int i = 0; i < 2; i++) {
            uint64_t d = 0;
            for (int k = 0; k < 8; k++)
                d |= (uint64_t)e->mem[pgd1 + i * 8 + k] << (8 * k);
            printf("  kpgd[%d] = %016llx\n", i, (unsigned long long)d);
        }
    }
    return 0;
}
