/* diag_flags.c — ACK 内核 skip_atoi 触发路径的 CMN/B.HI 语义微测试 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "arm64.h"
#include "arm64_internal.h"

static const uint8_t code[] = {
    0x0c, 0x06, 0x80, 0x52,   /* mov w12,#0x30 */
    0x8b, 0xe9, 0x00, 0x51,   /* sub w11,w12,#0x3a */
    0x7f, 0x2d, 0x00, 0x31,   /* cmn w11,#0xb */
    0x68, 0x00, 0x00, 0x54,   /* b.hi +8 */
    0xa0, 0x0a, 0x80, 0xd2,   /* mov x0,#0x55 */
    0x02, 0x00, 0x00, 0x14,   /* b +8 */
    0x40, 0x15, 0x80, 0xd2,   /* mov x0,#0xaa */
    0xc0, 0x03, 0x5f, 0xd6,   /* ret */
};

int main(void) {
    emu64 *e = emu64_new(0x6000000);
    memcpy(e->mem + 0x501fa8c, code, sizeof code);
    uint32_t spin = 0x14000000;            /* b . */
    memcpy(e->mem + 0x2000, &spin, 4);
    e->x[30] = 0x2000;
    int rc = emu64_run(e, 0x501fa8c, 64);
    printf("rc=%d pc=%llx x0=0x%llx (期望 0xaa = HI 成立)\n", rc,
           (unsigned long long)e->pc, (unsigned long long)e->x[0]);
    return 0;
}
