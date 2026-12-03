/* t_r44.c — 直接驱动 step() 喂 0x3CA36800（str q0,[x0,x3]），定位落点块与 x0 副作用。
 * 编译：clang -g -O1 -I core -o build/t_r44 tools/t_r44.c */
#include <stdio.h>
#include "arm64.c"

int main(void) {
    emu64 *e = emu64_new(0x100000);
    /* MMU 关（恒等翻译）：pc=0x100 放被测指令 */
    *(uint32_t *)(e->mem + 0x100) = 0x3CA36800;   /* str q0,[x0,x3] */
    /* 预置：q0 = 0x5A 模式，x0=0x1000，x3=8 */
    e->pc = 0x100;
    rd_w(e, 0, 0x1000);
    rd_w(e, 3, 8);
    memset(e->fregs[0], 0x5A, 16);
    int r = step(e);
    printf("step=%d err=%d x0=%llx x3=%llx mem@1008=%02x mem@1000=%02x\n",
           r, e->last_err, (unsigned long long)e->x[0],
           (unsigned long long)e->x[3],
           e->mem[0x1008], e->mem[0x1000]);
    printf("pc=%llx (期望 0x104)\n", (unsigned long long)e->pc);
    emu64_free(e);
    return 0;
}
