/* t_r44b.c — 复现 test_simd_ldst_regoff 序列，逐步打印现场。
 * 编译：clang -g -O1 -I core -o build/t_r44b tools/t_r44b.c */
#include <stdio.h>
#include "arm64.c"

int main(void) {
    emu64 *e = emu64_new(0x44000000);
    uint32_t prog[] = {
        0xD2810221,   /* movz x1, #0x8100 (LDR宽立即数由测试 helper 生成，此处手工对拍) */
        0xD2800023,   /* movz x3, #0x10 */
        0xD2800B44,   /* movz x4, #0x5A */
        0x4E010C80,   /* dup v0.16b, w4 */
        0x3CA36820,   /* str q0,[x1,x3] */
        0xD65F03C0,   /* ret（停点用） */
    };
    memcpy(e->mem + 0x1000, prog, sizeof(prog));
    e->pc = 0x1000;
    while (e->pc != 0x1000 + 5 * 4) {
        int r = step(e);
        printf("pc=%llx r=%d err=%d x1=%llx x3=%llx\n",
               (unsigned long long)e->pc, r, e->last_err,
               (unsigned long long)e->x[1], (unsigned long long)e->x[3]);
        if (r != 0) break;
    }
    printf("mem@0x8110=%02x mem@0x8100=%02x x0=%llx\n",
           e->mem[0x8110], e->mem[0x8100], (unsigned long long)e->x[0]);
    emu64_free(e);
    return 0;
}
