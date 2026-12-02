/* diag_kpti.c — r14：抓 create_kpti_ng_temp_pgd+0x13c（Image 偏移 0x3ac0c）
 * `ldr x25,[x6]` 数据访存故障现场：dump x6、mmu_walk 翻译、逐级页表描述符。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_kpti tools/diag_kpti.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

static uint64_t rd64(emu64 *e, uint64_t pa) {
    uint64_t v = 0;
    if (pa + 8 > e->memsz) return 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
    return v;
}
static uint64_t va2pa(emu64 *e, uint64_t va) {
    uint64_t root = (va >> 48) ? e->ttbr1_el1 : e->ttbr0_el1;
    root &= 0xFFFFFFFFF000ull;
    if (!root) return 0;
    static const int shifts[4] = {39, 30, 21, 12};
    uint64_t table = root;
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t off = table + ((va >> shifts[lvl]) & 0x1FF) * 8;
        if (off + 8 > e->memsz) return 0;
        uint64_t desc = rd64(e, off);
        if (!(desc & 1)) return 0;
        if (lvl == 3 || !(desc & 2)) {
            int bb = (lvl == 0) ? 12 : shifts[lvl];
            return (desc & (~0ull << bb) & 0x0000FFFFFFFFFFFFFull) | (va & ((1ull << bb) - 1));
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
    return 0;
}
static void dump_walk(emu64 *e, const char *tag, uint64_t va) {
    uint64_t root = (va >> 48) ? e->ttbr1_el1 : e->ttbr0_el1;
    root &= 0xFFFFFFFFF000ull;
    printf("[%s] va=%llx ttbr=%llx\n", tag, (unsigned long long)va, (unsigned long long)root);
    if (!root) { printf("  no ttbr\n"); return; }
    static const int shifts[4] = {39, 30, 21, 12};
    uint64_t table = root;
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t off = table + ((va >> shifts[lvl]) & 0x1FF) * 8;
        if (off + 8 > e->memsz) { printf("  L%d oob\n", lvl); return; }
        uint64_t desc = rd64(e, off);
        printf("  L%d ent=%llx desc=%llx\n", lvl, (unsigned long long)off, (unsigned long long)desc);
        if (!(desc & 1)) { printf("  L%d invalid -> fault\n", lvl); return; }
        if (lvl == 3 || !(desc & 2)) {
            uint64_t pa = (desc & (~0ull << 12) & 0x0000FFFFFFFFFFFFFull) | (va & 0xFFF);
            printf("  -> pa=%llx\n", (unsigned long long)pa);
            return;
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
}
/* 末段 PC 环形缓冲：err 退出时回看真实故障 pc */
#define RB 32
static uint64_t rb_pc[RB], rb_x6[RB];
static int rb_i, rb_full;
static int hits = 0;
static int fxm_logs = 0;
static uint64_t last_fpte = 0;
static void hook(void *user) {
    emu64 *e = user;
    rb_pc[rb_i] = e->pc; rb_x6[rb_i] = e->x[6];
    rb_i = (rb_i + 1) % RB; if (rb_i == 0) rb_full = 1;
    uint64_t pc = e->pc;
    uint64_t off; /* Image 偏移 */
    if (pc >> 48) {
        uint64_t pa = va2pa(e, pc);
        if (!pa) return;
        off = pa - 0x40000000ull;
    } else off = pc - 0x40000000ull;

    /* 盯 fixmap PTE 页（kpfixmap PTE 表写入）——查所有被写入的、形如 fixmap 窗口映射 */
    if (hits < 1 && off == 0x3ac0cull) {
        uint64_t x6 = e->x[6];
        printf("[FAULT-SITE] pc-off=%llx x6=%llx (insn ldr x25,[x6])\n",
               (unsigned long long)off, (unsigned long long)x6);
        printf("  sctlrM=%llx tcr=%llx ttbr0=%llx ttbr1=%llx\n",
               (unsigned long long)(e->sctlr_el1 & 1), (unsigned long long)e->tcr_el1,
               (unsigned long long)e->ttbr0_el1, (unsigned long long)e->ttbr1_el1);
        dump_walk(e, "x6-walk", x6);
        printf("  legacy-linmap-pa=%llx\n",
               (unsigned long long)(x6 - 0xffff800008000000ull + 0x40000000ull));
        hits++;
    }
    /* 盯 x6 装载链：0x3ac0c 前的 orr/上文的 fixmap 基址 */
    if (hits == 0 && off >= 0x3ab80ull && off <= 0x3ac0cull && fxm_logs < 64) {
        printf("[pre-fault] off=%llx x6=%llx x24=%llx x27=%llx x3=%llx\n",
               (unsigned long long)off, (unsigned long long)e->x[6],
               (unsigned long long)e->x[24], (unsigned long long)e->x[27],
               (unsigned long long)e->x[3]);
        fxm_logs++;
    }
    if (fxm_logs >= 64 && hits == 0) { /* 保险：还没到故障点直接数着 */
        hits = 0;
    }
    /* 盯 fixmap 相关 PTE 描述符变化（kp fixmap 表，VA→先翻译再读不便，改为每次都读疑似页） */
    if (hits == 1) {
        /* 后续：抓下一次进入该函数的 x6 */
        hits = 2;
    }
}

int main(void) {
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, NULL, NULL);
    uint64_t entry;
    if (armemu_boot_setup(e, img, sz, dtb, dsz, &entry) != 0) { printf("setup fail\n"); return 1; }
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, entry, 400000000ull);
    printf("[rc=%d err=%d fault_addr=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->fault_addr);
    printf("[final pc=%llx]\n", (unsigned long long)e->pc);
    int n = rb_full ? RB : rb_i;
    printf("[last %d pcs]\n", n);
    for (int k = 0; k < n; k++) {
        int idx = (rb_i + RB - 1 - k + RB) % RB;
        printf("  pc=%llx x6=%llx\n", (unsigned long long)rb_pc[idx],
               (unsigned long long)rb_x6[idx]);
    }
    return 0;
}
