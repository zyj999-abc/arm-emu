/* diag_vfs22.c — r22：link_path_walk 毒指针 x22 诊断。
 * 现象（r21e）：pc=0xffff8000083be000 = link_path_walk（fs/namei.c:2310），
 * err=3 数据访存故障，停机指令 `ldrb w0,[x22]`——x22 为上游污染的毒指针。
 * 观测（同 diag_lsm21 手法）：
 *   ① 故障瞬间 dump 全部寄存器 + ttbr1/sctlr + 故障地址翻译尝试；
 *   ② 环形缓冲记录最后 256 条 pc；
 *   ③ 环形缓冲记录最后 512 次访存（va/pa/pc/val），从 x22 来源回溯写入方；
 *   ④ 可选（编译 -DPOISON=0x…）：step hook 抓 x22 首次变为毒值的指令，
 *      mem hook 盯毒值的写入者与读出者。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_vfs22 tools/diag_vfs22.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define TARGET_PC 0xffff8000083be000ull   /* link_path_walk 故障 pc */

#ifndef POISON
#define POISON 0ull
#endif

static struct { uint64_t pc; } pcs[256];
static int pi, pcov;

static struct { uint64_t va, pa, pc, val; int is_w, bytes, walked; } acc[512];
static int ai, aiov;

static uint64_t reg_snap[31];
static uint64_t fault_pc;
static int faulted, hit_target;
static uint64_t poison_src_pc;

static void step_cb(void *user) {
    emu64 *e = (emu64 *)user;
    uint64_t pc = e->pc;
    pcs[pi].pc = pc; pi = (pi + 1) % 256; if (pcov < 256) pcov++;
    if (pc == TARGET_PC) hit_target = 1;
    /* 盯 hash_name 长度链：clz 输入/输出、len 累加 */
    if (pc == 0xffff8000083bdfa8ull) {
        printf("CLZ-IN x2=%llx (bit=%d) x3=%llx x5=%llx\n",
               (unsigned long long)emu64_reg(e, 2),
               emu64_reg(e, 2) ? 63 - __builtin_clzll(emu64_reg(e, 2)) : -1,
               (unsigned long long)emu64_reg(e, 3),
               (unsigned long long)emu64_reg(e, 5));
        fflush(stdout);
    }
    if (pc == 0xffff8000083bdfbcull) {
        printf("LEN-ADD x1(w1)=%llx x5=%llx -> ", (unsigned long long)emu64_reg(e, 1),
               (unsigned long long)emu64_reg(e, 5));
    }
    if (pc == 0xffff8000083bdfc0ull)
        printf("x5=%llx (x22=%llx)\n", (unsigned long long)emu64_reg(e, 5),
               (unsigned long long)emu64_reg(e, 22)), fflush(stdout);
    if (pc == 0xffff8000083bdf64ull) {
        printf("LOOP x5=%llx x22=%llx\n", (unsigned long long)emu64_reg(e, 5),
               (unsigned long long)emu64_reg(e, 22));
        fflush(stdout);
    }
#if POISON != 0
    /* 抓 x22 首次变为毒值的指令（毒值的直接装载者） */
    if (!poison_src_pc && emu64_reg(e, 22) == POISON) {
        poison_src_pc = pc;
        printf("X22-POISON at pc=%llx (x22=%llx)\n",
               (unsigned long long)pc, (unsigned long long)POISON);
        fflush(stdout);
    }
#endif
    if (emu64_last_error(e) == 3 && !faulted) {
        faulted = 1;
        fault_pc = pc;
        for (int i = 0; i <= 30; i++) reg_snap[i] = emu64_reg(e, i);
    }
}

static void memhook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    (void)walked;
    emu64 *e = (emu64 *)user;
    /* 记录最近访存 */
    acc[ai].va = va; acc[ai].pa = pa; acc[ai].pc = e->pc;
    acc[ai].val = val; acc[ai].is_w = is_write; acc[ai].bytes = bytes;
    ai = (ai + 1) % 512; if (aiov < 512) aiov++;
#if POISON != 0
    if (bytes == 8 && val == POISON) {
        printf("POISON-8B %s va=%llx pa=%llx pc=%llx\n",
               is_write ? "W" : "R", (unsigned long long)va,
               (unsigned long long)pa, (unsigned long long)e->pc);
        fflush(stdout);
    }
#endif
}

static void out_cb(const char *s, void *user) {
    (void)user;
    if (strstr(s, "VFS") || strstr(s, "path") || strstr(s, "kernel BUG") ||
        strstr(s, "Unable to handle") || strstr(s, "Run /") ||
        strstr(s, "Freeing") || strstr(s, "init"))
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
    emu64_set_mem_hook(e, memhook, e);
    int rc = emu64_run(e, entry, 10000000000ull);
    printf("[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    printf("hit link_path_walk pc=%d\n", hit_target);
    if (emu64_last_error(e) == 3 && !faulted) {
        fault_pc = e->pc;
        for (int i = 0; i <= 30; i++) reg_snap[i] = emu64_reg(e, i);
    }
    if (fault_pc) {
        printf("fault pc=%llx\n", (unsigned long long)fault_pc);
        for (int i = 0; i <= 30; i++)
            printf("  x%-2d=%llx%s", i, (unsigned long long)reg_snap[i],
                   (i % 4 == 3) ? "\n" : "  ");
        printf("\n  ttbr1=%llx sctlr=%llx\n",
               (unsigned long long)e->ttbr1_el1, (unsigned long long)e->sctlr_el1);
        /* x22 指向地址的翻译尝试 */
        uint64_t x22 = reg_snap[22];
        uint64_t desc[4];
        printf("  walk x22=%llx: %s\n", (unsigned long long)x22,
               armemu_dbg_walk_dump(e, x22, desc) == 0 ? "ok" : "fail");
        for (int i = 0; i < 4; i++)
            printf("    L%d desc=%llx\n", i, (unsigned long long)desc[i]);
    }
    /* 最后 64 条指令 pc */
    printf("last pcs:\n");
    for (int i = 0; i < 64; i++) {
        int k = (pi + i) % 256;
        if (pcs[k].pc) printf("  p[%3d] pc=%llx\n", i, (unsigned long long)pcs[k].pc);
    }
    /* 最后 64 次访存 */
    printf("last mem:\n");
    for (int i = 0; i < 64; i++) {
        int k = (ai + i) % 512;
        if (acc[k].pc)
            printf("  %s va=%llx pa=%llx pc=%llx val=%llx b=%d\n",
                   acc[k].is_w ? "W" : "R", (unsigned long long)acc[k].va,
                   (unsigned long long)acc[k].pa, (unsigned long long)acc[k].pc,
                   (unsigned long long)acc[k].val, acc[k].bytes);
    }
    (void)pcov;
    return 0;
}
