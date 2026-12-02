/* diag_vmemmap.c — r15：盯 vmemmap_populate 守卫链（Image 偏移 0xcd14d8 起）
 * brk #0x800 @ pc=0xffff800008cd1508 = vmemmap_populate+0x44（mmu.c:1215）。
 * 观测：MOVN 大常量装载（VMEMMAP_START/END）、cmp/ccmp 的 x0/x1/x19/x22 与 NZCV。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_vmemmap tools/diag_vmemmap.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

static int logs = 0;
static uint64_t va2pa_probe(emu64 *e, uint64_t va) {
    /* 线性映射（DRAM，PAGE_OFFSET=0xffff000000000000，memstart=0x40000000） */
    if (va >= 0xffff000000000000ull && va < 0xffff800000000000ull)
        return va - 0xffff000000000000ull + 0x40000000ull;
    /* 内核镜像/模块段（KIMAGE=0xffff800008000000 起） */
    if (va >> 48) return va - 0xffff800008000000ull + 0x40000000ull;
    return va;
}
static uint64_t rd_g(emu64 *e, uint64_t va) {
    uint64_t pa = va2pa_probe(e, va);
    if (pa + 8 > e->memsz) return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
    return v;
}
static void dump_sections(emu64 *e, const char *tag) {
    uint64_t memblock = 0xffff800009d8cc18ull;      /* bottom_up@0/cur@8/memory@16/reserved@56 */
    uint64_t mem_type = memblock + 16;
    uint64_t cnt = rd_g(e, mem_type);
    uint64_t regs = rd_g(e, mem_type + 24);
    printf("[%s] memblock.memory cnt=%llx regions=%llx\n", tag,
           (unsigned long long)cnt, (unsigned long long)regs);
    for (uint64_t i = 0; i < cnt && i < 4; i++) {
        uint64_t r = regs + i * 24;
        printf("  region[%llu] base=%llx size=%llx flags=%llx\n", (unsigned long long)i,
               (unsigned long long)rd_g(e, r), (unsigned long long)rd_g(e, r + 8),
               (unsigned long long)rd_g(e, r + 16));
    }
    uint64_t mem_section = rd_g(e, 0xffff800009fbd140ull); /* struct mem_section ** */
    printf("  mem_section*=%llx\n", (unsigned long long)mem_section);
    for (int s = 0; s < 12; s++) {
        uint64_t root = rd_g(e, mem_section + (s / 256) * 8);
        if (!root) continue;
        uint64_t ms = root + (uint64_t)(s % 256) * 16;
        printf("  section[%d] root=%llx ms=%llx section_mem_map=%llx\n", s,
               (unsigned long long)root, (unsigned long long)ms,
               (unsigned long long)rd_g(e, ms));
    }
}

static void hook(void *user) {
    emu64 *e = user;
    if (logs >= 40) return;
    uint64_t pc = e->pc;
    if (!(pc >> 48)) return;
    /* Image 偏移 = PA - 0x40000000；PA 由恒等映射（r5 规则）从 VA 得 */
    uint64_t pa = pc - 0xffff800008000000ull + 0x40000000ull;
    uint64_t off = pa - 0x40000000ull;
    const char *tag = NULL;
    if (off == 0x1683ba4ull && logs < 38) { logs++;
        printf("[after-lsr] section_nr(x24)=%llx (expect 8)\n",
               (unsigned long long)e->x[24]); return; }
    if (off == 0x1683bb4ull && logs < 38) { logs++;
        printf("[after-nr_to_section] ms_ptr(x0)=%llx\n",
               (unsigned long long)e->x[0]); return; }
    if (off == 0x1683ad0ull && logs < 38) { logs++;
        printf("[next_mem_pfn_range] start_pfn=%llx end_pfn=%llx nid_w=%llx\n",
               (unsigned long long)e->x[19], (unsigned long long)e->x[20],
               (unsigned long long)(e->x[0] & 0xffffffff)); return; }
    if (off == 0x1683ba0ull && logs < 38) { logs++;
        printf("[memory_present-loop] start_pfn(x19)=%llx end_pfn(x20)=%llx\n",
               (unsigned long long)e->x[19], (unsigned long long)e->x[20]); return; }
    if (off == 0x1683a58ull && logs < 38) { logs++; dump_sections(e, "sparse_init-entry"); return; }
    if (off == 0xcbd1bcull && logs < 38) { logs++; dump_sections(e, "next_present"); return; }
    if (off == 0xcd14c4ull) tag = "ENTRY";
    else if (off == 0xcd2eecll) { tag = "popsec:mov x21,x0(pfn)"; }
    else if (off == 0xcd2f00ull) { tag = "popsec:sub x19,x21,x7asr12"; }
    else if (off == 0xcd2f08ull) { tag = "popsec:add x19,x6,x19lsl6"; }
    else if (off == 0xcd2f10ull) { tag = "popsec:add x23,x19,x1lsl6"; }
    else if (off == 0xcd14d8ull) tag = "mov x0,#VMEMMAP_START(movn#4lsl40)";
    else if (off == 0xcd14ecull) tag = "mov x0,#VMEMMAP_END(movn#2lsl40)";
    else if (off == 0xcd14e0ull) tag = "cmp x19,x0";
    else if (off == 0xcd14fcull) tag = "ccmp x1,x0,#2,hi";
    else if (off == 0xcd1504ull) tag = "b.ls";
    else if (off == 0xcd1508ull) tag = "BRK";
    if (!tag) return;
    logs++;
    printf("[%s] x0=%llx x1=%llx x2=%llx x3=%llx x19=%llx x21(w)=%llx x22=%llx lr=%llx nzcv=%x\n",
           tag, (unsigned long long)e->x[0], (unsigned long long)e->x[1],
           (unsigned long long)e->x[2], (unsigned long long)e->x[3],
           (unsigned long long)e->x[19], (unsigned long long)e->x[21],
           (unsigned long long)e->x[22], (unsigned long long)e->x[30], e->nzcv);
    printf("    expect: START=fffffbffffffffff END=fffffe0000000000\n");
}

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
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, entry, 400000000ull);
    printf("[rc=%d err=%d pc=%llx fault=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc, (unsigned long long)e->fault_addr);
    return 0;
}
