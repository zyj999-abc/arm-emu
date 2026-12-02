/* t_movk.c — 最小复现：aarch64_insn_gen_nop 的构造序列
 *   movz w0, #0x201f            (0x528403E0)
 *   movk w0, #0xd503, lsl #16   (0x72BAA060，内核实测编码)
 *   ret                         (0xD65F03C0)
 * 期望 x0 = 0xD503201F。
 */
#include <stdio.h>
#include "arm64.h"

int main(void) {
    emu64 *e = emu64_new(0x10000);
    uint32_t code[] = { 0x528403E0u, 0x72BAA060u, 0xD65F03C0u };
    emu64_load(e, (uint8_t *)code, sizeof code, 0);
    for (int i = 0; i < 3; i++) {
        int rc = emu64_run(e, emu64_pc(e), 1);
        printf("step%d rc=%d err=%d pc=%llx x0=%llx\n", i, rc,
               emu64_last_error(e), (unsigned long long)emu64_pc(e),
               (unsigned long long)emu64_reg(e, 0));
    }
    printf("%s\n", emu64_reg(e, 0) == 0xd503201full ? "PASS" : "FAIL");
    return emu64_reg(e, 0) == 0xd503201full ? 0 : 1;
}
