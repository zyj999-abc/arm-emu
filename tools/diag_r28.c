/* diag_r28.c — r28：定位 init 在 EL0 首指令 SIGILL 的根因。
 * ① step hook：EL0 每步记录 (pc, 指令字)；EL0→EL1 切换（异常注入）时打
 *    esr_el1/far_el1 与被中断的用户 pc；ERET 回 EL0 时打 ttbr0_el1。
 * ② panic（kill-init）命中时 dump ttbr0_el1/ttbr1_el1 与用户 pgd 表前 512 项。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r28 tools/diag_r28.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define PANIC_ENTRY 0xffff800008cb8fe8ull

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

#define KMAX 262144
static uint64_t kpc[KMAX];
static int kidx, kn;
static int saw_user;

#define MAXEV 64
static struct { uint64_t pc, insn; } evs[MAXEV];
static int nev;
static void dump_events(void) {
    printf("  EL0 事件流（%d 条）：\n", nev);
    for (int i = 0; i < nev; i++)
        printf("    [%d] pc=%llx insn=%08x\n", i, (unsigned long long)evs[i].pc, (unsigned)evs[i].insn);
}

static void dump_pgd(emu64 *e, const char *tag, uint64_t root) {
    printf("  [%s] root=%llx\n", tag, (unsigned long long)root);
    if (!root) { printf("    (空)\n"); return; }
    uint64_t base = root & 0xFFFFFFFFF000ull;
    if (base + 4096 > e->memsz) { printf("    越界\n"); return; }
    int nz = 0;
    for (int i = 0; i < 512; i++) {
        uint64_t d;
        memcpy(&d, e->mem + base + i * 8, 8);
        if (d) {
            printf("    pgd[%d] = %llx\n", i, (unsigned long long)d);
            if (++nz > 12) { printf("    ...\n"); break; }
        }
    }
    if (!nz) printf("    (全零)\n");
}

static void hook(void *user) {
    emu64 *e = user;
    static int last_el = 1;
    static uint64_t last_pc;
    static int ev = 0;
    if ((e->el & 3) == 0) {
        if (last_el != 0 && ev++ < 40)
            printf("[EL0 entry] pc=%llx ttbr0=%llx\n", (unsigned long long)e->pc,
                   (unsigned long long)e->ttbr0_el1);
        /* 记录 EL0 指令流（pc + 指令字，手动页表遍历取指） */
        if (nev < MAXEV) {
            uint64_t d[4];
            if (armemu_dbg_walk_dump(e, e->pc, d) == 0) {
                uint64_t pa = d[3] & 0xFFFFFFFFF000ull | (e->pc & 0xFFF);
                uint32_t insn = 0;
                if (pa + 4 <= e->memsz) memcpy(&insn, e->mem + pa, 4);
                evs[nev].pc = e->pc; evs[nev].insn = insn; nev++;
                if (nev == MAXEV) dump_events();
            } else {
                evs[nev].pc = e->pc; evs[nev].insn = 0xFFFFFFFFu; nev++;
                if (nev == MAXEV) dump_events();
            }
        }
        last_el = 0; last_pc = e->pc;
        saw_user = 1;
        return;
    }
    /* EL1 中：从 EL0 进来的一步 = 异常注入完成 */
    if (last_el == 0 && ev < 40) {
        printf("[exc inject] user_pc=%llx esr_el1=%llx far_el1=%llx\n",
               (unsigned long long)last_pc, (unsigned long long)e->esr_el1,
               (unsigned long long)e->far_el1);
        last_el = 1;
    }
    if (e->pc == PANIC_ENTRY) {
        static int hits = 0;
        if (hits++ == 0) {
            printf("\n[panic] kill-init hit\n");
            printf("  ttbr0_el1=%llx ttbr1_el1=%llx sctlrM=%llx\n",
                   (unsigned long long)e->ttbr0_el1, (unsigned long long)e->ttbr1_el1,
                   (unsigned long long)(e->sctlr_el1 & 1));
            dump_pgd(e, "user pgd (ttbr0)", e->ttbr0_el1);
            dump_events();
            printf("  内核 PC 环形流（%d 条）：\n", kn);
            for (int i = 0; i < kn; i++) {
                int k = (kidx - kn + i + KMAX) % KMAX;
                printf("    [%d] pc=%llx\n", i, (unsigned long long)kpc[k]);
            }
            fflush(stdout);
        }
    }
    /* 注入后内核 PC 环形（任意 EL1 pc）；saw_user 在 EL0 分支置位 */
    {
        if (saw_user && (e->el & 3) != 0) {
            kpc[kidx] = e->pc; kidx = (kidx + 1) & (KMAX - 1); if (kn < KMAX) kn++;
        }
    }
}


int main(int argc, char **argv) {
    unsigned long long budget = 30000000000ull;
    if (argc > 1) budget = strtoull(argv[1], 0, 0);
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    f = fopen("build/initramfs.cpio", "rb"); fseek(f, 0, SEEK_END); long isz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *ird = malloc(isz); if (fread(ird, 1, isz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, out_cb, NULL);
    unsigned long long entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    emu64_set_step_hook(e, hook, e);
    setbuf(stdout, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    return 0;
}
