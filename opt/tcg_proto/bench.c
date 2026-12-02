/* bench.c — 加速比采集：同一程序分别跑解释器与翻译层（直链全速），
 * inst/s = 动态指令数 / 墙钟时间（指令数取自解释器精确计数）。
 * 用法：./bench prog.bin [repeat] */
#define _POSIX_C_SOURCE 199309L
#include "tcg_proto.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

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

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "用法: %s prog.bin\n", argv[0]); return 1; }
    uint8_t *bin; size_t len;
    if (load_file(argv[1], &bin, &len) != 0) return 1;

    /* 解释器基线 */
    tcg_cpu *ri = tcg_cpu_new();
    tcg_load_bin(ri, bin, len, 0x1000);
    double t0 = now_s();
    int rci = mini_run(ri, 0x1000, 2000000000ull);
    double t1 = now_s();
    if (rci != 0) { fprintf(stderr, "%s: 解释器异常退出\n", argv[1]); return 1; }
    uint64_t insns = ri->insns;
    double t_interp = t1 - t0;
    printf("%-22s 动态指令数=%llu\n", argv[1], (unsigned long long)insns);
    printf("  解释器:   %8.3f s  %12.2f M inst/s\n", t1 - t0,
           (double)insns / (t1 - t0) / 1e6);

    /* 翻译层（预热一次消除首译成本后计时） */
    tcg_cpu *rj = tcg_cpu_new();
    tcg_load_bin(rj, bin, len, 0x1000);
    tcg_run(rj, 0x1000, 2000000000ull);   /* 预热/统计 */
    uint64_t ntr = rj->n_translate, nlk = rj->n_linked;

    t0 = now_s();
    int rc = tcg_run(rj, 0x1000, 2000000000ull);
    t1 = now_s();
    if (rc != 0) { fprintf(stderr, "%s: 翻译层异常退出\n", argv[1]); return 1; }
    printf("  翻译层:   %8.3f s  %12.2f M inst/s\n", t1 - t0,
           (double)insns / (t1 - t0) / 1e6);
    double speedup = (t1 - t0) > 0 ? t_interp / (t1 - t0) : 0.0;
    (void)speedup;
    printf("  加速比:   %8.2fx   (TB=%d, 首译=%llu, 直链补丁=%llu)\n",
           speedup, rj->ntbs,
           (unsigned long long)ntr, (unsigned long long)nlk);
    tcg_cpu_free(ri); tcg_cpu_free(rj); free(bin);
    return 0;
}
