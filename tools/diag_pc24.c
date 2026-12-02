/* diag_pc24.c — r24：boot-r24 停点 0xffff800008030d6c（write_wb_reg+0x1c8，
 * hw-breakpoint 路径）err=1。dump 停点处运行时真实字节（alternatives 补丁后）
 * 与寄存器现场，判定非法指令还是 BUG brk。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_pc24 tools/diag_pc24.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

int main(void) {
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, NULL, NULL);
    uint64_t entry;
    if (armemu_boot_setup(e, img, sz, dtb, dsz, &entry) != 0) { printf("setup fail\n"); return 1; }
    int rc = emu64_run(e, entry, 10000000000ull);
    printf("[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    printf("x0=%llx x1=%llx x2=%llx x3=%llx x29=%llx sp=%llx lr=%llx\n",
           (unsigned long long)e->x[0], (unsigned long long)e->x[1],
           (unsigned long long)e->x[2], (unsigned long long)e->x[3],
           (unsigned long long)e->x[29], (unsigned long long)e->sp[e->el & 3],
           (unsigned long long)e->x[30]);
    /* VA 0xffff8000_08xxxxxx → PA 0x40xxxxxx（镜像装载基址 0x40000000） */
    uint64_t off = 0x40000000ull + (e->pc - 0xffff800008000000ull);
    printf("== runtime bytes at pc (PA %llx):\n", (unsigned long long)off);
    if (off + 0x40 < e->memsz)
        for (unsigned o = 0; o < 0x40; o += 16) {
            printf("  %llx:", (unsigned long long)(e->pc + o));
            for (unsigned b = 0; b < 16; b++) printf(" %02x", e->mem[off + o + b]);
            printf("\n");
        }
    return 0;
}
