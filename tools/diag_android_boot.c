/* diag_android_boot.c — 波11 L4b：定位 Android ACK 内核早期 BUG 调用链
 *
 * 用法: ./build/diag_android_boot <boot.img> <vendor_boot.img> <init_boot.img>
 * 在 brk #0x800（BUG/WARN）处触发，打印最近 PC 环、x30/sp 及若干寄存器，
 * 用于把崩溃点映射回内核文件偏移反汇编。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arm64.h"
#include "arm64_internal.h"

#define RING 200000
static uint64_t g_ring[RING];
static int g_n;
static emu64 *g_e;
static int g_dumped;
static uint64_t g_r2[512]; static int g_n2;

static uint64_t rd_u64(emu64 *e, uint64_t va) {
    /* 仅用于 STACK 读取：优先走页表/回落 */
    uint64_t pa = va;
    if (va >= 0xFFFFFFC008000000ull && va < 0xFFFFFFC008000000ull + e->memsz)
        pa = va - 0xFFFFFFC008000000ull + 0x40000000ull;
    else if (va >= 0xFFFF800008000000ull && va < 0xFFFF800008000000ull + e->memsz)
        pa = va - 0xFFFF800008000000ull + 0x40000000ull;
    if (pa + 8 > e->memsz) return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
    return v;
}

static int g_uart_writes;
static void memhook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    (void)user; (void)va; (void)walked;
    if (is_write && pa >= 0x09000000ull && pa < 0x09001000ull && g_uart_writes < 64) {
        printf("[uart wr] pa=%llx bytes=%d val=%llx\n",
               (unsigned long long)pa, bytes, (unsigned long long)val);
        g_uart_writes++;
    }
}

static void hook(void *user) {
    (void)user;
    uint64_t pc = g_e->pc;
    int idx = g_n % RING;
    g_ring[idx] = pc;
    g_n++;
    /* 首次进入异常向量区（VBAR 附近低地址段）时，回看故障现场 */
    if (!g_dumped && pc >= 0xffffffc009af5d0cull && pc < 0xffffffc009af5e30ull) {
        g_dumped = 1;
        int n = g_n < RING ? g_n : RING;
        {
            uint64_t p = g_e->x[0];
            printf("D arg x0=%llx\n", (unsigned long long)p);
            /* 尝试 VA 回落读前 32 字节 */
            uint64_t pa = p;
            if (pa >= 0xffffffc008000000ull && pa < 0xffffffc008000000ull + g_e->memsz)
                pa -= 0xffffffc008000000ull - 0x40000000ull;
            if (pa + 32 <= g_e->memsz) {
                printf("obj bytes:");
                for (int i = 0; i < 32; i++) printf(" %02x", g_e->mem[pa + i]);
                printf("\n");
            }
        }
        printf("enter-D pcs:\n");
        for (int i = n - 1; i >= 0 && i >= n - 60; i--)
            printf("  %llx\n", (unsigned long long)g_ring[i % RING]);
        fflush(stdout);
    }
    if (pc == 0xffffffc009afaf24ull) {
        printf("[panic-brk] x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx\n",
               (unsigned long long)g_e->x[0], (unsigned long long)g_e->x[1],
               (unsigned long long)g_e->x[2], (unsigned long long)g_e->x[3],
               (unsigned long long)g_e->x[4], (unsigned long long)g_e->x[5]);
        int n = g_n < RING ? g_n : RING;
        printf("pre-panic pcs:\n");
        for (int i = n - 1; i >= 0 && i >= n - 80; i--)
            printf("  %llx\n", (unsigned long long)g_ring[i % RING]);
        fflush(stdout);
        exit(0);
    }
    if (!g_dumped && g_e->vbar_el1 && pc >= g_e->vbar_el1 && pc < g_e->vbar_el1 + 0x800) {
        g_dumped = 1;
        printf("[enter-vec] pc=%llx el=%d esr=%llx elr=%llx\n",
               (unsigned long long)pc, g_e->el & 3,
               (unsigned long long)g_e->esr_el1,
               (unsigned long long)g_e->elr_el[1]);
        int n = g_n < RING ? g_n : RING;
        printf("pre-vector pcs:\n");
        for (int i = n - 1; i >= 0 && i >= n - 64; i--)
            printf("  %llx\n", (unsigned long long)g_ring[i % RING]);
        fflush(stdout);
    }
    if (pc >= 0xffffffc00901d500ull && pc < 0xffffffc00901db00ull)
        g_r2[g_n2 % 512] = pc, g_n2++;
    if (pc == 0xffffffc00901d98cull) {
        printf("parse-path:\n");
        for (int i = 0; i < g_n2 && i < 512; i++) printf("  %llx\n", (unsigned long long)g_r2[i]);
        fflush(stdout);
        uint64_t p = g_e->x[8];
        uint64_t pa = p;
        if (pa >= 0xffffffc008000000ull && pa < 0xffffffc008000000ull + g_e->memsz)
            pa = pa - 0xffffffc008000000ull + 0x40000000ull;
        unsigned char ch = (pa + 1 <= g_e->memsz) ? g_e->mem[pa] : 0;
        printf("[warn-site] fmt=%llx msg=%llx off-char=%02x '%c'\n",
               (unsigned long long)g_e->x[8], (unsigned long long)g_e->x[0],
               ch, (ch >= 32 && ch < 127) ? ch : '.');
        fflush(stdout);
    }
    if (g_e->last_err == ARMEMU_ERR_ILLEGAL_INSN || g_e->pc == 0xffffffc00901d994ull || g_e->cur_insn == 0xD4210000u) {
        printf("[bug] pc=%llx err=%d vbar=%llx elr=%llx esr=%llx el=%d\n",
               (unsigned long long)pc, g_e->last_err,
               (unsigned long long)g_e->vbar_el1,
               (unsigned long long)g_e->elr_el[1],
               (unsigned long long)g_e->esr_el1, g_e->el & 3);
        printf("regs: x0=%llx x1=%llx x2=%llx x3=%llx x8=%llx x21=%llx x30=%llx sp=%llx\n",
               (unsigned long long)g_e->x[0], (unsigned long long)g_e->x[1],
               (unsigned long long)g_e->x[2], (unsigned long long)g_e->x[3],
               (unsigned long long)g_e->x[8], (unsigned long long)g_e->x[21],
               (unsigned long long)g_e->x[30], (unsigned long long)g_e->sp[1]);
        printf("stack:\n");
        uint64_t sp = g_e->sp[1];
        for (int i = 0; i < 12; i++)
            printf("  sp+%02x = %llx\n", i * 8,
                   (unsigned long long)rd_u64(g_e, sp + i * 8));
        printf("recent pcs:\n");
        int n = g_n < RING ? g_n : RING;
        for (int i = n - 1; i >= 0 && i >= n - RING; i--)
            printf("  %llx\n", (unsigned long long)g_ring[i % RING]);
        fflush(stdout);
    }
}

static uint8_t *readf(const char *p, size_t *sz) {
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(n);
    if (fread(b, 1, n, f) != (size_t)n) exit(2);
    fclose(f);
    *sz = n;
    return b;
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s boot vendor_boot init_boot\n", argv[0]); return 2; }
    size_t bs, vs, is;
    uint8_t *boot = readf(argv[1], &bs);
    uint8_t *vb = readf(argv[2], &vs);
    uint8_t *ib = readf(argv[3], &is);
    const uint64_t memsz = 0x40000000ull + (1ull << 30) + (64ull << 20);
    emu64 *e = emu64_new(memsz);
    g_e = e;
    uint64_t entry;
    if (armemu_boot_android_setup(e, boot, bs, vb, vs, ib, is, NULL, 0, &entry) != 0) {
        printf("setup fail\n");
        return 1;
    }
    emu64_set_mem_hook(e, memhook, e);
    emu64_set_step_hook(e, hook, e);
    int rc = emu64_run(e, entry, 5000000ull);
    {
        uint64_t fp = g_e->x[29];
        printf("fp-chain from x29=%llx:\n", (unsigned long long)fp);
        for (int i = 0; i < 12 && fp; i++) {
            uint64_t nfp = rd_u64(g_e, fp);
            uint64_t lr  = rd_u64(g_e, fp + 8);
            printf("  [%d] fp=%llx ret=%llx\n", i, (unsigned long long)fp,
                   (unsigned long long)lr);
            fp = nfp;
        }
    }
    {
        const char *needles[] = {"Linux version 6.1.23", "Booting Linux",
                                 "Kernel command line", "bootconfig",
                                 "random:", "crng", "Machine model", NULL};
        for (int k = 0; needles[k]; k++) {
            uint8_t *pos = g_e->mem;
            size_t len = strlen(needles[k]);
            int hits = 0;
            for (size_t i = 0; i + len < g_e->memsz; i++) {
                if (memcmp(pos + i, needles[k], len) == 0) {
                    if (hits < 3)
                        printf("mem-hit[%s] @pa=%.16llx\n", needles[k],
                               (unsigned long long)i);
                    hits++;
                }
            }
            if (hits) printf("mem-hit[%s] total=%d\n", needles[k], hits);
        }
    }
    {
        uint64_t base = 0x41e23000ull;
        printf("logdump:\n");
        for (uint64_t a = base; a < base + 0x2000; a += 16) {
            char asc[17]; int pr = 0;
            for (int k = 0; k < 16; k++) {
                unsigned char c = g_e->mem[a + k];
                if (c >= 32 && c < 127) { asc[k] = (char)c; pr++; }
                else asc[k] = '.';
            }
            asc[16] = 0;
            if (pr > 8)
                printf("%llx  %s\n", (unsigned long long)a, asc);
        }
    }
    printf("[rc=%d err=%d last_pc=%llx]\n", rc, emu64_last_error(e),
           (unsigned long long)emu64_pc(e));
    return 0;
}
