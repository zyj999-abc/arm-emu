/* diag_r38.c — r38 探针：页别名（va=0x32b174b8 匿名页 → pa=0x41f73400
 * busybox .data 物理页）。目标：
 *   1. step hook 逐条监测 mmu_walk(va=0x32b174b8)：首次由 fail→ok 时
 *      打印 pc/el/sp + 四级描述符（armemu_dbg_walk_dump）+ 各级表 PA
 *      （手动重算），定位 PTE 建在哪一级、物理页从何而来；
 *   2. mem hook 盯 PA∈[0x41f73400,0x41f73500)（别名页）任意写：
 *      打印 va/pc/val，并统计映射到该 PA 页的「不同 VA 页」数量（别名证据）；
 *   3. PTE 表 PA 已知后，盯对该 PTE 的写入（set_pte 现场打印 pc/el）。
 * 对照：同窗口 dump .data 全局 va=0x5f84c0 的描述符。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r38 tools/diag_r38.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "arm64_internal.h"
#include "machine.h"

#define ANON_VA   0x32b174b8ull
#define DATA_VA   0x5f84c0ull
#define ALIAS_LO  0x41f73400ull
#define ALIAS_HI  0x41f73500ull

static emu64 *E;
static int walked_before = -1;      /* -1 未采样 */
static int alias_pages[64];         /* 不同 VA 页（va>>12）去重 */
static int n_alias, w_hits, pte_hits;
#define WMAX 64

/* 手动重算各级表 PA（复刻 mmu_walk 的下钻，便于盯 set_pte） */
static void table_chain(emu64 *e, uint64_t va, uint64_t tab[4]) {
    uint64_t table = ((va >> 48) ? e->ttbr1_el1 : e->ttbr0_el1) & 0xFFFFFFFFF000ull;
    static const int shifts[4] = {39, 30, 21, 12};
    for (int lvl = 0; lvl < 4; lvl++) {
        tab[lvl] = table + ((va >> shifts[lvl]) & 0x1FF) * 8;
        uint64_t desc;
        if (lvl == 3) break;
        if (tab[lvl] + 8 > e->memsz) break;
        memcpy(&desc, e->mem + tab[lvl], 8);
        if (!(desc & 1) || !(desc & 2)) break;
        table = desc & 0x0000FFFFFFFFF000ull;
    }
}

static void dump_desc(const char *tag, uint64_t va) {
    uint64_t d[4], tab[4] = {0};
    int rc = armemu_dbg_walk_dump(E, va, d);
    printf("[%s] va=%llx walk=%s ttbr0=%llx\n", tag, (unsigned long long)va,
           rc == 0 ? "ok" : "fail", (unsigned long long)E->ttbr0_el1);
    table_chain(E, va, tab);
    for (int i = 0; i < 4; i++)
        printf("   L%d tab=%llx desc=%llx\n", i,
               (unsigned long long)tab[i], (unsigned long long)d[i]);
    if (rc == 0) {
        uint64_t pa = d[3] & 0xFFFFFFFFF000ull | (va & 0xFFF);
        printf("   leaf pa=%llx  mem@pa+0xc0=%llx\n",
               (unsigned long long)pa,
               pa + 0xc0 < E->memsz ? (unsigned long long)*(uint64_t *)(E->mem + (pa & ~0xfffull) + 0xc0) : 0);
    }
}

static void mem_cb(void *user, unsigned long va, unsigned long pa,
                   int bytes, unsigned long val, int is_write, int walked) {
    (void)user; (void)walked;
    if (!is_write) return;
    if (pa + (unsigned long)bytes > ALIAS_LO && pa < ALIAS_HI) {
        w_hits++;
        uint64_t vp = va >> 12;
        int seen = 0;
        for (int i = 0; i < n_alias; i++) if (alias_pages[i] == (int)(vp & 0x7fffffff)) seen = 1;
        if (!seen && n_alias < 64) {
            alias_pages[n_alias++] = (int)(vp & 0x7fffffff);
            printf("[ALIAS-PAGE #%d] va=%llx pa=%llx bytes=%d val=%llx pc=%llx el=%d\n",
                   n_alias, (unsigned long long)va, (unsigned long long)pa, bytes,
                   (unsigned long long)val, (unsigned long long)E->pc, E->el);
        } else if (w_hits <= WMAX) {
            printf("[AW] va=%llx pa=%llx bytes=%d val=%llx pc=%llx el=%d\n",
                   (unsigned long long)va, (unsigned long long)pa, bytes,
                   (unsigned long long)val, (unsigned long long)E->pc, E->el);
        }
    }
}

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    uint64_t d[4];
    int rc = armemu_dbg_walk_dump(e, ANON_VA, d);
    int ok = (rc == 0);
    if (walked_before == -1 || ok != (walked_before == 1)) {
        walked_before = ok ? 1 : 0;
        if (ok) {
            printf("[PTE-READY] pc=%llx el=%d sp=%llx ttbr0=%llx\n",
                   (unsigned long long)e->pc, e->el, (unsigned long long)e->sp[0],
                   (unsigned long long)e->ttbr0_el1);
            dump_desc("anon", ANON_VA);
            dump_desc("data", DATA_VA);
        }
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
    emu64_set_step_hook(e, hook, e);
    emu64_set_mem_hook(e, mem_cb, NULL);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx alias_pages=%d w_hits=%d pte_hits=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, n_alias, w_hits, pte_hits);
    emu64_free(e);
    return 0;
}
