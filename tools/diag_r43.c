/* diag_r43.c — r43 探针：盯 init 停点 VA 0x4025f0（busybox 代码页 0x402000，
 * 文件偏移 0x25f0 处真实内容 = a0009f3c… 非零，执行时取到 0x00000000 非法指令停机）。
 * ①采样 VA 0x4025f0 背后 PA（限容记变化）；②记该页全部写入者（mem hook）；
 * ③EL0 PC 首次进入页 0x402000 时记 x30（跳入点上游）；④执行到全零字时全寄存器现场。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r43 tools/diag_r43.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

#define WATCH_VA   0x4025f0ULL
#define PAGE_BASE  0x402000ULL

static armemu_machine *M;
static int prev_el = 1, n_eret;
static long long budget;
static uint64_t cur_pa;
static int n_pa, n_w, n_in, n_zero;
static uint64_t last_el0_pc[8];
static int n_ring;
static uint64_t in_pc[32];
static int n_inpc;

static void log_walk(const char *tag, int idx, emu64 *e) {
    uint64_t d[4] = {0};
    int r = armemu_dbg_walk_dump(e, WATCH_VA, d);
    fprintf(stderr, "[%s %d] pc=%llx x30=%llx el=%d walk=%d "
            "d0=%llx d1=%llx d2=%llx d3=%llx\n",
            tag, idx, (unsigned long long)e->pc,
            (unsigned long long)e->x[30], e->el & 3, r,
            (unsigned long long)d[0], (unsigned long long)d[1],
            (unsigned long long)d[2], (unsigned long long)d[3]);
}

static void step_hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    int el = e->el & 3;
    if (prev_el == 0 && el == 1) n_eret++;
    prev_el = el;

    if (el == 0) {
        /* 环形记录最近 EL0 pc */
        if (n_ring < 8) { last_el0_pc[n_ring++] = e->pc; }
        else { for (int i = 0; i < 7; i++) last_el0_pc[i] = last_el0_pc[i + 1];
               last_el0_pc[7] = e->pc; }

        /* 跳入点上游：EL0 PC 首次落 0x402000 页 */
        if (e->pc >= PAGE_BASE && e->pc < PAGE_BASE + 0x1000 &&
            n_inpc < 32) {
            int seen = 0;
            for (int i = 0; i < n_inpc; i++)
                if (in_pc[i] == e->pc) { seen = 1; break; }
            if (!seen) {
                in_pc[n_inpc++] = e->pc;
                if (n_in < 24) {
                    fprintf(stderr, "[in-page %d] pc=%llx x30=%llx sp=%llx x0=%llx x8=%llx\n",
                            n_in, (unsigned long long)e->pc,
                            (unsigned long long)e->x[30],
                            (unsigned long long)e->sp[0],
                            (unsigned long long)e->x[0],
                            (unsigned long long)e->x[8]);
                    log_walk("in-page-walk", n_in, e);
                    n_in++;
                }
            }
        }
        /* 执行到全零指令 */
        if (e->pc >= PAGE_BASE && e->pc < PAGE_BASE + 0x1000 &&
            *(uint32_t *)(e->mem + 0) == 0) { /* 占位，真实判断在下方 mem 读取 */
        }
    }

    /* 低频采样 WATCH_VA 背后 PA 变化 */
    if ((budget & 0xFFF) == 0) {
        uint64_t d[4] = {0};
        if (armemu_dbg_walk_dump(e, WATCH_VA, d) == 0) {
            uint64_t desc = d[3];
            uint64_t pa = (desc & 0xFFFFFFFFF000ULL) + (WATCH_VA & 0xFFF);
            if (pa != cur_pa) {
                cur_pa = pa;
                if (n_pa < 24) {
                    log_walk("pa-chg", n_pa, e);
                    fprintf(stderr, "[pa-chg %d] pa=%llx first16=%02x%02x%02x%02x\n",
                            n_pa, (unsigned long long)pa,
                            e->mem[pa], e->mem[pa + 1],
                            e->mem[pa + 2], e->mem[pa + 3]);
                    n_pa++;
                }
            }
        }
    }
    budget++;
}

static void mem_cb(void *user, uint64_t va, uint64_t pa, int bytes,
                   uint64_t val, int is_write, int walked) {
    emu64 *e = (emu64 *)user;
    (void)bytes; (void)walked;
    if (!is_write || n_w >= 40) return;
    /* 写入者落在 0x402000 页当前映射的帧上 */
    if (pa >= (cur_pa & ~0xFFFULL) && pa < (cur_pa & ~0xFFFULL) + 0x1000 &&
        cur_pa) {
        fprintf(stderr, "[pagew %d] wpc=%llx el=%d va=%llx pa=%llx val=%llx insn=%08x\n",
                n_w, (unsigned long long)e->pc, e->el & 3,
                (unsigned long long)va, (unsigned long long)pa,
                (unsigned long long)val,
                *(uint32_t *)(e->mem + e->pc));
        n_w++;
    }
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
    emu64_set_mem_hook(e, mem_cb, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, b);
    printf("\n[rc=%d err=%d pc=%llx n_eret=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, n_eret);
    printf("[last-el0-pc]");
    for (int i = 0; i < n_ring; i++)
        printf(" %llx", (unsigned long long)last_el0_pc[i]);
    printf("\n");
    /* 终态：0x402000 页 PA 与内容 */
    uint64_t d[4] = {0};
    if (armemu_dbg_walk_dump(e, WATCH_VA, d) == 0) {
        uint64_t pa = (d[3] & 0xFFFFFFFFF000ULL) + (WATCH_VA & 0xFFF);
        printf("[final] desc3=%llx pa=%llx mem@pa=%02x%02x%02x%02x mem@va-pc4025f0=%08x\n",
               (unsigned long long)d[3], (unsigned long long)pa,
               e->mem[pa], e->mem[pa + 1], e->mem[pa + 2], e->mem[pa + 3],
               *(uint32_t *)(e->mem + pa));
    } else {
        printf("[final] walk fail d3=%llx\n", (unsigned long long)d[3]);
    }
    emu64_free(e);
    return 0;
}
