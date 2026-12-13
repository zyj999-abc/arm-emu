/* diag_r50h.c — r50 ⑫：捕获 EL0 未定义指令现场（busybox applet exec SIGILL）
 * 在 EL0→EL1 同步异常向量入口快照 EC/ELR/FAR/ESR 与故障指令字。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r50h tools/diag_r50h.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static armemu_machine *M;
static long long n_undef, n_da, n_svc, n_other;
static int capn;
static int n_sp;

static uint32_t rd_user_insn(emu64 *e, uint64_t va) {
    uint64_t desc[4];
    if (armemu_dbg_walk_dump(e, va, desc) != 0) return 0;
    uint64_t pa = (desc[3] & 0xFFFFFFFFF000ull) | (va & 0xFFFull);
    if (pa + 4 > e->memsz) return 0;
    uint32_t w; memcpy(&w, e->mem + pa, 4);
    return w;
}

static void step_hook(void *user) {
    emu64 *e = (emu64 *)user;
    static int prev_el = 0;
    armemu_machine_tick(M);
    /* 新注入异常发生在 step() 失败的同一轮、take_sync_exception 之后，
     * hook 首次看到时 pc 已越过向量首指令；用 EL0→EL1 跳变检测。 */
    if ((e->el & 3) == 1 && n_sp < 8 &&
        (e->pc == 0xffff80000801e82cull || e->pc == 0xffff80000801e7f4ull ||
         e->pc == 0xffff80000801e7c8ull)) {
        printf("[SIGSETUP %d] pc=%llx x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx "
               "x20=%llx x25=%llx sp_el0=%llx\n", n_sp,
               (unsigned long long)e->pc, (unsigned long long)e->x[0],
               (unsigned long long)e->x[1], (unsigned long long)e->x[2],
               (unsigned long long)e->x[3], (unsigned long long)e->x[4],
               (unsigned long long)e->x[20], (unsigned long long)e->x[25],
               (unsigned long long)e->sp[0]);
        fflush(stdout);
        n_sp++;
    }
    int jumped = ((prev_el & 3) == 0) && ((e->el & 3) == 1);
    prev_el = e->el;
    if (!jumped) return;
    uint64_t ec = (e->esr_el1 >> 26) & 0x3F;
    if (ec == 0) {
        n_undef++;
        if (capn < 24) {
            uint32_t insn = rd_user_insn(e, e->elr_el[1]);
            printf("[EL0-UNDEF %d] elr=%llx insn=%08x far=%llx esr=%llx "
                   "x0=%llx x8=%llx\n",
                   capn, (unsigned long long)e->elr_el[1], insn,
                   (unsigned long long)e->far_el1,
                   (unsigned long long)e->esr_el1,
                   (unsigned long long)e->x[0], (unsigned long long)e->x[8]);
            fflush(stdout);
            capn++;
        }
    } else if (ec == 0x24) n_da++;
    else if (ec == 0x15) n_svc++;
    else n_other++;
}

int main(int argc, char **argv) {
    unsigned long long b = argc > 1 ? strtoull(argv[1], 0, 0) : 1500000000ull;
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    f = fopen(argc > 2 ? argv[2] : "build/rootfs.cpio.gz", "rb"); fseek(f, 0, SEEK_END); long isz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *ird = malloc(isz); if (fread(ird, 1, isz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    setbuf(stdout, NULL);
    M = armemu_machine_default(e);
    emu64_set_step_hook(e, step_hook, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    int rc = emu64_run(e, entry, b);
    printf("[END] rc=%d err=%d pc=%llx cur_insn=%08x el=%d sp0=%llx "
           "far=%llx esr=%llx elr1=%llx undef=%lld da=%lld svc=%lld other=%lld cap=%d\n",
           rc, e->last_err, (unsigned long long)e->pc, e->cur_insn,
           (int)(e->el & 3), (unsigned long long)e->sp[0],
           (unsigned long long)e->far_el1, (unsigned long long)e->esr_el1,
           (unsigned long long)e->elr_el[1], n_undef, n_da, n_svc, n_other, capn);
    printf("[ENDREGS]");
    for (int k = 0; k < 12; k++) printf(" x%d=%llx", k, (unsigned long long)e->x[k]);
    printf(" ttbr0=%llx ttbr1=%llx sp0=%llx\n",
           (unsigned long long)e->ttbr0_el1, (unsigned long long)e->ttbr1_el1,
           (unsigned long long)e->sp[0]);
    return 0;
}
