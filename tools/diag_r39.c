/* diag_r39.c — r39 探针：抓 el0_da（kill-init，exitcode=0xb）现场。
 * 手法：step hook 检测 EL0→EL1 同步异常向量（pc=vbar+0x400）跳变，
 * 此刻内核尚未保存现场，x0..x30 仍是用户态值：
 *   打印 FAR/ESR/ELR、故障指令字（自建 walk 翻译 elr-4 直读 mem）、
 *   sp/x30 与栈上 8 个 qword（回溯线索）、x0-x17 摘要。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r39 tools/diag_r39.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

static emu64 *E;
static int prev_el = -1;
static uint64_t prev_pc;
static int events, tight;
#define EMAX 32
#define TMAX 64

/* 探针侧自建页表遍历（与 core/mmu_walk_leaf 同语义，4K/4 级） */
static int walk_pa(emu64 *e, uint64_t va, uint64_t *pa_out) {
    uint64_t root = (va >> 48) ? e->ttbr1_el1 : e->ttbr0_el1;
    root &= 0xFFFFFFFFF000ull;
    if (!root) return -1;
    static const int shifts[4] = {39, 30, 21, 12};
    uint64_t table = root, desc = 0;
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t p = table + ((va >> shifts[lvl]) & 0x1FF) * 8;
        if (p + 8 > e->memsz) return -1;
        desc = 0;
        for (int i = 7; i >= 0; i--) desc = (desc << 8) | e->mem[p + i];
        if (!(desc & 1)) return -1;
        if (lvl == 3 || !(desc & 2)) {
            int bb = (lvl == 3 || lvl == 0) ? 12 : shifts[lvl];
            *pa_out = (desc & (~0ull << bb) & 0x0000FFFFFFFFFFFFull) | (va & ((1ull << bb) - 1));
            return 0;
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
    return -1;
}

static uint64_t rd(emu64 *e, uint64_t va) {   /* 读 8B，失败返回 ~0 */
    uint64_t pa, v = 0;
    if (walk_pa(e, va, &pa) || pa + 8 > e->memsz) return ~0ull;
    for (int i = 7; i >= 0; i--) v = (v << 8) | e->mem[pa + i];
    return v;
}

static uint64_t rd32(emu64 *e, uint64_t va) { /* 读 4B 指令字 */
    uint64_t pa, v = 0;
    if (walk_pa(e, va, &pa) || pa + 4 > e->memsz) return ~0ull;
    for (int i = 3; i >= 0; i--) v = (v << 8) | e->mem[pa + i];
    return v;
}

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    int el = e->el & 3;
    /* 卡点检测：EL1 连续执行超阈值（无 IRQ 探针里 udelay/jiffies 等待会卡） */
    static uint64_t el1_run;
    if (el == 1) {
        if (++el1_run == 50000000ull || el1_run == 200000000ull || el1_run == 1000000000ull)
            fprintf(stderr, "[el1-run %llu] pc=%llx lr=%llx esr=%llx\n",
                (unsigned long long)el1_run, (unsigned long long)e->pc,
                (unsigned long long)e->x[30], (unsigned long long)e->esr_el1);
    } else {
        /* EL0→EL1 同步跳变：注入路径在 run 循环里 continue 掉一轮，
         * 此刻 pc 已推进，但 ELR/ESR/FAR 与用户现场（x0..x30）尚未被改 */
        if (prev_el == 0) {
            uint64_t esr = e->esr_el1, ec = (esr >> 26) & 0x3F;
            if (events++ < EMAX && (ec == 0x15 || ec == 0x20 || ec == 0x24)) {
                uint64_t elr = e->elr_el[1], far = e->far_el1, fsc = esr & 0x3F;
                fprintf(stderr,
                    "[el0->el1] EC=%llx far=%llx esr=%llx(FSC%llx WnR=%llx) elr=%llx\n",
                    (unsigned long long)ec, (unsigned long long)far,
                    (unsigned long long)esr, (unsigned long long)fsc,
                    (unsigned long long)((esr >> 6) & 1), (unsigned long long)elr);
                uint64_t insn = rd32(e, elr - 4);
                uint64_t insn2 = rd32(e, elr);
                fprintf(stderr, "  insn@elr-4=%08llx  insn@elr=%08llx ttbr0=%llx\n",
                    (unsigned long long)insn, (unsigned long long)insn2,
                    (unsigned long long)e->ttbr0_el1);
                fprintf(stderr,
                    "  x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx x8=%llx\n",
                    (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                    (unsigned long long)e->x[2], (unsigned long long)e->x[3],
                    (unsigned long long)e->x[4], (unsigned long long)e->x[5],
                    (unsigned long long)e->x[8]);
                fprintf(stderr, "  x30=%llx sp=%llx\n",
                    (unsigned long long)e->x[30], (unsigned long long)e->sp[0]);
                if (events <= 4) {   /* 栈回溯线索：sp 起 8 个 qword */
                    for (int i = 0; i < 8; i++)
                        fprintf(stderr, "  [sp+%02d]=%llx\n", i * 8,
                            (unsigned long long)rd(e, e->sp[0] + i * 8));
                }
            }
        }
        el1_run = 0;
    }
    prev_el = el; prev_pc = e->pc;
    (void)prev_pc; (void)tight;
}

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

int main(int argc, char **argv) {
    unsigned long long budget = argc > 1 ? strtoull(argv[1], 0, 0) : 3000000000ull;
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    f = fopen("build/rootfs.cpio.gz", "rb"); fseek(f, 0, SEEK_END); long isz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *ird = malloc(isz); if (fread(ird, 1, isz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, out_cb, NULL);
    E = e;
    emu64_set_step_hook(e, hook, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx events=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, events);
    emu64_free(e);
    return 0;
}
