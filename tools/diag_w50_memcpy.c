/* diag_w50_memcpy.c — 隔离验证从 libc 提取的 memcpy/memmove 例程。
 * 目的：判定资源名缓冲区出现「部分写+残留」是否由该例程的模拟器语义缺陷造成。
 * 用法: ./build/diag_w50_memcpy [len] [src_mod16] [dst_mod16]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "arm64.h"
#include "arm64_internal.h"
#include "../build/w50/memcpy_code.h"

#define CODE_VA 0x10000ull
#define SRC_VA  0x20000ull
#define DST_VA  0x30000ull

int main(int argc, char **argv) {
    int len = argc > 1 ? atoi(argv[1]) : 200;
    int smod = argc > 2 ? atoi(argv[2]) : 4;
    int dmod = argc > 3 ? atoi(argv[3]) : 4;
    if (len < 0 || len > 0x4000) return 2;
    emu64 *e = emu64_new(1u << 22);
    if (!e) return 2;
    uint8_t *mem = e->mem;
    memset(mem, 0, 1u << 22);
    /* 源码缓冲内容：可辨识 pattern */
    for (int i = 0; i < len; i++)
        mem[SRC_VA + smod + i] = (uint8_t)('A' + (i * 7 + 3) % 26);
    uint8_t blob[sizeof k_memcpy + 16];
    memcpy(blob, k_memcpy, sizeof k_memcpy);
    blob[sizeof k_memcpy] = 0x00; blob[sizeof k_memcpy + 1] = 0x03;
    blob[sizeof k_memcpy + 2] = 0x80; blob[sizeof k_memcpy + 3] = 0xD2;  /* mov x0,#0x18 */
    blob[sizeof k_memcpy + 4] = 0x01; blob[sizeof k_memcpy + 5] = 0x00;
    blob[sizeof k_memcpy + 6] = 0x00; blob[sizeof k_memcpy + 7] = 0xD4;  /* svc #0 */
    if (emu64_load(e, blob, sizeof blob, CODE_VA) != 0) {
        fprintf(stderr, "load fail\n"); return 2;
    }
    e->x[0] = DST_VA + dmod;
    emu64_set_reg(e, 1, SRC_VA + smod);
    emu64_set_reg(e, 2, (uint64_t)len);
    emu64_set_reg(e, 30, CODE_VA + sizeof k_memcpy);
    emu64_set_pc(e, CODE_VA);
    int rc = emu64_run(e, CODE_VA, 1000000);
    int mism = 0, first = -1;
    for (int i = 0; i < len; i++) {
        uint8_t a = mem[DST_VA + dmod + i];
        uint8_t b = mem[SRC_VA + smod + i];
        if (a != b) { mism++; if (first < 0) first = i; }
    }
    printf("len=%d smod=%d dmod=%d rc=%d err=%d pc=%llx mism=%d first=%d\n",
           len, smod, dmod, rc, emu64_last_error(e),
           (unsigned long long)emu64_pc(e), mism, first);
    if (mism && first >= 0) {
        printf("  src: ");
        for (int i = first; i < first + 16 && i < len; i++)
            printf("%02x", mem[SRC_VA + smod + i]);
        printf("\n  dst: ");
        for (int i = first; i < first + 16 && i < len; i++)
            printf("%02x", mem[DST_VA + dmod + i]);
        printf("\n");
    }
    emu64_free(e);
    return mism ? 1 : 0;
}
