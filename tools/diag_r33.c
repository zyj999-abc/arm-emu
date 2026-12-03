/* diag_r33.c — r33：定位真实 busybox init 的 EL0 数据中止（SIGSEGV exitcode=0xb）。
 * 方法：step hook 盯 EL0 步进（环形 16 条）；当 EL 从 0 → 非 0（异常进入内核）
 * 时倾倒最近 EL0 现场与 far_el1/esr_el1 —— el0_da 路径内核读 FAR/ESR 前，
 * 模拟器 take_sync_abort 已填好这两个字段。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r33 tools/diag_r33.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"
#include "machine.h"

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

static armemu_machine *M;
static int prev_el = 1;
static unsigned long long el0_total;
static int dump_n;

struct { unsigned long long pc, x0, x8, x30, sp; } ring[32];
static int ring_i, ring_n;

static void hook(void *user) {
    armemu_machine_tick(M);
    emu64 *e = (emu64 *)user;
    if (prev_el == 0 && e->el != 0) {
        /* EL0 → 内核：异常/中断进入，倾倒现场（限 30 次防 I/O 淹没） */
        if (dump_n++ < 30) {
            fprintf(stderr, "[el0-exit %d] steps=%llu el->%d far=%llx esr=%llx\n",
                    dump_n, el0_total, e->el,
                    (unsigned long long)e->far_el1, (unsigned long long)e->esr_el1);
            for (int i = 0; i < ring_n; i++) {
                int k = (ring_i + i - ring_n + 64) % 32;
                fprintf(stderr, "  [el0 -%d] pc=%llx x0=%llx x8=%llx x30=%llx sp=%llx\n",
                        ring_n - i, (unsigned long long)ring[k].pc,
                        (unsigned long long)ring[k].x0, (unsigned long long)ring[k].x8,
                        (unsigned long long)ring[k].x30, (unsigned long long)ring[k].sp);
            }
        }
        prev_el = e->el;
        return;
    }
    if (e->el != 0) { prev_el = e->el; return; }
    prev_el = 0;
    /* 用户态地址段（busybox 入口 0x400640 等） */
    if (e->pc < 0x100000 || e->pc >= 0x80000000ull) return;
    if (el0_total < 2000000) {
        ring[ring_i].pc = e->pc; ring[ring_i].x0 = e->x[0];
        ring[ring_i].x8 = e->x[8]; ring[ring_i].x30 = e->x[30];
        ring[ring_i].sp = e->sp[0];
        ring_i = (ring_i + 1) % 32;
        if (ring_n < 32) ring_n++;
    }
    el0_total++;
}

int main(int argc, char **argv) {
    unsigned long long budget = argc > 1 ? strtoull(argv[1], 0, 0) : 30000000000ull;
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
    printf("\n[rc=%d err=%d pc=%llx el0_total=%llu]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc, el0_total);
    armemu_machine_free(M);
    emu64_free(e);
    return 0;
}
