/* diag_r48.c — r48 取证探针：step_hook 在 pc==异常向量入口（VBAR_EL1+0x400，
 * 来自低 EL 的同步异常：el0_da / el0_svc 等）时快照 elr_el[1]/far_el1/esr_el1/
 * spsr_el[1] + 用户态寄存器（x0..x8, sp）+ elr 处的用户态指令字（经 armemu_dbg_
 * walk_dump 翻译，均在内核 mrs 读取之前）。目标：拿到 r45 基线 init SIGSEGV
 * 的故障指令与访存地址。纪律：所有打印限容（事件上限 + 环形缓冲）。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r48 tools/diag_r48.c \
 *       core/arm64.c core/machine.c core/boot.c */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static armemu_machine *M;
static long long budget;
#define MAX_EVT 160
static long evt_n;

/* 读取用户态 VA 处 4 字节指令字（经公开 debug 翻译），失败返回 0 */
static uint32_t rd_user_insn(emu64 *e, uint64_t va) {
    uint64_t desc[4];
    if (armemu_dbg_walk_dump(e, va, desc) != 0) return 0;
    uint64_t pa = (desc[3] & 0xFFFFFFFFF000ull) | (va & 0xFFFull);
    if (pa + 4 > e->memsz) return 0;
    uint32_t w;
    memcpy(&w, e->mem + pa, 4);
    return w;
}

#define RING 160
static struct { long long n; uint64_t esr, far, elr, spsr, sp;
    uint64_t x[9]; uint32_t insn; } ring[RING];
static long long n_evt;

static void snap_event(emu64 *e) {
    /* 环形缓冲：保留最后 RING 条（含致命中止），停机后统一输出 */
    if (n_evt < RING) {} else memmove(ring, ring + 1, (RING - 1) * sizeof(ring[0]));
    long long i = n_evt < RING ? n_evt : RING - 1;
    ring[i].n = n_evt;
    ring[i].esr = e->esr_el1; ring[i].far = e->far_el1; ring[i].elr = e->elr_el[1];
    ring[i].spsr = e->spsr_el[1]; ring[i].sp = e->sp[0];
    for (int k = 0; k < 9; k++) ring[i].x[k] = e->x[k];
    ring[i].insn = rd_user_insn(e, e->elr_el[1]);
    n_evt++;
}
static void ring_flush(void) {
    for (long long i = 0; i < n_evt && i < RING; i++) {
        printf("[EVT %lld] ec=%llx fsc=%llx wnr=%lld elr=%llx far=%llx spsr=%llx "
               "insn=%08x sp=%llx x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx "
               "x6=%llx x7=%llx x8=%llx\n",
               ring[i].n, (unsigned long long)(ring[i].esr >> 26),
               (unsigned long long)(ring[i].esr & 0x3F),
               (unsigned long long)((ring[i].esr >> 6) & 1),
               (unsigned long long)ring[i].elr, (unsigned long long)ring[i].far,
               (unsigned long long)ring[i].spsr, ring[i].insn,
               (unsigned long long)ring[i].sp, (unsigned long long)ring[i].x[0],
               (unsigned long long)ring[i].x[1], (unsigned long long)ring[i].x[2],
               (unsigned long long)ring[i].x[3], (unsigned long long)ring[i].x[4],
               (unsigned long long)ring[i].x[5], (unsigned long long)ring[i].x[6],
               (unsigned long long)ring[i].x[7], (unsigned long long)ring[i].x[8]);
    }
}

static int cap = 0;
static long long cap_n = 0;
#define CAP_MAX 800
static uint64_t cap_pc[CAP_MAX];

static void step_hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    budget++;
    /* 来自低 EL 的同步异常向量入口：此刻 elr/far/esr 已由模拟器写入、
     * 内核入口尚未 mrs —— 快照窗口正确 */
    if ((e->el & 3) == 1 && e->pc == (e->vbar_el1 + 0x400)) {
        snap_event(e);
        long long last = n_evt < RING ? n_evt - 1 : RING - 1;
        if (!cap && ring[last].far == 0x1a400000ull) {
            cap = 1;
            printf("[CAPTURE] far=1a400000 esr=%llx elr=%llx\n",
                   (unsigned long long)ring[last].esr,
                   (unsigned long long)ring[last].elr);
        }
    }
    if (cap && cap_n < CAP_MAX)
        cap_pc[cap_n++] = e->pc;
}

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

int main(int argc, char **argv) {
    unsigned long long b = argc > 1 ? strtoull(argv[1], 0, 0) : 3000000000ull;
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
    M = armemu_machine_default(e);
    emu64_set_step_hook(e, step_hook, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, b);
    ring_flush();
    printf("[CAPTURE] %lld kernel pcs\n", cap_n);
    for (long long i = 0; i < cap_n && i < CAP_MAX; i++)
        printf("[KPC %lld] %llx\n", i, (unsigned long long)cap_pc[i]);
    for (int w = 0; w < 2; w++) {
        uint64_t va = w ? 0x1a400000ull : 0x1a3ff000ull;
        uint64_t desc[4];
        printf("[ENDWALK va=%llx rc=%d]\n", (unsigned long long)va,
               armemu_dbg_walk_dump(e, va, desc));
    }
    printf("\n[rc=%d err=%d pc=%llx el=%d halted=%d budget>=%lld events=%lld]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, (int)(e->el & 3),
           e->halted, budget, evt_n);
    emu64_free(e);
    return 0;
}
