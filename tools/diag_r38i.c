/* diag_r38i.c — r38 探针第九段：在 page_add_new_anon_rmap
 * (0xffff800008320a10) 入口抓 x0=struct page*、x1=故障 VA、x2、lr——
 * 用内核自己传参实证 struct page 地址公式，终结猜测。
 * 同时抓 put_page (0xffff8000083041e4) 的 x0/lr（谁在 put 页）。
 * 限容各 48 条。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r38i tools/diag_r38i.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

#define RMAP   0xffff800008320a10ull
#define PUTPG  0xffff8000083041e4ull
#define PUTEND 0xffff800008304250ull
static emu64 *E;
static int nr, np;
#define MAX 48

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    if (e->el != 1) return;
    if (e->pc == RMAP && nr < MAX) {
        nr++;
        printf("[RMAP page=%llx addr=%llx x2=%llx lr=%llx(off=%llx)]\n",
               (unsigned long long)e->x[0], (unsigned long long)e->x[1],
               (unsigned long long)e->x[2], (unsigned long long)e->x[30],
               (unsigned long long)(e->x[30] - 0xffff800008000000ull));
    } else if (e->pc >= PUTPG && e->pc < PUTEND && np < MAX) {
        np++;
        printf("[PUTPG page=%llx pc=%llx lr=%llx(off=%llx)]\n",
               (unsigned long long)e->x[0], (unsigned long long)e->pc,
               (unsigned long long)e->x[30],
               (unsigned long long)(e->x[30] - 0xffff800008000000ull));
    }
}

static void out_cb(const char *s, void *user) { (void)user; }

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
    printf("\n[rc=%d err=%d pc=%llx rmap=%d putpg=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, nr, np);
    emu64_free(e);
    return 0;
}
