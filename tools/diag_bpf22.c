/* diag_bpf22.c — r22b：bpf_convert_filter cBPF→eBPF 转换诊断。
 * 现象：ptp_classifier_init BUG_ON(bpf_prog_create)，arm64 JIT 报
 *   "bpf_jit: [20] imm=-39(0xffffffd9) out of range"——转换出的 eBPF 跳转
 *   imm 错误，疑模拟器算术/位域语义缺口。
 * 观测点（bpf_convert_filter @0xffff800008a8f230）：
 *   0x8a8f360 循环头：i=w20，读 x26 处 cBPF 原始指令 8B；
 *   0x8a8f2fc 循环尾：i、x27=已发射 eBPF 字节数；
 *   0x8a8f69c / 0x8a8f740 跳转 offset 计算完成点：w0；
 *   0x8a8f33c �轮入口：dump addrs 表基址 x21/x22。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_bpf22 tools/diag_bpf22.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define V(x) (0xffff800008000000ull + (x))
#define V(off) (0xffff800008000000ull + (off))
#define LOOP_HEAD V(0xa8f360)
#define LOOP_TAIL V(0xa8f2fc)
#define JMP_A     V(0xa8f69c)
#define JMP_B     V(0xa8f740)
#define ENTRY     V(0xa8f2e4)

static uint64_t reg_snap[31];
static int faulted;
static uint64_t prog_va; /* cBPF 程序 VA */

static void dump_prog(emu64 *e) {
    /* 线性映射 PA = VA & 0x1fffffffff（0xffff800009cc… → 0x41cc…） */
    uint64_t pa = prog_va - 0xffff800008000000ull + 0x40000000ull;
    printf("cBPF prog @pa=%llx:\n", (unsigned long long)pa);
    for (int i = 0; i < 23; i++) {
        uint8_t *p = e->mem + pa + (uint64_t)i * 8;
        printf("  [%2d] %02x %02x %02x %02x %02x %02x %02x %02x\n", i,
               p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
    }
}

static void step_cb(void *user) {
    emu64 *e = (emu64 *)user;
    uint64_t pc = e->pc;
    if (pc == V(0x9a600) || pc == V(0x442a4) || pc == V(0x2b7b4) ||
        pc == V(0xa8f230) || pc == V(0x9ab84) ||
        pc == V(0x16c57b4)) {
        printf("HIT pc=%llx (x0=%llx x1=%llx x2=%llx)\n", (unsigned long long)pc,
               (unsigned long long)emu64_reg(e, 0),
               (unsigned long long)emu64_reg(e, 1),
               (unsigned long long)emu64_reg(e, 2));
        fflush(stdout);
    }
    if (pc == ENTRY && !prog_va) {
        prog_va = emu64_reg(e, 26);
        printf("ENTRY x26(prog)=%llx len=%d\n",
               (unsigned long long)prog_va, (int)emu64_reg(e, 23));
        dump_prog(e);
        fflush(stdout);
    }
    if (pc == LOOP_HEAD) {
        printf("HEAD i=%d x26=%llx x21(addrs-cur)=%llx x22(addrs)=%llx\n",
               (int)emu64_reg(e, 20), (unsigned long long)emu64_reg(e, 26),
               (unsigned long long)emu64_reg(e, 21),
               (unsigned long long)emu64_reg(e, 22));
        fflush(stdout);
    }
    if (pc == LOOP_TAIL) {
        printf("TAIL i=%d emitted=%lld\n", (int)emu64_reg(e, 20),
               (long long)(int64_t)emu64_reg(e, 27));
        fflush(stdout);
    }
    if (pc == JMP_A || pc == JMP_B) {
        printf("JMPOFF i=%d w0=%d (0x%x)\n", (int)emu64_reg(e, 20),
               (int)(int32_t)emu64_reg(e, 0), (int)emu64_reg(e, 0));
        fflush(stdout);
    }
    if (emu64_last_error(e) == 3 && !faulted) {
        faulted = 1;
        for (int i = 0; i <= 30; i++) reg_snap[i] = emu64_reg(e, i);
    }
}

static void out_cb(const char *s, void *user) {
    (void)user;
    if (strstr(s, "bpf") || strstr(s, "BPF") || strstr(s, "BUG"))
        fputs(s, stdout);
}

int main(void) {
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, out_cb, NULL);
    uint64_t entry;
    if (armemu_boot_setup(e, img, sz, dtb, dsz, &entry) != 0) { printf("setup fail\n"); return 1; }
    emu64_set_step_hook(e, step_cb, e);
    int rc = emu64_run(e, entry, 10000000000ull);
    printf("[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    if (faulted)
        for (int i = 0; i <= 30; i++)
            printf("  x%-2d=%llx%s", i, (unsigned long long)reg_snap[i],
                   (i % 4 == 3) ? "\n" : "  ");
    return 0;
}
