/* diag_r38d.c — r38 探针第四段：只在 __set_pte_at.constprop.0
 * (VA 0xffff800008304250..0x83042e0) 写入的 PTE 值指向帧 0x41f73000
 * （busybox .data 帧被错误重分配的现场）时打印：ptep/PTE 值/寄存器/lr。
 * 目的：确定是哪条 fault 路径（do_anonymous_page vs do_wp_page 复用）
 * 把在用帧映射进 anon VA；lr→System.map 定性。
 * 附加：盯同一帧的 put_page（x0=struct page*，VMEMMAP 公式由现场实证）。
 * 限容：各最多 16 条。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r38d tools/diag_r38d.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

#define SETPTE 0xffff800008304250ull
#define SETPTE_END 0xffff8000083042e0ull
#define FRAME 0x41f73000ull
static emu64 *E;
static int n_hits;
#define MAX 16

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    if (e->el != 1 || e->pc >= SETPTE_END || e->pc < SETPTE) return;
    if ((e->x[1] & 0x0000FFFFFFFFF000ull) == FRAME) {
        if (n_hits++ < MAX)
            printf("[HIT pc=%llx] ptep=%llx pte=%llx x2=%llx x3=%llx x4=%llx lr=%llx(off=%llx)\n",
                   (unsigned long long)e->pc, (unsigned long long)e->x[0],
                   (unsigned long long)e->x[1], (unsigned long long)e->x[2],
                   (unsigned long long)e->x[3], (unsigned long long)e->x[4],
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
    printf("\n[rc=%d err=%d pc=%llx hits=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, n_hits);
    emu64_free(e);
    return 0;
}
