/* diag_r45.c — 抓 r45 boot halt（rc=0 无 panic）前的 SVC 全现场：
 * 记录所有 SVC（EL1/EL0、imm16、x0、pc、el），验证 semihost SYS_EXIT 白名单后
 * 仍是谁在停机。编译：clang -g -O1 -I core -I tools -o build/diag_r45 tools/diag_r45.c \
 *       core/arm64.c core/machine.c core/boot.c */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static armemu_machine *M;
static long long budget;
static int n_svc;
static struct { uint64_t pc, x0, x8, el; uint32_t insn; } rec[32];
/* 环形缓冲：最后 16 步全量现场（任意 EL/PC），停机时回放 */
static struct { uint64_t pc, x0, el; } ring[16];
static int ri, ring_n;

static void step_hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    ring[ri].pc = e->pc; ring[ri].x0 = e->x[0]; ring[ri].el = e->el & 3;
    ri = (ri + 1) & 15; if (ring_n < 16) ring_n++;
    if (e->pc >= 0x44000000ull) { budget++; return; } /* 内核 VA/停机态不解引用 */
    uint32_t insn = *(uint32_t *)(e->mem + e->pc);
    if ((insn & 0xFFE0001Fu) == 0xD4000001u && n_svc < 32) { /* SVC #imm */
        rec[n_svc].pc = e->pc; rec[n_svc].x0 = e->x[0];
        rec[n_svc].x8 = e->x[8]; rec[n_svc].el = e->el & 3;
        rec[n_svc].insn = insn;
        n_svc++;
    }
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
    for (int i = 0; i < n_svc; i++)
        printf("[svc %d] pc=%llx el=%d imm=%04x x0=%llx x8=%llx\n", i,
               (unsigned long long)rec[i].pc, (int)rec[i].el,
               (rec[i].insn >> 5) & 0xFFFF, (unsigned long long)rec[i].x0,
               (unsigned long long)rec[i].x8);
    printf("[ring] last %d steps before end:\n", ring_n);
    for (int i = 0; i < ring_n; i++) {
        int idx = (ri + i) & 15;
        printf("[ring %d] pc=%llx el=%d x0=%llx\n", i,
               (unsigned long long)ring[idx].pc, (int)ring[idx].el,
               (unsigned long long)ring[idx].x0);
    }
    emu64_free(e);
    return 0;
}
