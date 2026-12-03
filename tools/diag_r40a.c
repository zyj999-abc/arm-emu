/* diag_r40a.c — r40 探针 A：页分配器 alloc/free 记账路径。
 * 目标：谁把在用帧 0x41f73000 当 free 分配？盯：
 *   1. get_page_from_freelist 返回值（x0=struct page*）——每次返回打印
 *      page 指针 + _refcount(+0x34) 实时值；
 *   2. __free_one_page / free_one_page 入口实参（page, order, migratetype）；
 *   3. 帧 0x41f73000 的 struct page（VA 0xfffffc000007c8c0，64B 窗口）
 *      的全部写入（_refcount 在 +0x34，freelist/lru 在 +0x0/+0x10）。
 * 限容：各类 128 条。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r40a tools/diag_r40a.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

#define GPF     0xffff8000083312b4ull /* get_page_from_freelist */
#define FREEOP  0xffff80000832cd40ull /* __free_one_page */
#define FREECP  0xffff80000832d930ull /* free_one_page.constprop.0 */
#define ALLOCP  0xffff8000083330b4ull /* __alloc_pages */
#define SP_VA   0xfffffc000007c8c0ull /* frame 0x41f73000 的 struct page */

static emu64 *E;
static armemu_machine *M;
static int n_gpf, n_free, n_sp;
#define MAX 128
static int in_gpf;
static uint64_t gpf_lr;

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    if (e->pc == GPF) { in_gpf = 1; gpf_lr = e->x[30]; }
    else if (in_gpf && e->pc == gpf_lr) {
        in_gpf = 0;
        if (n_gpf++ < MAX) {
            uint64_t sp = e->x[0];
            uint64_t q = 0;
            /* struct page 线性映射 VA → PA → e->mem 读 _refcount */
            uint64_t pa = 0;
            if ((sp >> 40) == 0xfffffcull >> 8 || (sp & 0xffff0000000000ull) == 0xfffffc0000000000ull) {
                /* 走两级估算：物理 PA = VA - 0xfffffc0000000000 + vmemmap 基址未知，
                 * 直接用 walk 太贵——改由 mem_cb 窗口观测增量。此处只打印指针。 */
                (void)q; (void)pa;
            }
            printf("[gpf-ret] page=%llx lr=%llx refcnt=?(见sp窗口) pc=%llx\n",
                   (unsigned long long)sp, (unsigned long long)gpf_lr,
                   (unsigned long long)e->pc);
        }
    }
    if (e->el == 1 && (e->pc == FREEOP || e->pc == FREECP) && n_free < MAX) {
        n_free++;
        printf("[free_one_page] %s page=%llx pfn_page=%llx order=%llx mt=%llx lr=%llx\n",
               e->pc == FREEOP ? "__free" : "cp",
               (unsigned long long)e->x[0], (unsigned long long)e->x[0],
               (unsigned long long)e->x[1], (unsigned long long)e->x[2],
               (unsigned long long)e->x[30]);
    }
}

static void mem_cb(void *user, unsigned long va, unsigned long pa,
                   int bytes, unsigned long val, int is_write, int walked) {
    (void)user; (void)pa; (void)walked;
    if (is_write && va >= SP_VA && va < SP_VA + 0x40 && n_sp < MAX) {
        n_sp++;
        printf("[sp-w] off=%02llx %s b=%d val=%llx pc=%llx el=%d\n",
               (unsigned long long)(va - SP_VA), "W", bytes,
               (unsigned long long)val,
               (unsigned long long)E->pc, E->el & 3);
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
    E = e;
    M = armemu_machine_default(e);
    emu64_set_step_hook(e, hook, e);
    emu64_set_mem_hook(e, mem_cb, NULL);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx gpf=%d free=%d spw=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, n_gpf, n_free, n_sp);
    emu64_free(e);
    return 0;
}
