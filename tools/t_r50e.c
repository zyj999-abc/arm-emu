/* t_r50e.c — r50 最小隔离：stp x6, xzr, [sp,#-0x10]! 前变址写回 + 回读 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "arm64_internal.h"

static void emit(unsigned char *b, int *n, uint32_t w) {
    b[(*n)++] = w; b[(*n)++] = w >> 8; b[(*n)++] = w >> 16; b[(*n)++] = w >> 24;
}

int main(void) {
    emu64 *e = emu64_new(1u << 20);
    unsigned char buf[64]; int n = 0;
    emit(buf, &n, 0x528000C0u);   /* mov w0, #6 */
    emit(buf, &n, 0xA9BF7BFCu);   /* stp x6, xzr, [sp,#-0x10]! */
    emit(buf, &n, 0xA9BF7BFCu);   /* stp x6, xzr, [sp,#-0x10]! */
    emit(buf, &n, 0xD4000001u);   /* hlt */
    emu64_load(e, buf, n, 0x1000);
    e->sp[0] = 0xF000;
    printf("pre: sp=%llx\n", (unsigned long long)e->sp[0]);
    int rc = emu64_run(e, 0x1000, 100000);
    printf("rc=%d err=%d pc=%llx post: sp=%llx\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc, (unsigned long long)e->sp[0]);
    printf("mem[0xEF00..0xF00F]:");
    for (int i = 0; i < 16; i++) printf(" %02x", e->mem[0xEF00 + i]);
    printf("\n");
    emu64_free(e);
    return 0;
}
