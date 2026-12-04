/* diag_r49.c — r49 取证探针：定位 r48 新停点 EL0 取指 pc=0x400d4c
 *（rc=-1 err=1 FETCH_FAULT，mmu_walk 成功但 pa+4>memsz=0x44000000）。
 * 复跑完整 boot，emu64_run 停机后用 armemu_dbg_walk_dump 逐级 dump
 * 停点 pc 的四级描述符，并标注各级「表/块/页」判定与 PA 计算
 * （区分假设 a：用户 L3 描述符给出越界 PA；假设 b：块描述符被当页解析）。
 * 纪律：所有打印限容。编译：clang -g -O1 -I core -I tools -o build/diag_r49
 *       tools/diag_r49.c core/arm64.c core/machine.c core/boot.c */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static armemu_machine *M;
static long long budget;

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

static void dump_walk(emu64 *e, uint64_t va) {
    static const int shifts[4] = {39, 30, 21, 12};
    uint64_t desc[4];
    printf("[WALK va=%llx ttbr0=%llx ttbr1=%llx memsz=%llx]\n",
           (unsigned long long)va,
           (unsigned long long)(e->ttbr0_el1 & 0xFFFFFFFFF000ull),
           (unsigned long long)(e->ttbr1_el1 & 0xFFFFFFFFF000ull),
           (unsigned long long)e->memsz);
    int rc = armemu_dbg_walk_dump(e, va, desc);
    printf("[WALK rc=%d]\n", rc);
    if (rc != 0) return;
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t d = desc[lvl];
        const char *kind;
        if (!(d & 1)) kind = "INVALID";
        else if (lvl == 3) kind = "PAGE(L3)";
        else if (d & 2) kind = "TABLE";
        else kind = "BLOCK";
        printf("  L%d @%llx desc=%016llx %s", lvl,
               (unsigned long long)desc[lvl], (unsigned long long)d, kind);
        if (d & 1 && !(d & 2)) {
            int block_bits = (lvl == 3 || lvl == 0) ? 12 : shifts[lvl];
            uint64_t pa = (d & ~0ull << block_bits & 0x0000FFFFFFFFFFFFull)
                          | (va & ((1ull << block_bits) - 1));
            printf(" pa=%llx inbounds=%d", (unsigned long long)pa,
                   pa + 4 <= e->memsz);
            if (lvl < 3)
                printf(" blocksize=%dK nextL%d_pa_would=%llx", 1 << (block_bits - 10),
                       lvl + 1,
                       (unsigned long long)(d & 0x0000FFFFFFFFF000ull));
        }
        printf("\n");
    }
}

int main(int argc, char **argv) {
    unsigned long long b = argc > 1 ? strtoull(argv[1], 0, 0) : 3000000000ull;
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
    M = armemu_machine_default(e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, b);
    printf("\n[rc=%d err=%d pc=%llx el=%d halted=%d budget>=%lld]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, (int)(e->el & 3),
           e->halted, budget);
    if (rc != ARMEMU_OK) {
        dump_walk(e, e->pc);
        /* 读停点 pc 处指令字（经 walk PA 直读） */
        uint64_t desc[4];
        if (armemu_dbg_walk_dump(e, e->pc, desc) == 0) {
            uint64_t pa = (desc[3] & 0xFFFFFFFFF000ull) | (e->pc & 0xFFFull);
            printf("[PC-INSN pa=%llx w=%08x]\n", (unsigned long long)pa,
                   pa + 4 <= e->memsz
                   ? *(unsigned *)(e->mem + pa) : 0u);
        }
        /* 顺带 dump 页基址，便于对照 */
        dump_walk(e, e->pc & ~0xFFFull);
    }
    emu64_free(e);
    return 0;
}
