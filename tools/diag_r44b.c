/* diag_r44b.c — 抓 boot halt（rc=0 无 panic）前最后几条 EL1 SVC 现场：
 * 验证「内核 syscall x0 恰为 0x18 被误判 semihost SYS_EXIT」假设。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r44b tools/diag_r44b.c \
 *       core/arm64.c core/machine.c core/boot.c */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static armemu_machine *M;
static long long budget;
static int n_svc;
static struct { uint64_t pc, x0, x8, insn; } rec[16];

static void step_hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    if ((e->el & 3) == 1 && e->pc < 0x44000000ull) {
        uint32_t insn = *(uint32_t *)(e->mem + e->pc);
        if ((insn & 0xFFE0001Fu) == 0xD4000000u && n_svc < 16) { /* SVC 族 */
            rec[n_svc].pc = e->pc; rec[n_svc].x0 = e->x[0];
            rec[n_svc].x8 = e->x[8]; rec[n_svc].insn = insn;
            n_svc++;
        }
    }
    budget++;
}

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

int main(int argc, char **argv) {
    unsigned long long b = argc > 1 ? strtoull(argv[1], 0, 0) : 30000000000ull;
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
    printf("\n[rc=%d err=%d pc=%llx halted?]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    for (int i = 0; i < n_svc; i++)
        printf("[svc %d] pc=%llx x0=%llx x8=%llx insn=%08x\n", i,
               (unsigned long long)rec[i].pc, (unsigned long long)rec[i].x0,
               (unsigned long long)rec[i].x8, rec[i].insn);
    emu64_free(e);
    return 0;
}
