/* diag_r36.c — r36 探针：busybox TLS 停点 [0x5efc70]=GOT → [0x5f84c0]=0 追踪。
 * mem_hook 监视 G1(0x5efc70)/G2(0x5f84c0) 全部访存；step_hook 记录
 * 0x404e9c（init 调用点）/0x4677e0（list 自环初始化）/0x46780c（崩溃 callee）命中。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r36 tools/diag_r36.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "arm64_internal.h"
#include "machine.h"

static unsigned long g_pa;
static int armed, armed_n;
static void peek(emu64 *e, const char *tag) {
    if (!g_pa) return;
    unsigned long long v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | e->mem[g_pa + i];
    fprintf(stderr, "[peek %s] pa=%llx qword=%llx\n", tag, (unsigned long long)g_pa, v);
}

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

static emu64 *E;
static int init_hits, callee_hits, caller_hits;
static unsigned long long n_mem;
#define WATCH_MAX 64
static unsigned long long watch_n;

static void mem_cb(void *user, unsigned long va, unsigned long pa,
                   int bytes, unsigned long val, int is_write, int walked) {
    (void)user; (void)pa;
    unsigned long page = pa >> 12;
    if (page == 0x41f730ul || page == 0x41f72ful) {
        if (watch_n++ < WATCH_MAX)
            fprintf(stderr, "[PAGEmem %s] va=%llx pa=%llx bytes=%d val=%llx pc=%llx\n",
                    is_write ? "W" : "R", (unsigned long long)va,
                    (unsigned long long)pa, bytes, (unsigned long long)val,
                    (unsigned long long)E->pc);
    }
    if (va == 0x5f84c0ull) g_pa = pa;
    if (armed && is_write && (va >> 32) != 0xffff8000ul >> 32) {
        if (armed_n++ < 200)
            fprintf(stderr, "[W-EL0] va=%llx pa=%llx val=%llx pc=%llx\n",
                    (unsigned long long)va, (unsigned long long)pa,
                    (unsigned long long)val, (unsigned long long)E->pc);
    }
    if (va == 0x5efc70ull || va == 0x5f84c0ull) {
        if (watch_n++ < WATCH_MAX)
            fprintf(stderr, "[G %s] va=%llx pa=%llx bytes=%d val=%llx walked=%d pc=%llx\n",
                    is_write ? "W" : "R", (unsigned long long)va, (unsigned long long)pa, bytes, (unsigned long long)val, walked,
                    (unsigned long long)E->pc);
    }
}

static void hook(void *user) {
    emu64 *e = (emu64 *)user;
    if (e->pc == 0x404e9cull && caller_hits++ < 4)
        fprintf(stderr, "[caller] pc=404e9c x0=%llx\n", (unsigned long long)e->x[0]);
    if (e->pc == 0x4677e0ull && init_hits++ < 4)
        fprintf(stderr, "[init] enter pc=4677e0 x0=%llx\n", (unsigned long long)e->x[0]);
    if (e->pc == 0x46780cull && callee_hits++ < 4) {
        armed = 0;
        fprintf(stderr, "[callee] enter pc=46780c x0=%llx\n", (unsigned long long)e->x[0]);
    }
    if (e->pc >= 0x467808ull && e->pc <= 0x46782cull && e->el == 0) {
        static int tight;
        if (tight++ < 40) peek(e, "tight");
    }
    if (e->pc == 0x46782cull && callee_hits) peek(e, "at-46782c");
    if (e->pc == 0x467808ull && init_hits == 1 && e->el == 0) peek(e, "init-ret"); armed = 1;
    if (callee_hits || init_hits) {
        if (e->el != 0 || 1) { /* keep going */ }
    }
}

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
    emu64_set_mem_hook(e, mem_cb, NULL);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, budget);
    printf("\n[rc=%d err=%d pc=%llx caller=%d init=%d callee=%d watch=%llu]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc,
           caller_hits, init_hits, callee_hits, watch_n);
    emu64_free(e);
    return 0;
}
