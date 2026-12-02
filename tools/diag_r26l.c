/* diag_r26l.c — r26：内核跳入 /init 入口即停（用户 pgd 空）。搜索客户机
 * 内存中指向 init.elf 代码 PA（0x43011000）的 PTE，反推用户映射建在哪个
 * 页表/哪个 pgd 下；顺带 dump 候选 pgd 的前几项。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r26l tools/diag_r26l.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define CODE_PA 0x43011000ull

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
    printf("[rc=%d err=%d pc=%llx el=%d ttbr0=%llx ttbr1=%llx]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, (int)e->el,
           (unsigned long long)e->ttbr0_el1, (unsigned long long)e->ttbr1_el1);

    /* 扫描全内存找叶子描述符：PA==0x43011000 且 valid */
    printf("== PTEs -> PA 0x43011000:\n");
    int found = 0;
    for (long a = 0; a + 8 <= (long)e->memsz; a += 8) {
        uint64_t d = 0;
        for (int i = 0; i < 8; i++) d |= (uint64_t)e->mem[a + i] << (8 * i);
        if ((d & 1) && (d & 0x0000FFFFFFFFF000ull) == CODE_PA) {
            printf("  pte@%llx = %016llx\n", (unsigned long long)a,
                   (unsigned long long)d);
            if (++found >= 8) break;
        }
    }
    if (!found) printf("  （无——用户 PTE 未建立）\n");
    return 0;
}
