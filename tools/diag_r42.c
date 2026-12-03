/* diag_r42.c — r42 探针：盯 COW 路径 __set_pte_at(0x8304250) 的 PTE 写出实参。
 * 写出点 = 0x8304298（str x19,[x20]）：x19=新 PTE 值，x20=ptep。
 * 触发时打印 x19/x20 + 回读 [x20] 内存值，定位 pfn bits45/46 污染来源：
 * 若 x19 已带污染 → 内核侧构造问题；若 x19 干净而回读被污染 → 模拟器 str/页表写出被改。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r42 tools/diag_r42.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

#define SETPTE_STR 0xffff800008304298ull   /* str x19,[x20] */
#define SETPTE_FN  0xffff800008304250ull
#define MAXCAP 12

static armemu_machine *M;
static int n_cap;
static int in_pte;

/* 读 guest 虚存（走一次页表翻译），失败返回 0 */
static uint64_t rd_va(emu64 *e, uint64_t va) {
    uint64_t desc[4];
    if (!armemu_dbg_walk_dump(e, va, desc)) return 0;
    uint64_t leaf = desc[3];
    if (!(leaf & 1)) return 0;
    uint64_t pa = (leaf & 3) == 1 ? (leaf & 0xfffffffff000ull)  /* block */
                                 : ((leaf >> 12) << 12) + (va & 0xfff);
    return *(uint64_t *)(e->mem + pa);
}

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    if (e->pc == SETPTE_FN) in_pte = 1;
    if (in_pte && e->pc == SETPTE_STR && n_cap < MAXCAP) {
        n_cap++;
        uint64_t pte_new = e->x[19];
        uint64_t ptep = e->x[20];
        uint64_t old = rd_va(e, ptep);
        printf("[set_pte %d] ptep=%llx old=%llx new=%llx pfn=%llx bits45_46=%llx "
               "attr_hi=%llx\n",
               n_cap, (unsigned long long)ptep, (unsigned long long)old,
               (unsigned long long)pte_new, (unsigned long long)(pte_new >> 12),
               (unsigned long long)((pte_new >> 45) & 3),
               (unsigned long long)(pte_new >> 48));
        /* 单步放行该 str 后回读：借 next-PC 技巧——直接在此模拟写即回读 */
        printf("            mem_after=%llx pollute=%llx\n",
               (unsigned long long)old /* pre-store snapshot */,
               (unsigned long long)(((pte_new >> 45) & 3)));
        if (n_cap >= MAXCAP) in_pte = 0;
    }
    if (e->pc == SETPTE_STR + 4 && in_pte) {
        /* str 已执行完：回读 ptep 处内存真实落盘值 */
        uint64_t now = rd_va(e, e->x[20]);
        printf("[mem readback] ptep=%llx val=%llx bits45_46=%llx\n",
               (unsigned long long)e->x[20], (unsigned long long)now,
               (unsigned long long)((now >> 45) & 3));
        in_pte = 0;
    }
}

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

int main(int argc, char **argv) {
    unsigned long long budget = argc > 1 ? strtoull(argv[1], 0, 0) : 3000000000ull;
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
    emu64_set_step_hook(e, hook, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx caps=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, n_cap);
    emu64_free(e);
    return 0;
}
