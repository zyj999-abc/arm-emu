/* diag_r32.c — r32：盯 init（EL0）前 400 步寄存器现场，确认 dup3/write
 * 系统调用的返回值（x0）。r31 实测：init 存活于 pause 附近（pc=0x100101C），
 * 但 UART trace 无 pl011_start_tx 的 IMSC|=TXIM 写——write 未到达 tty 层。
 * 本探针在 step hook（每步后调用）里记录 EL0 步进：
 *   - init 用户指令很少，dup3/write/pause 全走 svc；
 *   - svc 后内核 ERET 回 EL0 时 x0 即 syscall 返回值；
 *   - 设备模型计时改走 armemu_machine_tick（公共接口，链式 hook）。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r32 tools/diag_r32.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

static armemu_machine *M;
static unsigned el0_steps;

static void hook(void *user) {
    armemu_machine_tick(M);
    emu64 *e = (emu64 *)user;
    if (e->el != 0) return;
    if (el0_steps++ >= 400) return;
    /* 打印每个 EL0 步进：pc/x0/x1/x2/x8/x30/sp——svc 前后连看即知返回值 */
    fprintf(stderr, "[el0 %3u] pc=%llx x0=%llx x1=%llx x2=%llx x8=%llx x30=%llx sp=%llx\n",
            el0_steps, (unsigned long long)e->pc, (unsigned long long)e->x[0],
            (unsigned long long)e->x[1], (unsigned long long)e->x[2],
            (unsigned long long)e->x[8], (unsigned long long)e->x[30],
            (unsigned long long)e->sp_el0);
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
    printf("\n[rc=%d err=%d pc=%llx el0_steps=%u]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc, el0_steps);
    armemu_machine_free(M);
    emu64_free(e);
    return 0;
}
