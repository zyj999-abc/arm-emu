/* diag_mb19.c — r19 探针：盯 early_pgtable_alloc 失败时 memblock 状态
 *
 * 复用 r13 diag_memblock.c 的 dump 思路，去掉旧 FDT 偏移观测；
 * 新增：memblock_phys_alloc_range 入口/出口观测（Image 0x1669a44 bl、返回判定 0x1669a48）。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_mb19 tools/diag_mb19.c \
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
static uint64_t krd(emu64 *e, uint64_t kva) {
    uint64_t pa = va2pa(e, kva);
    if (!pa) pa = kva - 0xffff800008000000ull + 0x40000000ull;
    if (pa + 8 > e->memsz) return 0;
    return rd64(e, pa);
}
static void dump_memblock(emu64 *e, const char *tag) {
    uint64_t mb = 0xffff800009d8cc18ull;
    printf("[%s] current_limit=0x%llx\n", tag, (unsigned long long)krd(e, mb + 8));
    const char *names[2] = {"memory", "reserved"};
    for (int t = 0; t < 2; t++) {
        uint64_t base = mb + 16 + 40 * t;
        uint64_t cnt = krd(e, base), max = krd(e, base + 8);
        uint64_t total = krd(e, base + 16), regions = krd(e, base + 24);
        printf("[%s] %s: cnt=%llu total=0x%llx regions=0x%llx\n",
               tag, names[t], (unsigned long long)cnt,
               (unsigned long long)total, (unsigned long long)regions);
        if (cnt > 128) continue;
        for (uint64_t i = 0; i < cnt; i++) {
            uint64_t rva = regions + i * 24;
            printf("  [%llu] base=0x%llx size=0x%llx flags=%llx\n",
                   (unsigned long long)i, (unsigned long long)krd(e, rva),
                   (unsigned long long)krd(e, rva + 8), (unsigned long long)krd(e, rva + 16));
        }
    }
}
static int dumped = 0, alloc_ent = 0, add_log = 0;
static void hook(void *user) {
    emu64 *e = user;
    
    /* memblock_phys_alloc_range 入口 @VA 0xffff800009669a44 前（bl 处） */
    if ((uint32_t)e->pc == 0x09669a44u && alloc_ent < 8) {
        printf("[phys_alloc_range] enter size=%llx align=%llx start=%llx end=%llx\n",
               (unsigned long long)e->x[0], (unsigned long long)e->x[1],
               (unsigned long long)e->x[2], (unsigned long long)e->x[3]);
        if (alloc_ent == 0) dump_memblock(e, "first-alloc");
        alloc_ent++;
    }
    /* 返回判定点：x0=分配结果 */
    if ((uint32_t)e->pc == 0x09669a48u || e->pc == 0x41669a48ull) {
        printf("[early_pgtable_alloc ret] x0=%llx\n", (unsigned long long)e->x[0]);
        dump_memblock(e, "ret");
        if (++dumped >= 3) { printf("[stop]\n"); exit(0); }
    }
    /* early_init_dt_add_memory_arch @VA 0x96c22f0 */
    if ((uint32_t)e->pc == 0x096c22f0u && add_log < 4)
        printf("[dt_add_memory] base=%llx size=%llx\n",
               (unsigned long long)e->x[0], (unsigned long long)e->x[1]), add_log++;
    /* memblock_add 入口 @VA 0x8338930 */
    if ((uint32_t)e->pc == 0x08338930u && add_log < 8)
        printf("[memblock_add] base=%llx size=%llx\n",
               (unsigned long long)e->x[0], (unsigned long long)e->x[1]), add_log++;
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
