/* t_r50.c — r50 USHL 失败定位微型直驱（复刻 test_simd_ushl_sshl 程序，dump 实际寄存器） */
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
static uint32_t ldr_x(int rt, int rn, uint32_t off) {
    return 0xF9400000u | ((off / 8) << 10) | (rn << 5) | rt;
}

int main(void) {
    emu64 *e = emu64_new(1u << 20);
    unsigned char buf[4096]; int n = 0;
    emit(buf, &n, movz(1, 1, 0x8000, 0));
    emit(buf, &n, movz(1, 3, 0x7F80, 0));
    emit(buf, &n, movk(1, 3, 0xFF01, 1));
    emit(buf, &n, movk(1, 3, 0x0240, 2));
    emit(buf, &n, movk(1, 3, 0x0180, 3));
    emit(buf, &n, str_x(3, 1, 0));
    emit(buf, &n, str_x(3, 1, 8));
    emit(buf, &n, 0x3CC00020u);             /* ldur q0,[x1] */
    emit(buf, &n, movz(1, 3, 0x0202, 0));
    emit(buf, &n, movk(1, 3, 0xFF08, 1));
    emit(buf, &n, movk(1, 3, 0x0080, 2));
    emit(buf, &n, movk(1, 3, 0x0181, 3));
    emit(buf, &n, str_x(3, 1, 0));
    emit(buf, &n, movz(1, 4, 0, 0));
    emit(buf, &n, str_x(4, 1, 8));
    emit(buf, &n, 0x3CC00021u);             /* ldur q1,[x1] */
    emit(buf, &n, 0x4E214403u);             /* sshl v3.16b,v0.16b,v1.16b */
    emit(buf, &n, 0x3C810023u);             /* stur q3,[x1,#16] */
    emit(buf, &n, 0x6E214404u);             /* ushl v4.16b,v0.16b,v1.16b */
    emit(buf, &n, 0x3C820024u);             /* stur q4,[x1,#32] */
    /* Q=0 块：v5 预置 0xBB×16，sshl v5.8b */
    emit(buf, &n, movz(1, 3, 0xBBBB, 0));
    emit(buf, &n, movk(1, 3, 0xBBBB, 1));
    emit(buf, &n, movk(1, 3, 0xBBBB, 2));
    emit(buf, &n, movk(1, 3, 0xBBBB, 3));
    emit(buf, &n, str_x(3, 1, 0));
    emit(buf, &n, str_x(3, 1, 8));
    emit(buf, &n, 0x3CC00025u);             /* ldur q5,[x1] */
    emit(buf, &n, 0x0E214405u);             /* sshl v5.8b,v0.8b,v1.8b */
    emit(buf, &n, 0x3C830025u);             /* stur q5,[x1,#48] */
    emit(buf, &n, ldr_x(6, 1, 0x10));
    emit(buf, &n, ldr_x(7, 1, 0x18));
    emit(buf, &n, ldr_x(8, 1, 0x20));
    emit(buf, &n, ldr_x(9, 1, 0x28));
    emit(buf, &n, ldr_x(10, 1, 0x30));
    emit(buf, &n, ldr_x(11, 1, 0x38));
    emit(buf, &n, 0xD2800300u);             /* movz x0,#0x18 */
    emit(buf, &n, 0xD4000001u);             /* svc #0 (exit) */
    emu64_load(e, buf, n, 0x1000);
    int rc = emu64_run(e, 0x1000, 1000000);
    printf("rc=%d err=%d\n", rc, emu64_last_error(e));
    printf("x6=%016llx x7=%016llx (sshl q3)\n", (unsigned long long)emu64_reg(e, 6),
           (unsigned long long)emu64_reg(e, 7));
    printf("x8=%016llx x9=%016llx (ushl q4)\n", (unsigned long long)emu64_reg(e, 8),
           (unsigned long long)emu64_reg(e, 9));
    emu64_free(e);
    return 0;
}
