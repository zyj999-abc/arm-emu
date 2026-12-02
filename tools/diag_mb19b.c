/* diag_mb19b.c — r19 深挖：memblock_find_in_range_node 内部寄存器现场
 *
 * 观测点（VA low32）：
 *  0x08337fb0 入口：dump x0..x5（size,align,start,end,nid,flags）
 *  0x0838174  首轮 __next_mem_range_rev 返回后：dump 栈上 this_start/this_end
 *  0x08381c0  候选计算前：dump x3(end) x19(size) x26(~(align-1))
 *  0x08381c8  候选算出后：dump x0(cand) x1(start)
 *  0x0833810c/0x0838104 出口：x0
 * 编译：clang -g -O1 -I core -I tools -o build/diag_mb19b tools/diag_mb19b.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

static uint64_t rd64(emu64 *e, uint64_t pa) {
    uint64_t v = 0;
    if (pa + 8 > e->memsz) return 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
    return v;
}
static uint64_t va2pa(emu64 *e, uint64_t va) {
    uint64_t root = (va >> 48) ? e->ttbr1_el1 : e->ttbr0_el1;
    root &= 0xFFFFFFFFF000ull;
    if (!root) return 0;
    static const int shifts[4] = {39, 30, 21, 12};
    uint64_t table = root;
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t off = table + ((va >> shifts[lvl]) & 0x1FF) * 8;
        if (off + 8 > e->memsz) return 0;
        uint64_t desc = rd64(e, off);
        if (!(desc & 1)) return 0;
        if (lvl == 3 || !(desc & 2)) {
            int bb = (lvl == 0) ? 12 : shifts[lvl];
            return (desc & (~0ull << bb) & 0x0000FFFFFFFFFFFFFull) | (va & ((1ull << bb) - 1));
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
    return 0;
}
static uint64_t ksp(emu64 *e, uint64_t kva_sp) { /* 读内核栈上数据 */
    uint64_t pa = va2pa(e, kva_sp);
    if (!pa && !(kva_sp >> 48)) pa = kva_sp;
    if (!pa || pa + 8 > e->memsz) return 0;
    return rd64(e, pa);
}
static int ent = 0, rev = 0, cand = 0;
static void hook(void *user) {
    emu64 *e = user;
    uint32_t pc = (uint32_t)e->pc;
    if (pc == 0x08337fbcu && ent < 4) {  /* 入口 sub sp,sp,#0x90 前 */
        printf("[fn entry] size=%llx align=%llx start=%llx end=%llx nid=%x flags=%x sp=%llx\n",
               (unsigned long long)e->x[0], (unsigned long long)e->x[1],
               (unsigned long long)e->x[2], (unsigned long long)e->x[3],
               (unsigned)e->x[4], (unsigned)e->x[5], (unsigned long long)e->sp);
        ent++;
    }
    if (pc == 0x08338174u && rev < 8) {   /* rev 路径首轮 next 返回后 */
        uint64_t sp = e->x[31]; /* SP_EL1 当前值 */
        printf("[rev ret#%d] x0=%llx this_start=[sp+10]=%llx this_end=[sp+18]=%llx x26(neg)=%llx\n",
               rev, (unsigned long long)e->x[0],
               (unsigned long long)ksp(e, sp + 0x10),
               (unsigned long long)ksp(e, sp + 0x18),
               (unsigned long long)e->x[26]);
        rev++;
    }
    if (pc == 0x083381c0u && cand < 8) {
        printf("[cand calc] x3(end)=%llx x19(size)=%llx x26=%llx\n",
               (unsigned long long)e->x[3], (unsigned long long)e->x[19],
               (unsigned long long)e->x[26]);
    }
    if (pc == 0x083381ccu && cand < 8) {
        printf("[cand done] cand(x0)=%llx start(x1)=%llx NZCV cmp x1,x0\n",
               (unsigned long long)e->x[0], (unsigned long long)e->x[1]);
        cand++;
    }
    if (pc == 0x08338104u || pc == 0x08381000u) { /* 出口 mov x0,#0 前/返回 */
        printf("[exit @%x] x0=%llx\n", pc, (unsigned long long)e->x[0]);
        if (++cand > 20) exit(0);
    }
}
int main(void) {
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, NULL, NULL);
    uint64_t entry;
    if (armemu_boot_setup(e, img, sz, dtb, dsz, &entry) != 0) { printf("setup fail\n"); return 1; }
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, entry, 400000000ull);
    printf("[rc=%d err=%d]\n", rc, emu64_last_error(e));
    return 0;
}
