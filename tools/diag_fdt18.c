/* diag_fdt18.c — r18：SP 修复后 fixmap_remap_fdt 读 DTB magic 失败的诊断。
 * 观测：函数入口 x0(fdt_pa)、建表调用 0x803b204 入参、magic 比对点 0x966a500
 * 的 w1(实际读值)/w0(期望 0xedfe0dd0)。5e8 预算快速运行。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_fdt18 tools/diag_fdt18.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

static int n_ent, n_cmp, n_map;
static int in_remap;

static void memhook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    (void)user;
    /* 从启动即盯 DTB 页（0x41f6e000..e008）的写入者 */
    if (is_write && pa >= 0x41f6e000ull && pa < 0x41f6e008ull) {
        emu64 *e = (emu64 *)user;
        printf("  [DTB W] pa=%llx val=%llx pc=%llx lr=%llx walked=%d\n",
               (unsigned long long)pa, (unsigned long long)val,
               (unsigned long long)e->pc, (unsigned long long)e->x[30],
               walked);
    }
    /* remap_fdt 期间：盯 fixmap pgtable 窗口（da33xxx）与 magic 读（dd6e000） */
    if (!in_remap) return;
    if (is_write && va >= 0xfffffbfffda33000ull && va < 0xfffffbfffda34000ull)
        printf("  [pgtbl W] va=%llx pa=%llx val=%llx walked=%d\n",
               (unsigned long long)va, (unsigned long long)pa,
               (unsigned long long)val, walked);
    if (!is_write && va >= 0xfffffbfffdd6e000ull && va < 0xfffffbfffdd6f000ull)
        printf("  [magic R] va=%llx pa=%llx walked=%d bytes=%d\n",
               (unsigned long long)va, (unsigned long long)pa, walked, bytes);
}

static void hook(void *user) {
    emu64 *e = user;
    /* x21（fdt 指针）变化追踪：定位谁把它改成 0x41f6e000 */
    static uint64_t last_x21;
    static int first = 1, nchg;
    if (first) { last_x21 = e->x[21]; first = 0; }
    if (e->x[21] != last_x21 && nchg < 20) {
        printf("  [x21 chg] pc=%llx x21: %llx -> %llx\n",
               (unsigned long long)e->pc, (unsigned long long)last_x21,
               (unsigned long long)e->x[21]);
        last_x21 = e->x[21];
        nchg++;
    }
    if (e->pc == 0xffff80000966a470ull) { n_ent++; in_remap = 1; }
    if (e->pc == 0xffff80000966a498ull) in_remap = 0;   /* 失败返回 */
    if (e->pc == 0xffff80000966a470ull && n_ent++ < 3) {
        printf("remap_fdt entry: x0(fdt_pa)=%llx\n", (unsigned long long)e->x[0]);
        uint8_t *m = e->mem;
        printf("  mem@fdt_pa: %02x%02x%02x%02x (expect 1f 20 03 d5... wait DTB magic edfe0dd0)\n",
               m[e->x[0]], m[e->x[0]+1], m[e->x[0]+2], m[e->x[0]+3]);
        printf("  mem@41f6e000: %02x %02x %02x %02x\n",
               m[0x41f6e000], m[0x41f6e001], m[0x41f6e002], m[0x41f6e003]);
    }
    if (e->pc == 0xffff80000803b204ull && n_map++ < 3)
        printf("create_mapping: x0=%llx x1(pgdp?)=%llx x2(va?)=%llx x3=%llx x4=%llx\n",
               (unsigned long long)e->x[0], (unsigned long long)e->x[1],
               (unsigned long long)e->x[2], (unsigned long long)e->x[3],
               (unsigned long long)e->x[4]);
    if (e->pc == 0xffff80000966a500ull && n_cmp++ < 3)
        printf("magic cmp: w1(read)=%llx w0(expect)=%llx x20=%llx x21=%llx -> %s\n",
               (unsigned long long)(e->x[1] & 0xFFFFFFFF),
               (unsigned long long)(e->x[0] & 0xFFFFFFFF),
               (unsigned long long)e->x[20], (unsigned long long)e->x[21],
               ((e->x[1] & 0xFFFFFFFF) == (e->x[0] & 0xFFFFFFFF)) ? "eq" : "ne");
}

static void out_cb(const char *s, void *user) {
    (void)user;
    if (strstr(s, "Linux version") || strstr(s, "Booting") || strstr(s, "Error"))
        fputs(s, stdout);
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
    emu64_set_step_hook(e, hook, e);
    emu64_set_mem_hook(e, memhook, e);
    int rc = emu64_run(e, entry, 500000000ull);
    printf("[rc=%d err=%d pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc);
    return 0;
}
