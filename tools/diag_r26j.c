/* diag_r26j.c — r26：带 initrd 的 boot 在 __arch_copy_to_user 的
 * ldr x3,[x1],#8（0xF8408423）err=1 停机（execve /init 拷贝用户态数据）。
 * 隔离复现该指令正常——dump 停点现场 x1/x6/w2 + TTBR0/1 + 手动翻译，
 * 判定是源地址翻译失败还是别的语义缺口。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r26j tools/diag_r26j.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define STOP_PC 0xffff800008c8bdb8ull
static uint64_t ring[64];
static unsigned ri;

static void walk(emu64 *e, const char *tag, uint64_t ttbr, uint64_t va) {
    uint64_t t = ttbr & 0x0000FFFFFFFFF000ull, desc = t;
    pa_loop:
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t tbl = desc & 0x0000FFFFFFFFF000ull;
        uint64_t idx = (va >> (39 - 9 * lvl)) & 0x1FF;
        uint64_t de = tbl + idx * 8;
        if (de + 8 > e->memsz) { printf("[%s] walk OOB\n", tag); return; }
        desc = 0;
        for (int i = 0; i < 8; i++) desc |= (uint64_t)e->mem[de + i] << (8 * i);
        if (!(desc & 1)) { printf("[%s] walk invalid @L%d\n", tag, lvl); return; }
        if (desc & 2) continue;
        uint64_t pa;
        if (lvl < 3)
            pa = (desc & 0x000FFFFFFFE000ull) | (va & ((1ull << (48 - 9*(2-lvl))) - 1));
        else
            pa = (desc & 0x0000FFFFFFFFF000ull) | (va & 0xFFF);
        printf("[%s] pa=%llx\n", tag, (unsigned long long)pa);
        return;
    }
    goto pa_loop;
}

static void hook(void *user) {
    emu64 *e = user;
    ring[ri++ % 64] = e->pc;
    if (e->pc == STOP_PC && (ri < 1000 || 1)) {
        printf("[stop] x1=%llx x6=%llx w2=%x ttbr0=%llx ttbr1=%llx sctlrM=%d\n",
               (unsigned long long)e->x[1], (unsigned long long)e->x[6],
               (unsigned)(e->x[2] & 0xFFFFFFFF),
               (unsigned long long)e->ttbr0_el1, (unsigned long long)e->ttbr1_el1,
               (int)((e->sctlr_el1 >> 2) & 1));
        walk(e, "src-x1(ttbr1)", e->ttbr1_el1, e->x[1]);
        walk(e, "dst-x6(ttbr0)", e->ttbr0_el1, e->x[6]);
        fflush(stdout);
    }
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
    int rc = emu64_run(e, entry, 20000000000ull);
    printf("[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    printf("x0=%llx x1=%llx x2=%llx x6=%llx sp=%llx lr=%llx\n",
           (unsigned long long)e->x[0], (unsigned long long)e->x[1],
           (unsigned long long)e->x[2], (unsigned long long)e->x[6],
           (unsigned long long)e->sp[e->el & 3], (unsigned long long)e->x[30]);
    return 0;
}
