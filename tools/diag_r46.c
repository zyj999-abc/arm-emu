/* diag_r46.c — el0_da 取证探针：复现完整 boot，配合 core 侧 [el0-da] 限容
 * 诊断（take_sync_abort 补记故障指令字 insn + ec/fsc/wnr + far），一次拿到
 * init SIGSEGV 的用户态指令与访存地址（r45 缺口：far/elr 未被捕获）。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r46 tools/diag_r46.c \
 *       core/arm64.c core/machine.c core/boot.c */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static armemu_machine *M;
static long long budget;
/* 环形缓冲：最后 32 步全量现场（任意 EL/PC），停机时回放 */
static struct { uint64_t pc, x0, sp, el; } ring[32];
static int ri, ring_n;

static void step_hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    ring[ri].pc = e->pc; ring[ri].x0 = e->x[0]; ring[ri].sp = e->sp[0];
    ring[ri].el = e->el & 3;
    ri = (ri + 1) & 31; if (ring_n < 32) ring_n++;
    budget++;
}

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

int main(int argc, char **argv) {
    unsigned long long b = argc > 1 ? strtoull(argv[1], 0, 0) : 3000000000ull;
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
    emu64_set_step_hook(e, step_hook, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, b);
    printf("\n[rc=%d err=%d pc=%llx el=%d halted=%d budget>=%lld]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc, (int)(e->el & 3), e->halted, budget);
    printf("[ring] last %d steps before end:\n", ring_n);
    for (int i = 0; i < ring_n; i++) {
        int idx = (ri + i) & 31;
        printf("[ring %d] pc=%llx el=%d x0=%llx sp=%llx\n", i,
               (unsigned long long)ring[idx].pc, (int)ring[idx].el,
               (unsigned long long)ring[idx].x0, (unsigned long long)ring[idx].sp);
    }
    emu64_free(e);
    return 0;
}
