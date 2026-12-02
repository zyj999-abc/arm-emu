/* diag_r26i.c — r26：cpu_do_switch_mm 内 stp 保存的 lr 在 ldp 时变 0。
 * 对比 stp 后（pc=0x3c400）与 ldp 前（pc=0x3c430）sp 槽的 VA→PA 翻译与
 * 16 字节内容，判定是栈被改写还是 TTBR1(带 ASID) 后翻译漂移。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r26i tools/diag_r26i.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"
int mmu_walk(emu64 *e, uint64_t va, uint64_t *pa);

static uint64_t g_sp_at_stp, g_lr_at_stp, g_ttbr1_at_stp;
static int dumped;
static int g_dbg1, g_dbg2;

static void dump_slot(emu64 *e, const char *tag, uint64_t sp) {
    /* 自实现 4 级页表遍历（TTBR1，PA 掩码 bits47:0，与 core/arm64.c 同规则） */
    uint64_t ttbr = e->ttbr1_el1 & 0x0000FFFFFFFFFFFFull;
    uint64_t va = sp, pa = 0;
    int ok = 1;
    uint64_t desc = ttbr;
    /* levels: L0 index [47:39], L1 [38:30], L2 [29:21], L3 [20:12] */
    for (int lvl = 0; lvl < 4 && ok; lvl++) {
        uint64_t table_pa = desc & 0x0000FFFFFFFFF000ull;
        uint64_t idx = (va >> (39 - 9 * lvl)) & 0x1FF;
        uint64_t de = table_pa + idx * 8;
        if (de + 8 > e->memsz) { ok = 0; break; }
        desc = 0;
        for (int i = 0; i < 8; i++) desc |= (uint64_t)e->mem[de + i] << (8 * i);
        if (!(desc & 1)) { ok = 0; break; }              /* invalid */
        if (desc & 2) continue;                           /* table desc */
        /* block/page desc */
        if (lvl < 3) {
            uint64_t blk = (desc & 0x000FFFFFFFE000ull) & ~((1ull << (48 - 9*(2-lvl))) - 1);
            pa = blk | (va & ((1ull << (48 - 9*(2-lvl))) - 1));
        } else {
            pa = (desc & 0x0000FFFFFFFFF000ull) | (va & 0xFFF);
        }
        ok = 2;
        break;
    }
    printf("[%s] sp=%llx ttbr1=%llx ", tag, (unsigned long long)sp,
           (unsigned long long)e->ttbr1_el1);
    if (ok == 2) {
        printf("pa=%llx bytes:", (unsigned long long)pa);
        if (pa + 16 <= e->memsz)
            for (int i = 0; i < 16; i++) printf(" %02x", e->mem[pa + i]);
        printf("\n");
    } else {
        printf("walk FAIL\n");
    }
    fflush(stdout);
}

static void hook(void *user) {
    emu64 *e = user;
    if (e->pc == 0xffff80000803c41cull && g_dbg1 < 3) {
        g_dbg1++;
        printf("[pre-msr-ttbr1] x2=%llx x1=%llx ttbr1=%llx\n",
               (unsigned long long)e->x[2], (unsigned long long)e->x[1],
               (unsigned long long)e->ttbr1_el1);
    }
    if (e->pc == 0xffff80000803c420ull && g_dbg1 < 99 && g_dbg1 >= 1 && g_dbg2 < 3) {
        g_dbg2++;
        printf("[post-msr-ttbr1] ttbr1=%llx\n", (unsigned long long)e->ttbr1_el1);
    }
    if (e->pc == 0xffff80000803c400ull && !dumped) {
        /* stp 已执行（pc 已指向下一条），sp 为压栈后 */
        g_sp_at_stp = e->sp[e->el & 3];
        g_lr_at_stp = e->x[30];
        g_ttbr1_at_stp = e->ttbr1_el1;
        printf("[stp-done] sp=%llx lr(saved)=%llx\n",
               (unsigned long long)g_sp_at_stp, (unsigned long long)g_lr_at_stp);
        dump_slot(e, "after-stp", g_sp_at_stp);
        dumped = 1;
    }
    if (e->pc == 0xffff80000803c430ull && dumped && !g_ttbr1_at_stp) {
        /* 未达 */
    }
    if (e->pc == 0xffff80000803c430ull && dumped && dumped < 2) {
        dumped++;
        printf("[before-ldp] sp=%llx ttbr1=%llx\n",
               (unsigned long long)e->sp[e->el & 3],
               (unsigned long long)e->ttbr1_el1);
        dump_slot(e, "before-ldp", e->sp[e->el & 3]);
        printf("[before-ldp] lr=%llx\n", (unsigned long long)e->x[30]);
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
    int rc = emu64_run(e, entry, 100000000000ull);
    printf("[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    return 0;
}
