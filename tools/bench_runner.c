/* bench_runner.c — arm-emu 解释器/JIT 吞吐采集（波5 JIT-01）
 *
 * 用法：build/bench_runner <prog.bin> [rounds] [entry] [mem_mb]
 *   prog.bin  aarch64 裸机程序（tools/asm.py 生成，.org 地址即 entry）
 *   rounds    计时轮数（默认 3），每轮新建 emu64 实例、只计 emu64_run 墙钟
 *   entry     入口地址（默认 0x1000）
 *   mem_mb    客户机内存 MB（默认 4）
 *
 * 输出（CSV，供 tools/bench.py 解析）：
 *   round,secs,insns,mips
 *   ...
 *   median,secs,insns,mips
 *
 * 指令数取自内核精确计数 emu64_cycles()（每执行一条指令自增一次）。
 */
#define _POSIX_C_SOURCE 199309L
#include "arm64.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int load_file(const char *path, uint8_t **out, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return -1; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long n = ftell(f);
    if (n < 0) { fclose(f); return -1; }
    rewind(f);
    uint8_t *buf = malloc((size_t)n ? (size_t)n : 1);
    if (!buf) { fclose(f); return -1; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return -1; }
    fclose(f);
    *out = buf;
    *len = (size_t)n;
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "用法: %s <prog.bin> [rounds] [entry] [mem_mb]\n", argv[0]);
        return 2;
    }
    const char *path = argv[1];
    int rounds = (argc > 2) ? atoi(argv[2]) : 3;
    uint64_t entry = (argc > 3) ? strtoull(argv[3], NULL, 0) : 0x1000ull;
    size_t mem_mb = (argc > 4) ? (size_t)strtoul(argv[4], NULL, 0) : 4ul;

    if (rounds < 1) rounds = 1;
    uint8_t *bin = NULL;
    size_t blen = 0;
    if (load_file(path, &bin, &blen) != 0) return 2;

    double *mips = calloc((size_t)rounds, sizeof(double));
    double *secs = calloc((size_t)rounds, sizeof(double));
    uint64_t insns_total = 0;
    if (!mips || !secs) return 2;

    printf("round,secs,insns,mips\n");
    for (int r = 0; r < rounds; r++) {
        emu64 *e = emu64_new(mem_mb << 20);
        if (!e) { fprintf(stderr, "emu64_new failed\n"); return 2; }
        if (emu64_load(e, bin, blen, entry) != 0) {
            fprintf(stderr, "%s: emu64_load 失败\n", path);
            return 2;
        }
        double t0 = now_s();
        int rc = emu64_run(e, entry, UINT64_MAX);
        double t1 = now_s();
        uint64_t n = emu64_cycles(e);
        double dt = t1 - t0;
        if (rc != 0) {
            fprintf(stderr, "%s: emu64_run rc=%d err=%d\n", path, rc, emu64_last_error(e));
            return 3;
        }
        insns_total = n;
        secs[r] = dt;
        mips[r] = (dt > 0.0) ? (double)n / dt / 1e6 : 0.0;
        printf("%d,%.6f,%llu,%.3f\n", r, dt, (unsigned long long)n, mips[r]);
        emu64_free(e);
    }

    /* 取中位数：mips 与 secs 成对排序，避免中位数错位 */
    for (int i = 1; i < rounds; i++) {
        double v = mips[i], s = secs[i];
        int j = i - 1;
        while (j >= 0 && mips[j] > v) {
            mips[j + 1] = mips[j];
            secs[j + 1] = secs[j];
            j--;
        }
        mips[j + 1] = v;
        secs[j + 1] = s;
    }
    double med = mips[rounds / 2];
    printf("median,%.6f,%llu,%.3f\n", secs[rounds / 2], (unsigned long long)insns_total, med);
    free(mips);
    free(secs);
    free(bin);
    return 0;
}
