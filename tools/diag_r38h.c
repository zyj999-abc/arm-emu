/* diag_r38h.c — r38 探针第八段（va 过滤 struct page）：帧 0x41f73000 的 struct page 生命周期。
 * r38c 实证 struct page 公式：VA = 0xfffffc0000000000 + ((pa-0x40000000)>>12)*64
 * （帧 0x432fa000 → 0xfffffc00000cbe80 精确吻合）；put_page 反汇编实证
 * _refcount 偏移 = +0x34（add x4,x0,#0x34 → ldaddal/ldxr-stlxr）。
 * 观测 struct page PA 窗口 64B 的全部写入：off/val/pc/el——
 * 直接呈现 refcount 增减链（fork 复制 / exec 释放 / buddy 回收再分配）。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r38h tools/diag_r38h.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

#define SP_VA 0xfffffc000007c8c0ull   /* frame 0x41f73000 的 struct page */
#define FRAME 0x41f73000ull

static emu64 *E;
static unsigned long sp_pa;
static int n_sp, n_pte, ready;
#define MAX 320

static int mmu_walk_dbg(emu64 *e, uint64_t va, uint64_t *pa);

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    if (!ready && e->sctlr_el1 & 1) {
        uint64_t pa;
        if (mmu_walk_dbg(e, SP_VA, &pa) == 0) {
            sp_pa = pa & ~0xfffull;
            printf("[SP] va=%llx pa=%llx\n", (unsigned long long)SP_VA,
                   (unsigned long long)sp_pa);
            ready = 1;
        }
    }
    /* 别名帧 set_pte 现场一并记录（限 4 条） */
    if (e->el == 1 && e->pc >= 0xffff800008304250ull && e->pc < 0xffff8000083042e0ull) {
        if ((e->x[1] & 0x0000FFFFFFFFF000ull) == FRAME && n_pte < 4) {
            printf("[SEPTE ptep=%llx pte=%llx lr=%llx(off=%llx)]\n",
                   (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                   (unsigned long long)e->x[30],
                   (unsigned long long)(e->x[30] - 0xffff800008000000ull));
            n_pte++;
        }
    }
}

static void mem_cb(void *user, unsigned long va, unsigned long pa,
                   int bytes, unsigned long val, int is_write, int walked) {
    (void)user; (void)va; (void)walked;
    if (!is_write || !ready) return;
    if (va >= SP_VA - 0x40 && va < SP_VA + 0x40) {
        if (n_sp++ < MAX)
            printf("[SP off=%02x b=%d val=%016llx pc=%llx el=%d off=%llx]\n",
                   (unsigned)(pa - sp_pa), bytes, (unsigned long long)val,
                   (unsigned long long)E->pc, E->el,
                   (unsigned long long)(E->pc - 0xffff800008000000ull));
    }
}

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

/* 暴露 static mmu_walk 给探针：复刻逐级下钻，叶子按所在级折算 PA
 * （vmemmap 区域疑为 2MB 块映射，d[3] 恒 0 → r38e 首版 pa=0 的原因） */
static int mmu_walk_dbg(emu64 *e, uint64_t va, uint64_t *pa) {
    uint64_t d[4];
    extern int armemu_dbg_walk_dump(emu64 *, uint64_t, uint64_t *);
    if (armemu_dbg_walk_dump(e, va, d) != 0) return -1;
    static const int shifts[4] = {39, 30, 21, 12};
    for (int lvl = 0; lvl < 4; lvl++) {
        if (!(d[lvl] & 1)) return -1;
        if (lvl == 3 || !(d[lvl] & 2)) {
            int block_bits = (lvl == 3 || lvl == 0) ? 12 : shifts[lvl];
            printf("[walk lvl=%d desc=%llx]\n", lvl, (unsigned long long)d[lvl]);
            *pa = (d[lvl] & ~((1ull << block_bits) - 1) & 0x0000FFFFFFFFFFFFull) |
                  (va & ((1ull << block_bits) - 1));
            return 0;
        }
    }
    return -1;
}

static void out_cb2(const char *s, void *user) { (void)user; }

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
    emu64_on_output(e, out_cb2, NULL);
    E = e;
    emu64_set_step_hook(e, hook, e);
    emu64_set_mem_hook(e, mem_cb, NULL);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx sp_hits=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, n_sp);
    emu64_free(e);
    return 0;
}
