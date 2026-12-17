/* diag_w17_fault.c — 波17：Android 挂载 system 后定位数据访存越界（err=3）现场
 *
 * 用法: ./build/diag_w17_fault <boot> <vendor_boot> <init_boot> <disk> [max]
 * 输出（stderr）: [w17-fault] rc/err/pc/fault_addr/cycles + 最近 32 个 EL1 PC。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "arm64.h"
#include "arm64_internal.h"
#include "machine.h"

static uint64_t g_pc[64], g_cyc[64];
static unsigned g_n;
static void (*g_prev)(void *);
static void *g_prev_user;

/* 链式调用原 machine_step（保留定时器/中断推进），再记录 PC */
static void step_hook(void *user) {
    emu64 *e = (emu64 *)user;
    if (g_prev) g_prev(g_prev_user);
    unsigned i = g_n % 64;
    g_pc[i] = e->pc;
    g_cyc[i] = e->cycles;
    g_n++;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: %s boot vendor init disk [max]\n", argv[0]);
        return 2;
    }
    size_t bs, vs, is; uint8_t *boot, *vb, *ib; FILE *f;
    f = fopen(argv[1], "rb"); fseek(f, 0, SEEK_END); bs = ftell(f); rewind(f);
    boot = malloc(bs); if (fread(boot, 1, bs, f) != bs) return 2; fclose(f);
    f = fopen(argv[2], "rb"); fseek(f, 0, SEEK_END); vs = ftell(f); rewind(f);
    vb = malloc(vs); if (fread(vb, 1, vs, f) != vs) return 2; fclose(f);
    f = fopen(argv[3], "rb"); fseek(f, 0, SEEK_END); is = ftell(f); rewind(f);
    ib = malloc(is); if (fread(ib, 1, is, f) != is) return 2; fclose(f);
    uint64_t max_insns = argc > 5 ? strtoull(argv[5], NULL, 0) : 900000000ull;

    const uint64_t memsz = 0x40000000ull + (1ull << 30) + (64ull << 20);
    emu64 *e = emu64_new(memsz);
    uint64_t entry;
    /* 与 cli/boot_android_run 相同顺序：先建 machine（含 blk transport）
     * 并绑定磁盘，再装载 Android 镜像 */
    armemu_machine *m = armemu_machine_default(e);
    if (armemu_machine_blk_attach(m, argv[4]) != 0) return 2;
    if (armemu_boot_android_setup(e, boot, bs, vb, vs, ib, is, NULL, 0, &entry) != 0)
        return 1;
    g_prev = e->step_hook;
    g_prev_user = e->step_hook_user;
    emu64_set_step_hook(e, step_hook, e);
    int rc = emu64_run(e, entry, max_insns);
    fprintf(stderr,
            "[w17-fault] rc=%d err=%d pc=%llx fault_addr=%llx cycles=%llu\n",
            rc, emu64_last_error(e), (unsigned long long)emu64_pc(e),
            (unsigned long long)e->fault_addr, (unsigned long long)e->cycles);
    /* 波18：故障时翻译现场（EL/TCR/TTBR/EPD/TBI），用于区分根因是 PTE 无效、
     * TTBR 未装、EPD 还是非规范地址。 */
    fprintf(stderr,
            "[mmu-state] el=%u sctlr=%llx tcr=%llx t0sz=%llu t1sz=%llu "
            "epd0=%u epd1=%u tbi0=%u tbi1=%u ttbr0=%llx ttbr1=%llx "
            "esr=%llx far=%llx elr=%llx unpriv=%d\n",
            (unsigned)(e->el & 3), (unsigned long long)e->sctlr_el1,
            (unsigned long long)e->tcr_el1,
            (unsigned long long)(e->tcr_el1 & 0x3f),
            (unsigned long long)((e->tcr_el1 >> 16) & 0x3f),
            (unsigned)((e->tcr_el1 >> 7) & 1), (unsigned)((e->tcr_el1 >> 23) & 1),
            (unsigned)((e->tcr_el1 >> 37) & 1), (unsigned)((e->tcr_el1 >> 38) & 1),
            (unsigned long long)e->ttbr0_el1, (unsigned long long)e->ttbr1_el1,
            (unsigned long long)e->esr_el1, (unsigned long long)e->far_el1,
            (unsigned long long)e->elr_el[1], e->unpriv_access);
    unsigned n = g_n < 64 ? g_n : 64;
    unsigned st = (g_n - n) % 64;
    fprintf(stderr, "[w17-pc] last %u:\n", n);
    for (unsigned k = 0; k < n; k++)
        fprintf(stderr, "  cyc=%llu pc=%llx\n",
                (unsigned long long)g_cyc[(st + k) % 64],
                (unsigned long long)g_pc[(st + k) % 64]);
    return 0;
}
