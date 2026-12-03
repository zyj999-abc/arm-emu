/* diag_r40b.c — r40 探针 B：用户匿名 fault 的内核处理路径 PC 轨迹。
 * 目标：4K anon fault 为何不走 page_add_new_anon_rmap（r39：全程仅 7 次
 * rmap 且全为 huge 形态）。盯法：EL0→EL1 同步中止（far<2^40 用户 VA，
 * EC∈{0x21,0x24,0x25}）开窗口，窗口内记录：
 *   - 命中的关键符号（__handle_mm_fault / __set_pte_at / rmap /
 *     get_page_from_freelist / __free_one_page / do_huge_pmd_anonymous_page）
 *     及命中时刻 x0/x1；
 *   - 窗口结束（回 EL0）时打印 far/esr + 关键符号命中表 + 关键 PC 之间的
 *     第一层 bl 链（窗口内全部 pc 中落于 fault 区域 [0x8307000,0x837a000]
 *     的去重前 64 个）。
 * 限容：窗口 16 个，输出每窗 < 100 行。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r40b tools/diag_r40b.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

#define HM      0xffff800008309b20ull /* __handle_mm_fault */
#define SPTA    0xffff800008304250ull /* __set_pte_at.constprop.0 */
#define RMAP    0xffff800008320a10ull /* page_add_new_anon_rmap */
#define GPF     0xffff8000083312b4ull /* get_page_from_freelist */
#define HUGE    0xffff800008378f50ull /* do_huge_pmd_anonymous_page */
#define LO      0xffff800008307000ull /* fault 区域下界（含 do_wp_page） */
#define HI      0xffff80000837a000ull /* fault 区域上界 */

static emu64 *E;
static armemu_machine *M;
static int prev_el = 1;
static int win = 0, cap = 0;
static uint64_t far0, esr0;
static int n_hits;
#define MAXW 16

static const struct { uint64_t a; const char *n; } SYM[] = {
    { HM, "handle_mm_fault" }, { SPTA, "set_pte_at" }, { RMAP, "anon_rmap" },
    { GPF, "gpf" }, { HUGE, "huge_anon" },
};
static int hit[8];
static uint64_t hitx0[8], hitx1[8];

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    int el = e->el & 3;
    if (prev_el == 0 && el == 1) {
        /* EL0→EL1：判断是否同步数据/取指中止 */
        far0 = e->far_el1; esr0 = e->esr_el1;
        unsigned ec = (esr0 >> 26) & 0x3f;
        if ((ec == 0x21 || ec == 0x24 || ec == 0x25) && far0 < 0x10000000000ull
            && win < MAXW) {
            win++; cap = 1; n_hits = 0;
            memset(hit, 0, sizeof hit);
            printf("[win %d] far=%llx esr=%llx EC=%x IL=%x ISS=%llx\n",
                   win, (unsigned long long)far0, (unsigned long long)esr0, ec,
                   (esr0 & 0x40000000) ? 1 : 0, (unsigned long long)(esr0 & 0x1ffffff));
        }
    }
    if (cap && el == 1) {
        for (unsigned i = 0; i < sizeof SYM / sizeof SYM[0]; i++)
            if (e->pc == SYM[i].a && !hit[i]) {
                hit[i] = 1;
                if (n_hits < 32) {
                    hitx0[n_hits] = e->x[0]; hitx1[n_hits] = e->x[1];
                    printf("  hit %s pc=%llx x0=%llx x1=%llx lr=%llx\n", SYM[i].n,
                           (unsigned long long)e->pc, (unsigned long long)e->x[0],
                           (unsigned long long)e->x[1], (unsigned long long)e->x[30]);
                }
                n_hits++;
            }
        if (e->pc == RMAP && n_hits < 32)
            printf("  rmap-arg page=%llx vma=%llx addr=%llx compound=%llx\n",
                   (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                   (unsigned long long)e->x[2], (unsigned long long)e->x[3]);
    }
    if (cap && el == 0) {
        cap = 0;
        printf("[win %d close] far=%llx hits=%d |", win,
               (unsigned long long)far0, n_hits);
        for (unsigned i = 0; i < sizeof SYM / sizeof SYM[0]; i++)
            if (hit[i]) printf(" %s", SYM[i].n);
        printf("\n");
    }
    prev_el = el;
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
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx windows=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, win);
    emu64_free(e);
    return 0;
}
