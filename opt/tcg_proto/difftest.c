/* difftest.c — 差分对拍：
 *   1) 逐条追踪：解释器 mini_step vs 翻译层单指令 TB，每条指令后比对
 *      X0–X30 / PC / NZCV（NZCV 含懒 V 重算路径）；
 *   2) 终态：解释器全程 vs 翻译层直链全速全程，比对全部寄存器与内存 CRC。
 * 用法：./difftest prog.bin [prog2.bin ...]   退出码 0 = 全绿 */
#include "tcg_proto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int load_file(const char *path, uint8_t **out, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return -1; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return -1; }
    uint8_t *buf = malloc((size_t)n ? (size_t)n : 1);
    if (!buf) { fclose(f); return -1; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return -1; }
    fclose(f);
    *out = buf; *len = (size_t)n;
    return 0;
}

#define MAX_STEPS 5000000

static int state_diff(const tcg_cpu *a, const tcg_cpu *b, int step, const char *path) {
    if (a->pc != b->pc) {
        fprintf(stderr, "%s: step %d PC 分歧 interp=%llx jit=%llx\n", path, step,
                (unsigned long long)a->pc, (unsigned long long)b->pc);
        return -1;
    }
    for (int r = 0; r < 32; r++)
        if (a->x[r] != b->x[r]) {
            fprintf(stderr, "%s: step %d X%d 分歧 interp=%llx jit=%llx\n", path, step, r,
                    (unsigned long long)a->x[r], (unsigned long long)b->x[r]);
            return -1;
        }
    if (a->nzcv != tcg_nzcv(b)) {
        fprintf(stderr, "%s: step %d NZCV 分歧 interp=%x jit=%x\n", path, step,
                a->nzcv, tcg_nzcv(b));
        return -1;
    }
    return 0;
}

static int difftest_one(const char *path) {
    uint8_t *bin; size_t len;
    if (load_file(path, &bin, &len) != 0) return -1;

    tcg_cpu *ri = tcg_cpu_new();   /* 解释器 */
    tcg_cpu *rj = tcg_cpu_new();   /* 翻译层 */
    tcg_load_bin(ri, bin, len, 0x1000);
    tcg_load_bin(rj, bin, len, 0x1000);
    ri->pc = rj->pc = 0x1000;      /* 程序入口（dt_*.asm 的 .org 0x1000） */
    rj->jit_on = 1;
    rj->no_link = 1;               /* trace 模式禁链：保证一次调用恰好一条指令 */
    rj->tb_insn_limit = 1;         /* 逐条追踪模式 */

    /* —— 1) 逐条对拍 —— */
    if (tcg_jit_init(rj) != 0) return -1;
    int step = 0, fail = 0;
    while (!ri->halted && step < MAX_STEPS) {
        int si = mini_step(ri);
        int sj = tcg_run(rj, rj->pc, 1);   /* 单指令 TB：0=halted，1=正常走完一步 */
        if (si != 0 || sj < 0) {
            fprintf(stderr, "%s: step %d 执行异常 interp=%d jit=%d\n", path, step, si, sj);
            fail = 1;
            break;
        }
        step++;
        if (state_diff(ri, rj, step, path) != 0) { fail = 1; break; }
    }
    if (!fail)
        printf("%s: 逐条对拍 %d 条指令 全绿 (翻译 %llu 次, 直链 %llu 处)\n",
               path, step, (unsigned long long)rj->n_translate, (unsigned long long)rj->n_linked);

    /* —— 2) 终态对拍（解释器已 halted；翻译层全速重跑） —— */
    tcg_cpu *rj2 = tcg_cpu_new();
    tcg_load_bin(rj2, bin, len, 0x1000);
    rj2->tb_insn_limit = 0;        /* 正常块大小 + 直链 */
    if (tcg_run(rj2, 0x1000, MAX_STEPS) == -1) fail = 1;
    if (!fail && state_diff(ri, rj2, -1, path) != 0) fail = 1;
    if (!fail) {
        /* 内存一致性：整块 CRC 级比对 */
        if (memcmp(ri->mem, rj2->mem, TCG_MEMSZ) != 0) {
            fprintf(stderr, "%s: 内存终态分歧\n", path); fail = 1;
        }
    }
    if (!fail)
        printf("%s: 终态对拍 全绿 (直链模式下 TB=%d)\n", path, rj2->ntbs);

    tcg_cpu_free(rj); tcg_cpu_free(rj2); tcg_cpu_free(ri);
    free(bin);
    return fail ? -1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "用法: %s prog.bin ...\n", argv[0]); return 1; }
    int all_ok = 1;
    for (int i = 1; i < argc; i++)
        if (difftest_one(argv[i]) != 0) { all_ok = 0; printf("%s: FAILED\n", argv[i]); }
    printf(all_ok ? "DIFFTEST ALL GREEN\n" : "DIFFTEST FAILED\n");
    return all_ok ? 0 : 1;
}
