/* diag_w8b.c — 波8：定点跟踪 printf VLA 栈探测循环（0x4cb9b8）的输入与
 * strlen 返回值，确认 alloca 尺寸来源；并在首个 4cba6c 栈故障处 dump GOT。
 *
 * 用法：clang -g -O1 -Icore -Itools -o build/diag_w8b tools/diag_w8b.c \
 *        core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static armemu_machine *M;
static int stop_flag;
static long long n_entry, n_ret, n_cmp, n_fault;

static uint64_t rd_mem(emu64 *e, uint64_t va, int bytes) {
    uint64_t desc[4] = {0, 0, 0, 0};
    if (armemu_dbg_walk_dump(e, va, desc) != 0) return 0xDEADBEEFull;
    uint64_t pa = (desc[3] & 0xFFFFFFFFF000ull) | (va & 0xFFFull);
    if (pa + bytes > e->memsz) return 0xDEADBEEFull;
    uint64_t v = 0;
    memcpy(&v, e->mem + pa, bytes);
    return v;
}

static void out_cb(const char *s, void *user) {
    (void)s; (void)user;
}

static void trace_state(emu64 *e, const char *tag) {
    uint64_t fmt_va = e->x[19];
    printf("[TRACE %s] pc=%llx x0=%llx x1=%llx x2=%llx x3=%llx x19=%llx "
           "x20=%llx x25=%llx x29=%llx sp=%llx\n",
           tag, (unsigned long long)e->pc,
           (unsigned long long)e->x[0], (unsigned long long)e->x[1],
           (unsigned long long)e->x[2], (unsigned long long)e->x[3],
           (unsigned long long)e->x[19], (unsigned long long)e->x[20],
           (unsigned long long)e->x[25], (unsigned long long)e->x[29],
           (unsigned long long)e->sp[e->el & 3]);
    fflush(stdout);
    /* 格式串前 48 字节 */
    if (fmt_va && fmt_va < 0x1000000) {
        printf("  fmt@%llx:", (unsigned long long)fmt_va);
        for (int k = 0; k < 48; k++) {
            uint64_t c = rd_mem(e, fmt_va + k, 1);
            if (c == 0xDEADBEEFull) break;
            unsigned char b = (unsigned char)c;
            if (b == 0) { printf(" \\0"); break; }
            if (b >= 32 && b < 127) printf(" %c", b);
            else printf(" \\x%02x", b);
        }
        printf("\n");
    }
    fflush(stdout);
}

static void step_hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    if (stop_flag) { e->halted = 1; return; }
    if ((e->el & 3) != 0) return;

    if (e->pc == 0x4cb9bc) {          /* 进入 printf 辅助函数（paciasp 后） */
        if (n_entry < 4) { n_entry++; trace_state(e, "entry"); }
        return;
    }
    if (e->pc == 0x4cba20) {          /* bl strlen 返回后 */
        if (n_ret < 4) { n_ret++; trace_state(e, "after-strlen"); }
        return;
    }
    if (e->pc == 0x4cba60) {          /* 进入栈探测比较前 */
        if (n_cmp < 8) {
            n_cmp++;
            printf("[TRACE cmp] #%lld pc=%llx x0=%llx x3=%llx sp=%llx "
                   "(x0-sp)=%lld\n", n_cmp, (unsigned long long)e->pc,
                   (unsigned long long)e->x[0], (unsigned long long)e->x[3],
                   (unsigned long long)e->sp[0],
                   (long long)(e->x[0] - e->sp[0]));
            fflush(stdout);
        }
        return;
    }
    if (e->pc == (e->vbar_el1 + 0x400)) {
        uint64_t ec = (e->esr_el1 >> 26) & 0x3F;
        if (ec == 0x24 && e->elr_el[1] == 0x4cba6c) {
            if (n_fault < 3) {
                n_fault++;
                printf("[FAULT #%lld] esr=%llx far=%llx elr=%llx x0=%llx "
                       "x3=%llx sp=%llx\n", n_fault,
                       (unsigned long long)e->esr_el1,
                       (unsigned long long)e->far_el1,
                       (unsigned long long)e->elr_el[1],
                       (unsigned long long)e->x[0], (unsigned long long)e->x[3],
                       (unsigned long long)e->sp[0]);
                for (uint64_t a = 0x5efac0; a <= 0x5efae0; a += 8)
                    printf("  GOT[%llx]=%llx\n", (unsigned long long)a,
                           (unsigned long long)rd_mem(e, a, 8));
                fflush(stdout);
            }
        }
    }
}

int main(int argc, char **argv) {
    unsigned long long b = argc > 1 ? strtoull(argv[1], 0, 0) : 3000000000ull;
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    f = fopen(argc > 2 ? argv[2] : "build/rootfs.cpio.gz", "rb"); fseek(f, 0, SEEK_END); long isz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *ird = malloc(isz); if (fread(ird, 1, isz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    setbuf(stdout, NULL);
    M = armemu_machine_default(e);
    emu64_on_output(e, out_cb, NULL);
    emu64_set_step_hook(e, step_hook, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    int rc = emu64_run(e, entry, b);
    printf("[END] rc=%d err=%d cycles=%llu pc=%llx el=%d entry=%lld "
           "strlen=%lld cmp=%lld fault=%lld\n",
           rc, e->last_err, (unsigned long long)e->cycles,
           (unsigned long long)e->pc, (int)(e->el & 3), n_entry, n_ret, n_cmp, n_fault);
    return 0;
}
