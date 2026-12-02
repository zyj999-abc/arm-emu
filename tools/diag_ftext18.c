/* diag_ftext18.c — r18：ftrace 文本补丁写飞诊断。
 * 现象：aarch64_insn_patch_text 经 FIX_TEXT_POKE0 fixmap 窗口（VA 0xfffffbff…）
 * 写内核文本后回读不变 → ftrace_bug（ftrace.c:2146）。
 * 观测：挂 emu64_set_mem_hook，
 *   ① 所有 fixmap 窗口（va >= 0xfffffb0000000000）的读/写：VA、PA、walked；
 *   ② 补丁目标（内核文本 VA 0xffff800008010000 页）的读/写与 walked 路径；
 *   ③ MMU 开启下 walked=0（mmu_walk 失败走 legacy）的写计数。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_ftext18 tools/diag_ftext18.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define FIXMAP_LO  0xfffffb0000000000ull
#define PATCH_LO   0xffff800008010000ull   /* ftrace 首个补丁点附近（bcm2835_handle_irq） */
#define PATCH_HI   0xffff800008010040ull
#define NLOG 400

static struct {
    int n, cap;
    struct { uint64_t va, pa, val; int bytes, is_w, walked; } e[NLOG];
} logbuf;

static struct {                     /* legacy 回落写的采样（含 PC） */
    int n;
    struct { uint64_t va, pa, pc; } w[60];
} legacy;

static unsigned long long n_legacy_w;   /* MMU 开、walk 失败走 legacy 的写 */
static int dumped_vmalloc;
static int watch_pud_w;   /* 页表自映射建立后再开始盯（避免海量早期写入） */

/* 最后 4096 次访存环形缓冲 */
static struct { uint64_t va, pa, pc, val; int is_w, walked; } ring[4096];
static int ri;

/* 盯 PUD 页 PA 0x43fff000 的全部写入（vmalloc 映射应写到这页） */
#define PUD_PAGE 0x43fff000ull
static struct { uint64_t va, pa, pc, val; } pudw[40];
static int npudw;
static int watch_pud_w;   /* 页表自映射建立后再开始盯（避免海量早期写入） */

static void out_cb(const char *s, void *user) {
    (void)user;
    if (strstr(s, "PERCPU") || strstr(s, "vmalloc") || strstr(s, "percpu") ||
        strstr(s, "ftrace") || strstr(s, "BUG") || strstr(s, "nop"))
        fputs(s, stdout);
}

static void memhook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    (void)user;
    emu64 *e = (emu64 *)user;
    /* 环形缓冲：最后 200 次访存（ftrace_bug 前的完整现场） */
    ring[ri].va = va; ring[ri].pa = pa; ring[ri].pc = e->pc;
    ring[ri].val = val; ring[ri].is_w = is_write; ring[ri].walked = walked;
    ri = (ri + 1) % 4096;
    /* 按 PA 盯补丁目标页（0x40010000）与 Image 对照点：任何 VA 别名的命中都要抓 */
    int fixmap = va >= FIXMAP_LO;
    int patch = va >= PATCH_LO && va < PATCH_HI;
    if (pa >= 0x40010000ull && pa < 0x40010040ull && logbuf.n < NLOG) {
        printf("PATCH-HIT %s va=%llx pa=%llx bytes=%d val=%llx walked=%d pc=%llx\n",
               is_write ? "W" : "R", (unsigned long long)va,
               (unsigned long long)pa, bytes, (unsigned long long)val,
               walked, (unsigned long long)e->pc);
    }
    /* 盯 PUD 页（PA 0x43fff000）的全部写入：vmalloc(percpu) 映射本应写进这页 */
    if (is_write && watch_pud_w && pa >= PUD_PAGE && pa < PUD_PAGE + 0x1000) {
        if (npudw < 40) {
            pudw[npudw].va = va; pudw[npudw].pa = pa; pudw[npudw].pc = e->pc;
            pudw[npudw].val = val; npudw++;
        }
    }
    if (is_write && !walked) {
        n_legacy_w++;
        if (legacy.n < 60) {
            legacy.w[legacy.n].va = va; legacy.w[legacy.n].pa = pa;
            legacy.w[legacy.n].pc = e->pc;
            legacy.n++;
        }
        if (va >= 0xffff800010000000ull && !dumped_vmalloc) {
            uint64_t desc[4];
            dumped_vmalloc = 1;
            printf("== first failing vmalloc write: va=%llx pa=%llx val=%llx pc=%llx\n",
                   (unsigned long long)va, (unsigned long long)pa,
                   (unsigned long long)val, (unsigned long long)e->pc);
            printf("   ttbr1=%llx\n", (unsigned long long)e->ttbr1_el1);
            if (armemu_dbg_walk_dump(e, va, desc) == 0) {
                for (int i = 0; i < 4; i++)
                    printf("   L%d desc=%llx\n", i, (unsigned long long)desc[i]);
            } else {
                for (int i = 0; i < 4; i++)
                    printf("   L%d desc=%llx\n", i, (unsigned long long)desc[i]);
                printf("   walk failed\n");
            }
        }
    }
    if (!fixmap && !patch) return;
    if (logbuf.n < NLOG) {
        struct { uint64_t va, pa, val; int bytes, is_w, walked; } *p =
            &logbuf.e[logbuf.n++];
        p->va = va; p->pa = pa; p->val = val;
        p->bytes = bytes; p->is_w = is_write; p->walked = walked;
    }
}

static void dump(void) {
    for (int i = 0; i < logbuf.n; i++) {
        printf("[%3d] %s va=%llx pa=%llx bytes=%d val=%llx walked=%d\n", i,
               logbuf.e[i].is_w ? "W" : "R",
               (unsigned long long)logbuf.e[i].va,
               (unsigned long long)logbuf.e[i].pa,
               logbuf.e[i].bytes,
               (unsigned long long)logbuf.e[i].val,
               logbuf.e[i].walked);
    }
}

int main(void) {
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, out_cb, NULL);
    uint64_t entry;
    if (armemu_boot_setup(e, img, sz, dtb, dsz, &entry) != 0) { printf("setup fail\n"); return 1; }
    emu64_set_mem_hook(e, memhook, e);
    int rc = emu64_run(e, entry, 3000000000ull);
    printf("[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    printf("legacy-fallback writes (MMU on, mmu_walk failed): %llu\n",
           (unsigned long long)n_legacy_w);
    printf("legacy samples (va pa pc):\n");
    for (int i = 0; i < legacy.n; i++)
        printf("  l[%2d] va=%llx pa=%llx pc=%llx\n", i,
               (unsigned long long)legacy.w[i].va,
               (unsigned long long)legacy.w[i].pa,
               (unsigned long long)legacy.w[i].pc);
    printf("PUD-page (PA 0x43fff000) writes sampled=%d (watch enabled=%d):\n",
           npudw, watch_pud_w);
    for (int i = 0; i < npudw; i++)
        printf("  p[%2d] va=%llx pa=%llx val=%llx pc=%llx\n", i,
               (unsigned long long)pudw[i].va,
               (unsigned long long)pudw[i].pa,
               (unsigned long long)pudw[i].val,
               (unsigned long long)pudw[i].pc);
    dump();
    printf("last %d accesses (ring, oldest first):\n", 4096);
    for (int i = 0; i < 4096; i++) {
        int k = (ri + i) % 200;
        printf("  r[%3d] %s va=%llx pa=%llx val=%llx pc=%llx walked=%d\n", i,
               ring[k].is_w ? "W" : "R",
               (unsigned long long)ring[k].va,
               (unsigned long long)ring[k].pa,
               (unsigned long long)ring[k].val,
               (unsigned long long)ring[k].pc,
               ring[k].walked);
    }
    return 0;
}
