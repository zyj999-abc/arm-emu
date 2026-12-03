/* diag_r32b.c — r32：盯 init svc 期间内核 EL1 指令流。
 * r32a 实测：init 的 dup3/write/pause 全部“原样返回”（x0 不变、pause 不阻塞），
 * write 未到达 tty 层——怀疑内核 el0_svc 路径没有真正执行 syscall 或返回值
 * 写入路径有缺。本探针在两个窗口记录 EL1 (pc,x0,sp)：
 *   窗口A：EL0 pc==0x1000010（dup3#1 svc 完）.. pc==0x1000020（dup3#2 svc 完）
 *   窗口B：EL0 pc==0x1000034（write svc 完）.. pc==0x1000038（pause 前进一步）
 * 到窗口终点即 dump 全部记录并退出（emulation 停机）。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r32b tools/diag_r32b.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

static armemu_machine *M;

#define MAXR 6000
static struct { uint64_t pc, x0, sp, elr, spsr; } recs[MAXR];
static int nrec;
static int in_win;              /* 0=无, A=1, B=2 */
static int done_a, done_b;

static void dump(int win) {
    fprintf(stderr, "==== 窗口%c EL1 流（%d 条）====\n", win == 1 ? 'A' : 'B', nrec);
    for (int i = 0; i < nrec; i++)
        fprintf(stderr, "  [%4d] pc=%llx x0=%llx sp=%llx elr_el1=%llx spsr=%llx\n",
                i, (unsigned long long)recs[i].pc, (unsigned long long)recs[i].x0,
                (unsigned long long)recs[i].sp, (unsigned long long)recs[i].elr,
                (unsigned long long)recs[i].spsr);
    nrec = 0;
}

static void hook(void *user) {
    armemu_machine_tick(M);
    emu64 *e = (emu64 *)user;
    if (e->el == 0) {
        if (in_win == 1 && e->pc == 0x1000020) { in_win = 0; dump(1); done_a = 1; }
        if (in_win == 2 && e->pc == 0x1000038) { in_win = 0; dump(2); done_b = 1; }
        if (!in_win && e->pc == 0x1000010 && !done_a) in_win = 1;
        else if (!in_win && e->pc == 0x1000034 && !done_b) in_win = 2;
        if (done_a && done_b) {
            printf("\n[diag_r32b] 两窗口取毕，停机\n");
            e->halted = 1;
        }
        return;
    }
    if (!in_win || nrec >= MAXR) return;
    recs[nrec].pc = e->pc; recs[nrec].x0 = e->x[0]; recs[nrec].sp = e->sp[1];
    recs[nrec].elr = e->elr_el[1]; recs[nrec].spsr = e->spsr_el[1];
    nrec++;
}

int main(int argc, char **argv) {
    unsigned long long budget = 30000000000ull;
    if (argc > 1) budget = strtoull(argv[1], 0, 0);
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
    emu64_on_output(e, out_cb, NULL);
    M = armemu_machine_default(e);
    if (!M) { printf("machine alloc failed\n"); return 1; }
    emu64_set_step_hook(e, hook, e);
    unsigned long long entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx done_a=%d done_b=%d]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc, done_a, done_b);
    armemu_machine_free(M);
    emu64_free(e);
    return 0;
}
