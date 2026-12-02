/* diag_r30.c — r30：确认 init 的 write syscall 行为（EBADF / 挂起 / EAGAIN）。
 * 复用 r28 引导流程 + 挂载默认设备模型（CLI boot 同构），配合
 * ARMEMU_UART_TRACE=1 的 UART MMIO trace 观测：
 *  - 内核 tty 层是否把 init 的字符写入 DR（区分上游 EBADF/阻塞 vs TX 中断等待）；
 *  - 是否写 IMSC 使能 TXIM(bit5)、写 ICR 清 TXRIS。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r30 tools/diag_r30.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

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
    armemu_machine *m = armemu_machine_default(e);
    if (!m) { printf("machine alloc failed\n"); return 1; }
    unsigned long long entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    armemu_machine_free(m);
    emu64_free(e);
    return 0;
}
