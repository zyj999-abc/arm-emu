/* diag_skipatoi_min.c — 原样执行 ACK 内核 skip_atoi 代码片段（VA 回落装载），
 * 预期 i=10、ptr 指向 'l'。用于判定 early BUG 是否由模拟器指令语义缺口引起。 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "arm64.h"
#include "arm64_internal.h"

int main(void) {
    FILE *f = fopen("build/assets/kernel-ack.img", "rb");
    if (!f) return 2;
    static unsigned char k[1 << 25];   /* 32MiB：覆盖文件偏移 0x101fa8c */
    size_t n = fread(k, 1, sizeof k, f);
    fclose(f);
    fprintf(stderr, "read %zu\n", n);

    /* VA 0xffffffc00901fa8c -> PA = VA - 0xffffffc008000000 + 0x40000000 */
    emu64 *e = emu64_new(0x6000000);
    memcpy(e->mem + 0x501fa8c, k + 0x101fa8c, 0x2c);

    uint64_t sp = 0x3000;
    for (int i = 0; i < 8; i++) e->mem[0x2000 + i] = (sp >> (8 * i)) & 0xff;
    memcpy(e->mem + 0x3000, "10lx", 5);
    e->x[8] = 0x2000;
    e->x[9] = 10;
    e->x[0] = 0;

    int rc = emu64_run(e, 0x501fa8c, 200);
    uint64_t sp2 = 0;
    for (int i = 0; i < 8; i++) sp2 |= (uint64_t)e->mem[0x2000 + i] << (8 * i);
    printf("rc=%d err=%d pc=%llx result_i=%llu final_ptr=%llx char=%c\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc,
           (unsigned long long)(e->x[0] & 0xffffffffu),
           (unsigned long long)sp2,
           (char)((sp2 >= 0x3000 && sp2 < 0x3010) ? e->mem[sp2] : '?'));
    return 0;
}
