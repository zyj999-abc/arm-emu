/* diag_insnw18.c — r18：盯 ftrace 补丁链各函数是否执行、在哪个函数断流。
 * 已证实：__aarch64_insn_write 全程未执行；FIX_TEXT_POKE0 窗口零访问；
 * 补丁目标页（PA 0x40010000）零数据访问——失败在更上游。
 * step-hook 盯补丁链各函数入口 + 出口返回值。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_insnw18 tools/diag_insnw18.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

static const struct { const char *name; uint64_t pc; } fns[] = {
    { "ftrace_make_call",   0xffff80000802cb90 },
    { "ftrace_make_nop",    0xffff80000802ce64 },
    { "ftrace_process_locs",0xffff8000081c8d90 },
    { "ftrace_update_record",0xffff8000081c8a34 },
    { "__ftrace_replace_code",0xffff8000081c8c90 },
    { "ftrace_replace_code",0xffff8000081c9160 },
    { "print_ip_ins",       0xffff800008cbc278 },
    { "ftrace_bug",         0xffff800008cbc324 },
    { "aarch64_insn_read",  0xffff800008cdda60 },
    { "__aarch64_insn_write",0xffff800008cdd720 },
};
#define NF (int)(sizeof fns / sizeof fns[0])
static int hit[NF], printed[NF];
static unsigned long long total_insn;

/* copy_from_kernel_nofault 内部逐指令去重快照 */
#define CLO 0xffff8000082bc8e0ull
#define CHI 0xffff8000082bca40ull
static unsigned char cseen[(CHI - CLO) / 4 + 1];
static int nc;
static int memhook_on;   /* 进入 copy 后开 mem hook 对账 */

static void hook(void *user) {
    emu64 *e = user;
    total_insn++;
    if (e->pc == 0xffff80000802cdd0ull)
        printf("GEN_NOP ret w0=%llx (expect d503201f)\n",
               (unsigned long long)(e->x[0] & 0xFFFFFFFF));
    if (e->pc == 0xffff80000802ce04ull)
        printf("CMP site: w20=%llx w0(read)=%llx -> %s\n",
               (unsigned long long)(e->x[20] & 0xFFFFFFFF),
               (unsigned long long)(e->x[0] & 0xFFFFFFFF),
               ((e->x[20] & 0xFFFFFFFF) == (e->x[0] & 0xFFFFFFFF)) ? "eq" : "ne");
    for (int i = 0; i < NF; i++) {
        if (e->pc == fns[i].pc) {
            hit[i]++;
            if (!printed[i]) {
                printed[i] = 1;
                printf("ENTER %s x0=%llx x1=%llx x2=%llx x3=%llx\n",
                       fns[i].name, (unsigned long long)e->x[0],
                       (unsigned long long)e->x[1], (unsigned long long)e->x[2],
                       (unsigned long long)e->x[3]);
            }
        }
    }
    if (e->pc == CLO) { nc = 0; memset(cseen, 0, sizeof cseen); }
    if (e->pc >= CLO && e->pc < CHI) {
        uint64_t off = e->pc - CLO;
        if (!(off & 3) && !cseen[off / 4]) {
            cseen[off / 4] = 1;
            if (nc++ < 40)
                printf("c[%02d] pc=%llx x0=%llx x1=%llx x2=%llx x19=%llx "
                       "x20=%llx x21=%llx sp_el0=%llx\n",
                       nc - 1, (unsigned long long)e->pc,
                       (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                       (unsigned long long)e->x[2], (unsigned long long)e->x[19],
                       (unsigned long long)e->x[20], (unsigned long long)e->x[21],
                       (unsigned long long)e->sp[0]);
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
    printf("[rc=%d err=%d pc=%llx] insn_total=%llu\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc, (unsigned long long)total_insn);
    for (int i = 0; i < NF; i++)
        printf("%-24s hits=%d\n", fns[i].name, hit[i]);
    return 0;
}
