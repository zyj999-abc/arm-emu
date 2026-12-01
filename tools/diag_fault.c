/* diag_fault.c — L3.2-B 故障现场探针：跑 boot，命中访存故障时倾倒
 * sctlr_el1/ttbr/tcr 与全部寄存器，并按 TTBR1 手动遍历页表，定位
 * 客户机页表遍历断在哪一级。用法: ./build/diag_fault build/Image build/board.dtb [max] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "arm64.h"
#include "arm64_internal.h"

static emu64 *E;

static unsigned long long prev_ttbr1, prev_sctlr;
/* 盯 bm_pte 页（0x41f72000..0x41f73000）的写入；__set_fixmap 入口参数 */
static uint64_t bm_base = 0x41f72000ull;
static uint64_t bm_prev[512];
static int bm_inited;
/* 盯表项槽位 0x41f70ff8（table@0x41f70000 entry 511）的值变化 */
static uint64_t w2_pa = 0x41f70ff8ull, w2_val = ~0ull, w2_prevpc;
/* 故障前最近指令环形缓冲（pc, insn） */
static uint64_t rb_pc[64], rb_x30[64];
static uint32_t rb_in[64];
static unsigned rb_n;
static void hook(void *user) {
    emu64 *e = user;
    if (w2_pa + 8 <= e->memsz) {
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[w2_pa + i] << (8 * i);
        if (v != w2_val) {
            fprintf(stderr, "[desc] %llx = %llx -> %llx (writer pc=%llx, next pc=%llx)\n",
                    (unsigned long long)w2_pa, (unsigned long long)w2_val,
                    (unsigned long long)v, (unsigned long long)w2_prevpc,
                    (unsigned long long)e->pc);
            w2_val = v;
        }
        w2_prevpc = e->pc;
    }
    if (e->pc == 0x4003a360ull)
        fprintf(stderr, "[set_fixmap] x0=%llx x1=%llx x2=%llx x3=%llx\n",
                (unsigned long long)emu64_reg(e, 0), (unsigned long long)emu64_reg(e, 1),
                (unsigned long long)emu64_reg(e, 2), (unsigned long long)emu64_reg(e, 3));
    if (!bm_inited) {
        memcpy(bm_prev, e->mem + bm_base, sizeof bm_prev);
        bm_inited = 1;
    } else if (memcmp(bm_prev, e->mem + bm_base, sizeof bm_prev) != 0) {
        for (int k = 0; k < 512; k++)
            if (((volatile uint64_t *)bm_prev)[k] != ((volatile uint64_t *)(e->mem + bm_base))[k]) {
                fprintf(stderr, "[bm_pte] [%d] @%llx = %llx (pc=%llx)\n", k,
                        (unsigned long long)(bm_base + k * 8),
                        (unsigned long long)((volatile uint64_t *)(e->mem + bm_base))[k],
                        (unsigned long long)e->pc);
                memcpy(bm_prev, e->mem + bm_base, sizeof bm_prev);
                break;
            }
    }
    rb_pc[rb_n] = e->pc;
    rb_x30[rb_n] = emu64_reg(e, 30);
    /* 观测取指翻译：turn_mmu_on 区间内，手动遍历比对（只能看是否走 ttbr0/ttbr1 一致） */
    if (e->pc >= 0x40cf03c0ull && e->pc < 0x40cf04a0ull) {
        fprintf(stderr, "[fetch] pc=%llx ttbr0=%llx ttbr1=%llx sctlrM=%d\n",
                (unsigned long long)e->pc, (unsigned long long)e->ttbr0_el1,
                (unsigned long long)e->ttbr1_el1, (int)(e->sctlr_el1 & 1));
    }
    rb_in[rb_n] = e->pc + 4 <= e->memsz
        ? (e->mem[e->pc] | (e->mem[e->pc+1]<<8) | (e->mem[e->pc+2]<<16) | ((uint32_t)e->mem[e->pc+3]<<24))
        : 0;
    rb_n = (rb_n + 1) % 64;
    if (e->ttbr1_el1 != prev_ttbr1) {
        printf("[ttbr1] = %llx @pc=%llx\n", (unsigned long long)e->ttbr1_el1,
               (unsigned long long)e->pc);
        prev_ttbr1 = e->ttbr1_el1;
    }
    if ((e->sctlr_el1 ^ prev_sctlr) & 1) {
        printf("[sctlr.M] = %d @pc=%llx sctlr=%llx\n",
               (int)(e->sctlr_el1 & 1), (unsigned long long)e->pc,
               (unsigned long long)e->sctlr_el1);
        prev_sctlr = e->sctlr_el1;
    }
}

/* 手动 4 级页表遍历，带逐级打印 */
static void walk(emu64 *e, uint64_t va) {
    uint64_t root = (va >> 48) ? e->ttbr1_el1 : e->ttbr0_el1;
    root &= 0xFFFFFFFFF000ull;
    printf("walk va=%llx ttbr1=%llx ttbr0=%llx root=%llx\n",
           (unsigned long long)va, (unsigned long long)e->ttbr1_el1,
           (unsigned long long)e->ttbr0_el1, (unsigned long long)root);
    if (!root) { printf("  root=0\n"); return; }
    static const int shifts[4] = {39, 30, 21, 12};
    uint64_t table = root;
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t off = table + ((va >> shifts[lvl]) & 0x1FF) * 8;
        if (off + 8 > e->memsz) { printf("  lvl%d PA=%llx OOM\n", lvl, (unsigned long long)off); return; }
        uint64_t desc = 0;
        for (int i = 0; i < 8; i++) desc |= (uint64_t)e->mem[off + i] << (8 * i);
        printf("  lvl%d pd[%d] @%llx = %llx (%s)\n", lvl, (int)((va >> shifts[lvl]) & 0x1FF),
               (unsigned long long)off, (unsigned long long)desc,
               !(desc & 1) ? "INVALID" : (lvl == 3 || !(desc & 2)) ? "LEAF" : "TABLE");
        if (!(desc & 1)) return;
        if (lvl == 3 || !(desc & 2)) {
            int bb = (lvl == 0) ? 12 : shifts[lvl]; /* lvl0 页(4K)，lvl>=1 块/页按本级位宽 */
            printf("  -> PA=%llx\n", (unsigned long long)((desc & (~0ull << bb) & 0x0000FFFFFFFFFFFFFull) | (va & ((1ull << bb) - 1))));
            return;
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s Image dtb [max]\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("image"); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *img = malloc(sz); if (fread(img, 1, sz, f) != (size_t)sz) perror("read"); fclose(f);
    f = fopen(argv[2], "rb");
    if (!f) { perror("dtb"); return 1; }
    fseek(f, 0, SEEK_END); long dsz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) != (size_t)dsz) perror("read"); fclose(f);

    uint64_t max = argc > 3 ? strtoull(argv[3], NULL, 0) : 2000ULL * 1000 * 1000;
    E = emu64_new((1ULL << 30) + (64ULL << 20));
    uint64_t entry = 0;
    if (armemu_boot_setup(E, img, sz, dtb, dsz, &entry) != 0) {
        fprintf(stderr, "boot_setup failed\n"); return 1;
    }
    printf("entry=0x%llx max=%llu\n", (unsigned long long)entry, (unsigned long long)max);
    emu64_set_step_hook(E, hook, E);
    int rc = emu64_run(E, entry, max);
    printf("rc=%d pc=%llx err=%d fault_addr=%llx\n", rc, (unsigned long long)emu64_pc(E),
           emu64_last_error(E), (unsigned long long)E->fault_addr);
    printf("sctlr_el1=%llx tcr_el1=%llx\n",
           (unsigned long long)E->sctlr_el1, (unsigned long long)E->tcr_el1);
    for (int i = 0; i < 31; i += 4) {
        printf("x%d=%llx", i, (unsigned long long)emu64_reg(E, i));
        for (int j = 1; j < 4 && i + j < 31; j++)
            printf(" x%d=%llx", i + j, (unsigned long long)emu64_reg(E, i + j));
        printf("\n");
    }
    /* 故障前最近 64 条指令 */
    printf("---- last insns ----\n");
    for (unsigned k = 0; k < 64; k++) {
        unsigned idx = (rb_n + k) % 64;
        if (!rb_pc[idx]) continue;
        printf("pc=%llx insn=%08x x30=%llx\n", (unsigned long long)rb_pc[idx], rb_in[idx],
               (unsigned long long)rb_x30[idx]);
    }
    /* 对故障 VA 与当前 PC 各跑一次手动遍历，另加 fixmap VA（x6） */
    walk(E, emu64_pc(E));
    walk(E, E->fault_addr);
    walk(E, emu64_reg(E, 6));
    /* dump 关键页：TTBR1 root / init_pg_dir PA / swapper_pg_dir PA */
    uint64_t cand[] = {0x200b000, 0xa00b000, 0x1653000, 0x1f70000, 0x1f72000};
    for (unsigned c = 0; c < sizeof(cand) / sizeof(cand[0]); c++) {
        printf("mem @%llx:", (unsigned long long)cand[c]);
        for (int k = 0; k < 4; k++) {
            uint64_t pa = cand[c] + k * 8, v = 0;
            if (pa + 8 <= E->memsz)
                for (int i = 0; i < 8; i++) v |= (uint64_t)E->mem[pa + i] << (8 * i);
            printf(" [%d]=%llx", k, (unsigned long long)v);
        }
        printf("\n");
    }
    /* idmap_lvl2 表（ttbr0 root=0x41740000: root[0]->0x41741000, [1]->0x41742000） */
    printf("idmap lvl2 @41742000:");
    for (int k = 0; k < 12; k++) {
        uint64_t pa = 0x41742000 + k * 8, v = 0;
        for (int i = 0; i < 8; i++) v |= (uint64_t)E->mem[pa + i] << (8 * i);
        printf(" [%d]=%llx", k, (unsigned long long)v);
    }
    printf("\n");
    return 0;
}
