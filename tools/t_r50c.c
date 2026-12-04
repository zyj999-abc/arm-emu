/* t_r50c.c — r50 最小隔离：str x3×2 → ldur q0 → stur q0 回存，验证 16B 装载保真 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "arm64_internal.h"

static void emit(unsigned char *b, int *n, uint32_t w) {
    b[(*n)++] = w; b[(*n)++] = w >> 8; b[(*n)++] = w >> 16; b[(*n)++] = w >> 24;
}
static uint32_t movz(int sf, int rd, uint32_t imm16, int hw) {
    return (sf ? 0xD2800000u : 0x52800000u) | (hw << 21) | (imm16 << 5) | rd;
}
static uint32_t movk(int sf, int rd, uint32_t imm16, int hw) {
    return (sf ? 0xF2800000u : 0x72800000u) | (hw << 21) | (imm16 << 5) | rd;
}
static uint32_t str_x(int rt, int rn, uint32_t off) {
    return 0xF9000000u | ((off / 8) << 10) | (rn << 5) | rt;
}

int main(void) {
    emu64 *e = emu64_new(1u << 20);
    unsigned char buf[4096]; int n = 0;
    emit(buf, &n, movz(1, 1, 0x8000, 0));
    emit(buf, &n, movz(1, 3, 0xFF01, 0));
    emit(buf, &n, movk(1, 3, 0x0200, 1));
    emit(buf, &n, movk(1, 3, 0x7F80, 2));
    emit(buf, &n, movk(1, 3, 0x0180, 3));
    emit(buf, &n, str_x(3, 1, 0));
    emit(buf, &n, str_x(3, 1, 8));
    emit(buf, &n, 0x3CC00020u);             /* ldur q0,[x1] */
    emit(buf, &n, 0x3C820020u);             /* stur q0,[x1,#32] */
    emit(buf, &n, 0xD2800300u);
    emit(buf, &n, 0xD4000001u);
    emu64_load(e, buf, n, 0x1000);
    int rc = emu64_run(e, 0x1000, 1000000);
    printf("rc=%d err=%d\n", rc, emu64_last_error(e));
    printf("src mem  = %016llx %016llx\n",
           (unsigned long long)*(uint64_t *)(e->mem + 0x8000),
           (unsigned long long)*(uint64_t *)(e->mem + 0x8008));
    printf("roundtrip= %016llx %016llx\n",
           (unsigned long long)*(uint64_t *)(e->mem + 0x8020),
           (unsigned long long)*(uint64_t *)(e->mem + 0x8028));
    printf("fregs[0]:");
    for (int i = 0; i < 16; i++) printf(" %02x", e->fregs[0][i]);
    printf("\n");
    emu64_free(e);
    return 0;
}
