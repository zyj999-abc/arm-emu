/* diag_r38b.c — r38 探针第二段：帧 0x41f73000（busybox .data 实际所在帧，
 * r38a 实测被 anon 缺页错误重分配）的「错误释放事件」定位。
 * 观测：
 *   1. struct page（vmemmap：VA=0xFFFFFFFC00000000+pfn*64，6.1 arm64 VA_BITS=48，
 *      r15 实测 movn #4,lsl40 → VMEMMAP_START=0xFFFFFFFC00000000；pfn=PA>>12）；
 *      8 个 qword 任意写：pc/el/val/offset（freelist 编码指针/LIST_POISON/refcount）；
 *   2. 内核 EL1 经线性映射对该帧的 val!=0 写（ELF 装载/释放现场，pc 一并输出）。
 * pc→Image 偏移换算：off = pc - 0xffff800008000000 + 0x40000000 - 0x40000000
 *   （直接 off = pc - 0xffff800008000000，Image 偏移）。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r38b tools/diag_r38b.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "arm64_internal.h"
#include "machine.h"

#define FRAME_LO 0x41f73000ull
#define FRAME_HI 0x41f73100ull
#define VMEMMAP_BASE 0xFFFFFFFC00000000ull
#define PFN 0x41f73ull                 /* frame 0x41f73000 >> 12 */
#define SP_VA (VMEMMAP_BASE + PFN * 64)

static emu64 *E;
static int sp_hits, fr_hits;
#define MAX 240

static void mem_cb(void *user, unsigned long va, unsigned long pa,
                   int bytes, unsigned long val, int is_write, int walked) {
    (void)user; (void)walked;
    if (!is_write) return;
    if (pa >= SP_VA - 8 && pa < SP_VA + 64 + 8) {
        if (sp_hits++ < MAX)
            printf("[SP off=%llx] va=%llx pa=%llx b=%d val=%llx pc=%llx el=%d off=%llx\n",
                   (unsigned long long)(pa >= SP_VA ? pa - SP_VA : pa - SP_VA),
                   (unsigned long long)va, (unsigned long long)pa, bytes,
                   (unsigned long long)val, (unsigned long long)E->pc, E->el,
                   (unsigned long long)(E->pc - 0xffff800008000000ull));
    }
    if (pa >= FRAME_LO && pa < FRAME_HI && E->el == 1 && val != 0) {
        if (fr_hits++ < MAX)
            printf("[FRAME] va=%llx pa=%llx b=%d val=%llx pc=%llx off=%llx\n",
                   (unsigned long long)va, (unsigned long long)pa, bytes,
                   (unsigned long long)val, (unsigned long long)E->pc,
                   (unsigned long long)(E->pc - 0xffff800008000000ull));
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
    emu64_set_mem_hook(e, mem_cb, NULL);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    printf("SP_VA=%llx\n", (unsigned long long)SP_VA);
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx sp_hits=%d fr_hits=%d]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, sp_hits, fr_hits);
    emu64_free(e);
    return 0;
}
