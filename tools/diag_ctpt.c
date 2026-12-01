/* diag_ctpt.c — 观测 head.S __create_page_tables 对 init_pg_dir 的写入序列。
 * 用法: ./build/diag_ctpt build/Image build/board.dtb
 * __create_page_tables 位于 boot 入口(entry+0x98)起；init_pg_dir PA 0x4200b000。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "arm64.h"
#include "arm64_internal.h"

static emu64 *E;
static uint64_t lo_pc, hi_pc, lo2, hi2;
static unsigned long n_log, n_exec;
static FILE *out;

/* 读指令：MMU 开前 pc=PA */
static uint32_t insn_at(emu64 *e, uint64_t pc) {
    if (pc + 4 > e->memsz) return 0;
    return e->mem[pc] | (e->mem[pc+1]<<8) | (e->mem[pc+2]<<16) | ((uint32_t)e->mem[pc+3]<<24);
}

static void hook(void *user) {
    emu64 *e = user;
    uint64_t pc = e->pc;
    if ((pc >= lo_pc && pc < hi_pc) || (pc >= lo2 && pc < hi2)) {
        /* 命中观测范围，继续记录 */
    } else {
        return;
    }
    n_exec++;
    uint32_t insn = insn_at(e, pc);
    /* 记录该范围内所有带写入效果的指令执行（STR/STP/addr 相关），以及读 x12 */
    /* 简化：记录每条指令 pc/insn/前6个寄存器值，事后分析 */
    if (n_log < 200000) {
        fprintf(out, "pc=%llx insn=%08x x0=%llx x1=%llx x3=%llx x5=%llx x6=%llx x10=%llx x11=%llx x12=%llx x13=%llx x14=%llx\n",
                (unsigned long long)pc, insn,
                (unsigned long long)emu64_reg(e,0), (unsigned long long)emu64_reg(e,1),
                (unsigned long long)emu64_reg(e,3), (unsigned long long)emu64_reg(e,5),
                (unsigned long long)emu64_reg(e,6), (unsigned long long)emu64_reg(e,10),
                (unsigned long long)emu64_reg(e,11), (unsigned long long)emu64_reg(e,12),
                (unsigned long long)emu64_reg(e,13), (unsigned long long)emu64_reg(e,14));
        n_log++;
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

    uint64_t max = argc > 3 ? strtoull(argv[3], NULL, 0) : 500ULL * 1000 * 1000;
    E = emu64_new((1ULL << 30) + (64ULL << 20));
    uint64_t entry = 0;
    if (armemu_boot_setup(E, img, sz, dtb, dsz, &entry) != 0) {
        fprintf(stderr, "boot_setup failed\n"); return 1;
    }
    printf("entry=%llx\n", (unsigned long long)entry);
    /* 范围：第一份 __create_page_tables（entry+0x98）+ 第二份（entry+0x1a8，为 init_pg_dir 建表） */
    lo_pc = entry + 0x98;
    hi_pc = entry + 0x1b0;
    lo2 = entry + 0x1a8; hi2 = entry + 0x290;
    out = fopen("build/ctpt-trace.log", "w");
    emu64_set_step_hook(E, hook, E);
    int rc = emu64_run(E, entry, max);
    printf("rc=%d pc=%llx err=%d exec=%lu logged=%lu\n", rc, (unsigned long long)emu64_pc(E),
           emu64_last_error(E), n_exec, n_log);
    /* dump init_pg_dir 后续 0x2000 区域 */
    for (uint64_t base = 0x4200b000; base < 0x4200d000; base += 0x1000) {
        printf("pg @%llx:", (unsigned long long)base);
        for (int k = 0; k < 4; k++) {
            uint64_t pa = base + k * 8, v = 0;
            if (pa + 8 <= E->memsz)
                for (int i = 0; i < 8; i++) v |= (uint64_t)E->mem[pa + i] << (8 * i);
            printf(" [%d]=%llx", k, (unsigned long long)v);
        }
        printf("\n");
    }
    /* 附加：256 与 0 项 */
    for (int k = 0; k < 512; k += 128) {
        uint64_t pa = 0x4200b000 + k * 8, v = 0;
        for (int i = 0; i < 8; i++) v |= (uint64_t)E->mem[pa + i] << (8 * i);
        printf("root[%d]=%llx\n", k, (unsigned long long)v);
    }
    fclose(out);
    return 0;
}
