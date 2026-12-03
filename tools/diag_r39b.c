/* diag_r39b.c — r39 探针二段：接入设备模型（timer IRQ 复现 CLI 轨迹）。
 * 目的：
 *   1. page_add_new_anon_rmap(0xffff800008320a10) 入口采实参
 *      x0=page x1=vma x2=addr x3=compound——r38i 的 addr=fffffffff000
 *      疑为寄存器采集错位（非入口时刻），验证内核记账是否正常；
 *   2. 盯用户 VA 0x5efc70（busybox TLS TCB 全局指针，kill-init 的
 *      far=8 来源）的每一次访问：读到的 0 是从未写入还是被抹除。
 * 限容：各 64 条。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r39b tools/diag_r39b.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

#define RMAP_ENTRY 0xffff800008320a10ull
#define TLS_GVA    0x5efc70ull
static emu64 *E;
static armemu_machine *M;
static int n_rmap, n_tls;
#define MAX 64

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);          /* 链式：先推进设备模型（IRQ/计时） */
    if (e->el == 1 && e->pc == RMAP_ENTRY && n_rmap++ < MAX)
        printf("[rmap] page=%llx vma=%llx addr=%llx compound=%llx lr=%llx ttbr0=%llx\n",
               (unsigned long long)e->x[0], (unsigned long long)e->x[1],
               (unsigned long long)e->x[2], (unsigned long long)e->x[3],
               (unsigned long long)e->x[30], (unsigned long long)e->ttbr0_el1);
}

static void mem_cb(void *user, unsigned long va, unsigned long pa,
                   int bytes, unsigned long val, int is_write, int walked) {
    (void)user; (void)pa; (void)walked;
    if ((va & ~7ull) == TLS_GVA && n_tls++ < MAX)
        printf("[tls-gva] va=%lx b=%d %s val=%lx pc=%llx el=%d\n",
               va, bytes, is_write ? "W" : "R", val,
               (unsigned long long)E->pc, E->el & 3);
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
    M = armemu_machine_default(e);   /* 设备模型注册其 step hook */
    emu64_set_step_hook(e, hook, e); /* 覆盖后由本探针链式调 machine_tick */
    emu64_set_mem_hook(e, mem_cb, NULL);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx rmap=%d tls=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, n_rmap, n_tls);
    emu64_free(e);
    return 0;
}
