/* diag_r32c.c — r32：timer_irq 差分回归红（pc=0x1600=VBAR+0x400 说明发生了
 * EL0 SVC 向量化）。本探针盯 EL 首次变 0 的现场与 ERET 来源。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r32c tools/diag_r32c.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

static armemu_machine *M;
static int zeros, saw_timer_ok;

static void hook(void *user) {
    armemu_machine_tick(M);
    emu64 *e = (emu64 *)user;
    static int last_el = 1;
    if (e->el == 0 && last_el != 0) {
        fprintf(stderr, "[EL->0 #%d] pc=%llx elr_el1=%llx spsr_el1=%llx\n", ++zeros,
                (unsigned long long)e->pc, (unsigned long long)e->elr_el[1],
                (unsigned long long)e->spsr_el[1]);
        if (zeros > 8) { e->halted = 1; return; }
    }
    /* fin 前最后一个打印：观测后续窗口 */
    if (e->el == 1 && (e->pc == 0x1058 || e->pc == 0x105c || e->pc == 0x1060))
        fprintf(stderr, "[fin区 pc=%llx el=%d x0=%llx]\n", (unsigned long long)e->pc,
                e->el, (unsigned long long)e->x[0]);
    last_el = e->el;
}

int main(int argc, char **argv) {
    FILE *f = fopen("build/timer_irq.bin", "rb");
    if (!f) { printf("no blob\n"); return 1; }
    unsigned char blob[65536];
    size_t n = fread(blob, 1, sizeof blob, f); fclose(f);
    emu64 *e = emu64_new(1u << 20);
    emu64_on_output(e, out_cb, NULL);
    M = armemu_machine_default(e);
    emu64_load(e, blob, n, 0x1000);
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, 0x1000, 1000000);
    printf("\n[rc=%d pc=%llx halted=%d zeros=%d]\n", rc, (unsigned long long)e->pc,
           e->halted, zeros);
    armemu_machine_free(M);
    emu64_free(e);
    return 0;
}
