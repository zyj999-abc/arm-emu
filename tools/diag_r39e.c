/* diag_r39e.c — r39 探针五段：盯 TLS 自指针 [0x5f84c0]。
 * r39d/e 修正：far=8 @46783c 的 x2=[[0x5efc70]]=[0x5f84c0]=0——
 * 出错的是静态 TLS 块头（tcbhead_t 自指针，应由 4677f8 `stp x0,x0,[x0]`
 * 写成 0x5f84c0）。本探针对 va==0x5f84c0 的每次访问打印：当时 walk PA、
 * 该 PA 处实时 qword、读写与值——判断是未写入、写入后别名抹除、还是
 * 页帧被换（PA 变迁）。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r39e tools/diag_r39e.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

static emu64 *E;
static armemu_machine *M;
static int n_ev;
#define MAX 128
static uint64_t last_pa;

static uint64_t walk_pa(emu64 *e, uint64_t va) {
    uint64_t root = (va >> 48) ? e->ttbr1_el1 : e->ttbr0_el1;
    root &= 0xFFFFFFFFF000ull;
    if (!root) return ~0ull;
    static const int shifts[4] = {39, 30, 21, 12};
    uint64_t table = root, desc = 0;
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t p = table + ((va >> shifts[lvl]) & 0x1FF) * 8;
        if (p + 8 > e->memsz) return ~0ull;
        desc = 0;
        for (int i = 7; i >= 0; i--) desc = (desc << 8) | e->mem[p + i];
        if (!(desc & 1)) return ~0ull;
        if (lvl == 3 || !(desc & 2)) {
            int bb = (lvl == 3 || lvl == 0) ? 12 : shifts[lvl];
            return (desc & (~0ull << bb) & 0x0000FFFFFFFFFFFFull) | (va & ((1ull << bb) - 1));
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
    return ~0ull;
}

static void hook(void *user) { armemu_machine_tick((armemu_machine *)user); }

static void mem_cb(void *user, unsigned long va, unsigned long pa,
                   int bytes, unsigned long val, int is_write, int walked) {
    (void)user; (void)walked;
    /* r37 同款：盯 TLS 自指针所在 PA 窗口的任意宽度写（别名抹零者） */
    if (is_write && pa + (unsigned long)bytes > 0x41f734b8ull && pa < 0x41f734d0ull && n_ev < MAX)
        printf("[zeroer] va=%lx pa=%lx b=%d val=%lx pc=%llx el=%d\n",
               va, pa, bytes, val, (unsigned long long)E->pc, E->el & 3);
    if ((va & ~7ull) != 0x5f84c0ull) return;
    if (n_ev++ >= MAX) return;
    uint64_t cur_pa = walk_pa(E, 0x5f84c0);
    uint64_t q = 0;
    if (cur_pa + 8 <= E->memsz)
        for (int i = 7; i >= 0; i--) q = (q << 8) | E->mem[cur_pa + i];
    printf("[tcb] %s b=%d val=%lx pc=%llx el=%d pa=%lx%s qword=%llx\n",
           is_write ? "W" : "R", bytes, val,
           (unsigned long long)E->pc, E->el & 3,
           (unsigned long long)cur_pa,
           (last_pa && cur_pa != last_pa) ? " PA-CHANGED" : "",
           (unsigned long long)q);
    last_pa = cur_pa;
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
    M = armemu_machine_default(e);
    emu64_set_step_hook(e, hook, M);
    emu64_set_mem_hook(e, mem_cb, NULL);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx ev=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, n_ev);
    emu64_free(e);
    return 0;
}
