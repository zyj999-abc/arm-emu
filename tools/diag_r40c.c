/* diag_r40c.c — r40 探针 C：brk 匿名 fault 窗口全 PC 轨迹。
 * r40b 实证 win5（far=1a2c8020）：handle_mm_fault→gpf→set_pte_at（无 rmap）。
 * 反汇编显示 6.1 do_anonymous_page 只读 fault 走零页路径（b 0x830a91c 绕过
 * rmap，属正常）；本探针抓窗口内全部 PC（cap 512）确定实际基本块链，并在
 * set_pte_at 入口抓 x22/x23（entry PTE 与页保护位）。
 * 另盯 [sp-w]（帧 0x41f73000 struct page 写入）与 gpf 返回值（x0=page*，
 * 抓 0x41f73000 帧 struct page=0xfffffc000007c8c0 的分配时刻）。
 * 限容：窗口 8 个 × 512 PC。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r40c tools/diag_r40c.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

#define HM      0xffff800008309b20ull
#define SPTA    0xffff800008304250ull
#define RMAP    0xffff800008320a10ull
#define GPF     0xffff8000083312b4ull
#define LO      0xffff800008304000ull
#define HI      0xffff80000837a000ull
#define SP_VA   0xfffffc000007c8c0ull

static emu64 *E;
static armemu_machine *M;
static int prev_el = 1;
static int win, cap, n_pc, n_spta;
static uint64_t far0;
static uint64_t pcs[512];
#define MAXW 8
static int in_gpf;
static uint64_t gpf_lr;
static int n_spw, n_gpfhit;

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    int el = e->el & 3;
    if (e->pc == GPF) { in_gpf = 1; gpf_lr = e->x[30]; }
    else if (in_gpf && e->pc == gpf_lr) {
        in_gpf = 0;
        if (e->x[0] == SP_VA && n_gpfhit++ < 4)
            printf("[GPF-HIT-FRAME] page=%llx lr=%llx pc=%llx\n",
                   (unsigned long long)e->x[0], (unsigned long long)gpf_lr,
                   (unsigned long long)e->pc);
    }
    if (prev_el == 0 && el == 1) {
        unsigned ec = (e->esr_el1 >> 26) & 0x3f;
        if ((ec == 0x21 || ec == 0x24 || ec == 0x25) && e->far_el1 < 0x10000000000ull
            && win < MAXW) {
            win++; cap = 1; n_pc = 0;
            far0 = e->far_el1;
            printf("[win %d] far=%llx esr=%llx\n", win, (unsigned long long)far0,
                   (unsigned long long)e->esr_el1);
        }
    }
    if (cap && el == 1) {
        if (n_pc < 512) pcs[n_pc++] = e->pc;
        if (e->pc == SPTA && n_spta++ < 8)
            printf("  [set_pte] x0=%llx x1=%llx(entry) x2=%llx x3=%llx lr=%llx\n",
                   (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                   (unsigned long long)e->x[2], (unsigned long long)e->x[3],
                   (unsigned long long)e->x[30]);
        if (e->pc == RMAP && n_spta < 8)
            printf("  [rmap-REACHED] page=%llx addr=%llx\n",
                   (unsigned long long)e->x[0], (unsigned long long)e->x[2]);
    }
    if (cap && el == 0) {
        cap = 0;
        printf("  [trace] n=%d:", n_pc);
        for (int i = 0; i < n_pc; i++) {
            if (!(i & 7)) printf("\n    ");
            /* 打印去前缀的短形式，压缩输出 */
            printf(" %llx", (unsigned long long)pcs[i]);
        }
        printf("\n");
    }
    prev_el = el;
}

static void mem_cb(void *user, unsigned long va, unsigned long pa,
                   int bytes, unsigned long val, int is_write, int walked) {
    (void)user; (void)pa; (void)walked;
    if (is_write && va >= SP_VA && va < SP_VA + 0x40 && n_spw < 64) {
        n_spw++;
        printf("[sp-w] off=%02llx b=%d val=%llx pc=%llx el=%d\n",
               (unsigned long long)(va - SP_VA), bytes, (unsigned long long)val,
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
    printf("\n[rc=%d err=%d pc=%llx windows=%d spw=%d gpfhit=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, win, n_spw, n_gpfhit);
    emu64_free(e);
    return 0;
}
