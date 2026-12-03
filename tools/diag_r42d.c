/* diag_r42d.c — r42 探针 v4：每步扫描 x0-x30，抓污染值 0x600000420dbfc3
 * 第一次进入寄存器的 PC（计算它的指令），以及后续传播链。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r42d tools/diag_r42d.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

#define POLL 0x600000420dbfc3ull
#define POLLPROT 0x20000000000fc3ull
#define MAXHIT 12

static armemu_machine *M;
static int n_hit, n_phit;

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    /* 污染 prot 值诞生点扫描 */
    if (n_phit < MAXHIT && (e->el & 3) == 1) {
        for (int i = 0; i < 31; i++) {
            if (e->x[i] == POLLPROT) {
                n_phit++;
                printf("[prot-hit %d] pc=%llx x%d=%llx\n", n_phit,
                       (unsigned long long)e->pc, i, (unsigned long long)e->x[i]);
                break;
            }
        }
    }
    /* vm_pgprot_modify 两条 movk 执行后验证 x2/x4（正确值：
     * x2=0xFF9FFFFFFFFFFFE3, x4=0x60000000000C） */
    if (e->pc == 0xffff800008311fc0ull && n_hit < MAXHIT)
        printf("[movk-chk] x2=%llx (exp FF9FFFFFFFFFFFE3)\n",
               (unsigned long long)e->x[2]);
    if (e->pc == 0xffff800008311fccull && n_hit < MAXHIT)
        printf("[movk-chk] x4=%llx (exp 60000000000C)\n",
               (unsigned long long)e->x[4]);
    /* do_set_pte 0x8308f5c = orr x19,x1,x19,lsl#12 执行前抓输入 */
    if (e->pc == 0xffff800008308f5cull && n_hit < MAXHIT) {
        printf("[orr-pre] x1=%llx x19(pfn)=%llx\n",
               (unsigned long long)e->x[1], (unsigned long long)e->x[19]);
    }
    if (n_hit >= MAXHIT) return;
    if ((e->el & 3) != 1) return;
    for (int i = 0; i < 31; i++) {
        if (e->x[i] == POLL) {
            n_hit++;
            printf("[reg-hit %d] pc=%llx x%d=%llx\n", n_hit,
                   (unsigned long long)e->pc, i, (unsigned long long)e->x[i]);
            return;   /* 同一指令只记一条 */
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
    M = armemu_machine_default(e);
    emu64_set_step_hook(e, hook, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx hits=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, n_hit);
    emu64_free(e);
    return 0;
}
