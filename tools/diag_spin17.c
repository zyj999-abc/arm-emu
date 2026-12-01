/* diag_spin17.c — r17：r16 后内核在 0xffff80000836be88/ec 附近长期空转
 *（10 亿+指令 rc=1 err=0，串口停在 "Memory: 30216K/65536K available"）。
 * 反汇编显示该区域是 LL/SC 原子循环（ldaxr/stxr/cbnz）+ ldseta（LSE）。
 * 观测：PC 直方图（0x36b000..0x36c400）+ 循环关键点寄存器快照，判断
 * stxr 是否恒失败 / 循环值是否推进。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_spin17 tools/diag_spin17.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define LO 0xffff80000836b000ull
#define HI 0xffff80000836c400ull
#define NB 128
static unsigned long long hist[NB];
static unsigned long long ldaxr_n, stxr_n, stxr_fail;
static unsigned long long total;

static void hook(void *user) {
    emu64 *e = user;
    uint64_t pc = e->pc;
    total++;
    if (pc >= LO && pc < HI) {
        uint64_t off = (pc - LO) / 8;
        if (off < NB) hist[off]++;
        if (off == 0x3f) {           /* bef4: ldaxr w0,[x25] 之前的 pc= bef4-?  用绝对判定 */
        }
        if (pc == 0xffff80000836bef4ull) {
            ldaxr_n++;
            if (ldaxr_n % 100000000ull == 0)
                printf("[ldaxr#%llu] w0=%llx w2=%llx x25=%llx x27=%llx\n",
                       (unsigned long long)ldaxr_n,
                       (unsigned long long)e->x[0], (unsigned long long)e->x[2],
                       (unsigned long long)e->x[25], (unsigned long long)e->x[27]);
        }
        if (pc == 0xffff80000836bf04ull) { /* cbnz w1 (stxr 状态) */
            stxr_n++;
            if (e->x[1] & 1) stxr_fail++;
        }
        if (ldaxr_n + stxr_n == 0) return;
        if (total % 100000000ull == 0) {
            printf("[pc=%llx] x0=%llx x1=%llx x2=%llx x3=%llx x19=%llx x25=%llx x27=%llx x28=%llx\n",
                   (unsigned long long)pc, (unsigned long long)e->x[0],
                   (unsigned long long)e->x[1], (unsigned long long)e->x[2],
                   (unsigned long long)e->x[3], (unsigned long long)e->x[19],
                   (unsigned long long)e->x[25], (unsigned long long)e->x[27],
                   (unsigned long long)e->x[28]);
        }
    }
}

int main(void) {
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, NULL, NULL);
    uint64_t entry;
    if (armemu_boot_setup(e, img, sz, dtb, dsz, &entry) != 0) { printf("setup fail\n"); return 1; }
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, entry, 3000000000ull);
    printf("[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    printf("ldaxr@bef4=%llu stxr=%llu fail=%llu\n",
           (unsigned long long)ldaxr_n, (unsigned long long)stxr_n,
           (unsigned long long)stxr_fail);
    printf("PC histogram (region 0x36b000..0x36c400, step 8B):\n");
    for (int i = 0; i < NB; i++)
        if (hist[i])
            printf("  0x%llx: %llu\n", (unsigned long long)(LO + (uint64_t)i * 8),
                   hist[i]);
    return 0;
}
