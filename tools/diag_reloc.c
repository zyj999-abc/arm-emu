/* diag_reloc.c — 临时诊断：观测内核 RELA 重定位循环 (0xCF045C~0xCF0480) 的
 * x9 推进与退出比较，用于定位空转根因。用法:
 *   ./build/diag_reloc build/Image build/board.dtb [max_steps]          */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "arm64.h"
#include "arm64_internal.h"

static unsigned long hits;
static emu64 *E;
static int trace_after, trace_left;
static int n_splog;
static int last_el = -1;
static unsigned long long last_el_sp;
static unsigned long long pc_hist[8];
static int pc_hist_n;

static void hook(void *user) {
    emu64 *e = user;
    /* 追踪跳入 0x8000000~0x10000000 野区：打印最近 8 条 PC */
    if (e->pc >= 0x8000000 && e->pc < 0x10000000) {
        printf("[wild jump] pc=%llx x30=%llx trail:", (unsigned long long)e->pc,
               (unsigned long long)e->x[30]);
        for (int i = 0; i < 8; i++)
            printf(" %llx", (unsigned long long)pc_hist[(pc_hist_n + i) & 7]);
        printf("\n");
        exit(9);
    }
    pc_hist[pc_hist_n++ & 7] = e->pc;
    /* 追踪 sp 异常变化：合法栈在 [0x1000000, 0x10000000) 或内核 VA 栈 */
    static unsigned long long last_sp = 0;
    unsigned long long sp = e->sp[e->el & 3];
    if (e->el != last_el) {
        printf("[el chg] el=%d pc=%llx sp=%llx\n", e->el,
               (unsigned long long)e->pc, sp);
        last_el = e->el; last_el_sp = sp;
    } else if (sp != last_el_sp) {
        printf("[sp chg] el=%d pc(next)=%llx new_sp=%llx\n",
               e->el, (unsigned long long)e->pc, sp);
        last_el_sp = sp;
    }
    /* PC 已指向 next；0xCF0460 = cmp x9,x10 之后 */
    if (e->pc == 0xCF0438)
        printf("[enter 0xCF0438] x30=%llx x23=%llx step_hit=%lu\n",
               (unsigned long long)e->x[30], (unsigned long long)e->x[23], hits);
    else if (e->pc == 0xCF0480) {
        printf("[loop exit 0xCF0480] x30=%llx\n", (unsigned long long)e->x[30]);
        trace_after = 1; trace_left = 300;   /* 出口后逐步跟踪 300 条 */
    }
    if (trace_after && trace_left) {
        printf("  pc=%llx x8=%llx x30=%llx\n", (unsigned long long)e->pc,
               (unsigned long long)e->x[8], (unsigned long long)e->x[30]);
        trace_left--;
        if (!trace_left) trace_after = 0;
    } else if (e->pc == 0xCF0460) {
    if (hits <= 24 || hits % 100000 == 0)
        printf("hit=%lu pc=%llx x9=%llx x10=%llx x12=%llx x13=%llx x14=%llx "
               "x23=%llx nzcv=%x\n",
               hits, (unsigned long long)e->pc,
               (unsigned long long)e->x[9], (unsigned long long)e->x[10],
               (unsigned long long)e->x[12], (unsigned long long)e->x[13],
               (unsigned long long)e->x[14], (unsigned long long)e->x[23],
               e->nzcv);
    if (hits == 24) printf("...(此后每 100000 次打印一次)...\n");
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

    uint64_t max = argc > 3 ? strtoull(argv[3], NULL, 0) : 50ULL * 1000 * 1000;
    E = emu64_new(256ULL << 20);
    uint64_t entry = 0;
    if (armemu_boot_setup(E, img, sz, dtb, dsz, &entry) != 0) {
        fprintf(stderr, "boot_setup failed\n"); return 1;
    }
    printf("entry=0x%llx max=%llu\n", (unsigned long long)entry, (unsigned long long)max);
    emu64_set_step_hook(E, hook, E);
    int rc = emu64_run(E, entry, max);
    printf("rc=%d pc=%llx steps=%llu hits=%lu fault_addr=%llx\n", rc, (unsigned long long)emu64_pc(E),
           (unsigned long long)max, hits, (unsigned long long)E->fault_addr);
    for (int i = 0; i < 31; i += 4) {
        printf("x%d=%llx", i, (unsigned long long)emu64_reg(E, i));
        for (int j = 1; j < 4 && i + j < 31; j++)
            printf(" x%d=%llx", i + j, (unsigned long long)emu64_reg(E, i + j));
        printf("\n");
    }
    return 0;
}
