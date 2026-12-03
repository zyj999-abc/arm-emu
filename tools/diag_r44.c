/* diag_r44.c — r44 探针：盯 busybox rseq 注册路径（fault pc=0x467928 far=4）。
 * 假设：dst = x20(mrs tpidr_el0) + [x4]（TLS 偏移，来自全局 [0x5eff98] 解引用）= 0。
 * 观测：0x467824(mrs)/0x4678fc(ldr x3,[x4])/0x46790c(add x0,x20,x3)/0x46791c
 *       各 dump 一次关键寄存器 + 全局 0x5efb90/0x5eff98/[0x5eff98] 的 guest 内存值。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r44 tools/diag_r44.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static armemu_machine *M;
static long long budget;
static int n_dump;
static uint64_t tp_at_mrs;
static int armed; /* 走到 rseq 路径 bl memset(0x467914) 后才观察 memset 内部 */

/* guest VA 读：walk 叶子 → pa → e->mem[pa]，失败返回 0 并置 ok=0 */
static uint64_t gread(emu64 *e, uint64_t va, int *ok) {
    uint64_t d[4] = {0};
    *ok = 0;
    if (armemu_dbg_walk_dump(e, va, d) != 0) return 0;
    uint64_t pa = (d[3] & 0xFFFFFFFFF000ULL) + (va & 0xFFF);
    if (d[3] == 0) return 0;
    *ok = 1;
    return *(uint64_t *)(e->mem + pa);
}

/* guest 代码字读取（walk 翻译后读 e->mem） */
static uint32_t ginsn(emu64 *e, uint64_t va) {
    uint64_t d[4] = {0};
    if (armemu_dbg_walk_dump(e, va, d) != 0 || d[3] == 0) return 0xEEEE0000;
    uint64_t pa = (d[3] & 0xFFFFFFFFF000ULL) + (va & 0xFFF);
    return *(uint32_t *)(e->mem + pa);
}

static void dump(emu64 *e, const char *tag) {
    if (n_dump >= 16) return;
    n_dump++;
    int ok1, ok2, ok3, ok4;
    uint64_t g_b90 = gread(e, 0x5efb90, &ok1);
    uint64_t g_f98 = gread(e, 0x5eff98, &ok2);
    uint64_t x4v = e->x[4];
    uint64_t at_x4 = gread(e, x4v, &ok3);
    uint64_t tp = e->tpidr_el0;
    (void)ok4;
    fprintf(stderr,
            "[%s] pc=%llx el=%d x0=%llx x3=%llx x4=%llx x20=%llx tp=%llx\n"
            "      [0x5efb90]=%llx(ok%d) [0x5eff98]=%llx(ok%d) [x4]=%llx(ok%d) dst=x20+[x4]=%llx\n",
            tag, (unsigned long long)e->pc, e->el & 3,
            (unsigned long long)e->x[0], (unsigned long long)e->x[3],
            (unsigned long long)x4v, (unsigned long long)e->x[20],
            (unsigned long long)tp,
            (unsigned long long)g_b90, ok1, (unsigned long long)g_f98, ok2,
            (unsigned long long)at_x4, ok3,
            (unsigned long long)(tp + (int64_t)at_x4));
}

static void step_hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    int el = e->el & 3;
    if (el != 0) { budget++; return; }
    switch (e->pc) {
    case 0x467824: tp_at_mrs = e->x[20]; dump(e, "pre-mrs"); break;
    case 0x467828: dump(e, "post-mrs"); break;
    case 0x4678fc: dump(e, "post-ldr-x3"); break;
    case 0x46790c: dump(e, "pre-add"); break;
    case 0x467914: armed = 1; dump(e, "pre-bl-memset"); break;
    case 0x467918: dump(e, "memset-ret"); break;
    case 0x467928: dump(e, "at-fault"); break;
    case 0x4678b0: dump(e, "cbnz"); break;
    /* memset 内部：四条 SIMD store 前后逐条盯 x0 */
    case 0x4025c0:
    case 0x4025c4:
    case 0x4025e8:
    case 0x4025ec:
    case 0x4025f0:
    case 0x4025f4:
    case 0x4025f8:
        if (armed && n_dump < 24) {
            n_dump++;
            fprintf(stderr, "[memset %llx] x0=%llx x2=%llx x3=%llx x4=%llx x5=%llx insn=%08x\n",
                    (unsigned long long)e->pc, (unsigned long long)e->x[0],
                    (unsigned long long)e->x[2], (unsigned long long)e->x[3],
                    (unsigned long long)e->x[4], (unsigned long long)e->x[5],
                    ginsn(e, e->pc));
        }
        break;
    }
    budget++;
}

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

int main(int argc, char **argv) {
    unsigned long long b = argc > 1 ? strtoull(argv[1], 0, 0) : 4000000000ull;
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
    M = armemu_machine_default(e);
    emu64_set_step_hook(e, step_hook, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, b);
    printf("\n[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    emu64_free(e);
    return 0;
}
