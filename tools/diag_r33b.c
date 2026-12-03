/* diag_r33b.c — r33 第二版探针：全程统计 EL0 步进，记录每次 EL0→EL1 退出的
 * EC(x8)/far/esr/x0/x30 与最近 8 条 EL0 指令——定位 busybox init 卡点。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r33b tools/diag_r33b.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

static armemu_machine *M;
static int prev_el = 1;
static unsigned long long el0_total, exits, dump_n;

/* r34：EL1 PC 直方图（定位自旋点）——超过 dump 预算后内核仍不回 EL0 时采样 */
#define HIST_N 24
static unsigned long long hist_pc[HIST_N], hist_n[HIST_N];
static int hist_i;
static void hist_add(unsigned long long pc) {
    for (int i = 0; i < HIST_N; i++)
        if (hist_n[i] && hist_pc[i] == pc) { hist_n[i]++; return; }
    hist_i = (hist_i + 1) % HIST_N;
    hist_pc[hist_i] = pc;
    hist_n[hist_i] = 1;
}

struct { unsigned long long pc, x0, x8, x30; } ring[8];
static int ring_i, ring_n;

static void hook(void *user) {
    armemu_machine_tick(M);
    emu64 *e = (emu64 *)user;
    if (prev_el == 0 && e->el != 0) {
        exits++;
        if (dump_n++ < 100) {
            fprintf(stderr, "[exit %llu] pc=%llx far=%llx esr=%llx x0=%llx x8=%llx x30=%llx\n",
                    exits, (unsigned long long)e->pc,
                    (unsigned long long)e->far_el1, (unsigned long long)e->esr_el1,
                    (unsigned long long)e->x[0], (unsigned long long)e->x[8],
                    (unsigned long long)e->x[30]);
        }
        prev_el = e->el;
        return;
    }
    if (e->el != 0) {
        prev_el = e->el;
        /* 自旋采样：超过 dump 预算后的 EL1 pc 全量入直方图 */
        if (exits > 5) hist_add(e->pc);
        return;
    }
    prev_el = 0;
    if (e->pc < 0x100000 || e->pc >= 0x80000000ull) return;
    if (el0_total < 1000000) {
        ring[ring_i].pc = e->pc; ring[ring_i].x0 = e->x[0];
        ring[ring_i].x8 = e->x[8]; ring[ring_i].x30 = e->x[30];
        ring_i = (ring_i + 1) % 8;
        if (ring_n < 8) ring_n++;
    }
    el0_total++;
}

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
    if (!M) { printf("machine alloc failed\n"); return 1; }
    emu64_set_step_hook(e, hook, e);
    unsigned long long entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx el0_total=%llu exits=%llu]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc, el0_total, exits);
    for (int i = 0; i < HIST_N; i++)
        if (hist_n[i])
            fprintf(stderr, "[spin %llx] %llu\n",
                    (unsigned long long)hist_pc[i], hist_n[i]);
    armemu_machine_free(M);
    emu64_free(e);
    return 0;
}
