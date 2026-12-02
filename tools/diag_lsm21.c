/* diag_lsm21.c — r21：prepare_lsm 毒指针诊断。
 * 现象（r20f）：pc=0xffff80000968b238 = prepare_lsm（security/security.c:218，
 * `ldr x0,[x0,#0x18]`）err=3 数据访存故障——x0 为上游数据污染的毒指针。
 * 观测：
 *   ① step hook 记录故障前的 pc（环形缓冲，重现指令流）；
 *   ② mem hook 记录最后 N 次访存（va/pa/pc/val），从毒指针内容回溯写入者；
 *   ③ 故障瞬间 dump 全部寄存器 + ttbr1/sctlr + 故障访问的 PA 对照。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_lsm21 tools/diag_lsm21.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define TARGET_PC 0xffff80000968b238ull   /* prepare_lsm 故障 pc */

static struct { uint64_t pc; } pcs[256];
static int pi, pcov;

static struct { uint64_t va, pa, pc, val; int is_w, walked; } acc[512];
static int ai, aiov;

static uint64_t reg_snap[31];
static uint64_t fault_pc;
static int faulted, hit_target;
static uint64_t poison_src_pc, poison_x19_at;

static void step_cb(void *user) {
    emu64 *e = (emu64 *)user;
    uint64_t pc = e->pc;
    if (pc == TARGET_PC) hit_target = 1;
    /* 抓 x19 首次变为毒值的指令（毒值的直接消费者） */
    if (!poison_src_pc && emu64_reg(e, 19) == 0x430372b44363b6b7ull) {
        poison_src_pc = pc;
        poison_x19_at = emu64_reg(e, 19);
        printf("X19-POISON at pc=%llx (x19=%llx)\n",
               (unsigned long long)pc, (unsigned long long)poison_x19_at);
        fflush(stdout);
    }
    /* 故障时 step 返回后 err 置位；在此快照寄存器 */
    if (emu64_last_error(e) == 3 && !faulted) {
        faulted = 1;
        fault_pc = pc;
        for (int i = 0; i <= 30; i++) reg_snap[i] = emu64_reg(e, i);
    }
}

static void memhook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    (void)bytes; (void)walked;
    emu64 *e = (emu64 *)user;
    if (bytes == 8 && val == 0x430372b44363b6b7ull) {
        /* 盯毒值本身的出现点：写入方与读出方 */
        printf("POISON-8B %s va=%llx pa=%llx pc=%llx\n",
               is_write ? "W" : "R", (unsigned long long)va,
               (unsigned long long)pa, (unsigned long long)e->pc);
        fflush(stdout);
    }
    if (bytes == 8 && (va & ~7ull) == 0xffff00000256dac0ull) {
        /* 盯 ordered_lsm_init 数组首元素/SLUB 对象同址的全部访问历史 */
        printf("WATCH %s va=%llx val=%llx pc=%llx\n",
               is_write ? "W" : "R", (unsigned long long)va,
               (unsigned long long)val, (unsigned long long)e->pc);
        fflush(stdout);
    }
    if (is_write && bytes == 8) {
        /* 盯毒值及其高位模式的写入（x19=0x430372b44363b6b7 及 0x430372b4 高位） */
        if (val == 0x430372b44363b6b7ull || (val >> 32) == 0x430372b4ull ||
            (val & 0xFFFFFFFFull) == 0x4363b6b7ull) {
            printf("POISON-W val=%llx va=%llx pa=%llx pc=%llx\n",
                   (unsigned long long)val, (unsigned long long)va,
                   (unsigned long long)pa, (unsigned long long)e->pc);
            fflush(stdout);
        }
    }
}

static void out_cb(const char *s, void *user) {
    (void)user;
    if (strstr(s, "LSM") || strstr(s, "Security") || strstr(s, "kernel BUG") ||
        strstr(s, "Unable to handle"))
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
    printf("hit prepare_lsm pc=%d\n", hit_target);
    if (emu64_last_error(e) == 3) {
        faulted = 1;
        fault_pc = e->pc;
        for (int i = 0; i <= 30; i++) reg_snap[i] = emu64_reg(e, i);
    }
    if (faulted) {
        printf("fault pc=%llx\n", (unsigned long long)fault_pc);
        for (int i = 0; i <= 30; i++)
            printf("  x%-2d=%llx%s", i, (unsigned long long)reg_snap[i],
                   (i % 4 == 3) ? "\n" : "  ");
        printf("\n  ttbr1=%llx sctlr=%llx\n",
               (unsigned long long)e->ttbr1_el1, (unsigned long long)e->sctlr_el1);
        /* 毒指针目标翻译尝试 */
        uint64_t x0 = reg_snap[0];
        uint64_t desc[4];
        printf("  walk x0+0x18=%llx: %s\n", (unsigned long long)(x0 + 0x18),
               armemu_dbg_walk_dump(e, x0 + 0x18, desc) == 0 ? "ok" : "fail");
        for (int i = 0; i < 4; i++)
            printf("    L%d desc=%llx\n", i, (unsigned long long)desc[i]);
        /* __lsm_info 数组区域现场（VA 0xffff8000097fffc0..0x9800210，
         * PA = VA-0xffff800008000000+0x40000000 = 0x417fffc0..0x41800210） */
        printf("  __lsm_info @PA 0x417fffc0 (expect: name/init 被重定位为内核 VA): \n");
        for (uint64_t pa = 0x417fffc0ull; pa < 0x41800210ull; pa += 0x20) {
            printf("   pa=%llx:", (unsigned long long)pa);
            for (uint64_t o = 0; o < 0x20; o += 8)
                printf(" %016llx",
                       (unsigned long long)*(uint64_t *)(e->mem + pa + o));
            printf("\n");
        }
    }
    /* 最后 128 条指令 pc（去覆盖） */
    printf("last pcs:\n");
    for (int i = 0; i < 128; i++) {
        int k = (pi + i) % 256;
        if (pcs[k].pc) printf("  p[%3d] pc=%llx\n", i, (unsigned long long)pcs[k].pc);
    }
    return 0;
}
