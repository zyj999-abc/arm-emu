/* diag_r38c.c — r38 探针第三段：抓 __set_pte_at.constprop.0
 * (VA 0xffff800008304250) 窗口的寄存器现场与 lr（调用者→System.map 定性
 * fault 类型：do_anonymous_page / do_wp_page(wp_page_reuse) / do_swap_page）。
 * 另抓 put_page (0xffff8000083041e4..0x8304250) 的 x0（struct page*，
 * 顺带实证 VMEMMAP 基址）。限容：每类最多 64 条。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r38c tools/diag_r38c.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

#define SETPTE 0xffff800008304250ull
#define SETPTE_END 0xffff8000083042e0ull
#define PUTPAGE 0xffff8000083041e4ull
static emu64 *E;
static int n_set, n_put;
#define MAX 64

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    if (e->el != 1) return;
    if (e->pc >= SETPTE && e->pc < SETPTE_END) {
        if (n_set++ < MAX)
            printf("[setpte pc=%llx lr=%llx(off=%llx)] x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx\n",
                   (unsigned long long)e->pc, (unsigned long long)e->x[30],
                   (unsigned long long)(e->x[30] - 0xffff800008000000ull),
                   (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                   (unsigned long long)e->x[2], (unsigned long long)e->x[3],
                   (unsigned long long)e->x[4]);
    } else if (e->pc >= PUTPAGE && e->pc < SETPTE) {
        if (n_put++ < MAX)
            printf("[putpage x0=%llx pc=%llx lr=%llx(off=%llx)]\n",
                   (unsigned long long)e->x[0], (unsigned long long)e->pc,
                   (unsigned long long)e->x[30],
                   (unsigned long long)(e->x[30] - 0xffff800008000000ull));
    }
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
    printf("\n[rc=%d err=%d pc=%llx set=%d put=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, n_set, n_put);
    emu64_free(e);
    return 0;
}
