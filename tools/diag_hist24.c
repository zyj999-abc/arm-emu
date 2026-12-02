/* diag_hist24.c — r24：r23 后内核在 mod_node_state（0xffff8000082e6dc0，
 * r23e 停点 0x...6e14 = +0x54）100 亿条时间片耗尽 rc=1 err=0。判定是
 * 热点空转还是正常执行推进：全局 4K 页粒度直方图（hash）+ mod_node_state
 * 区域 8B 粒度细直方图 + 该区域寄存器快照。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_hist24 tools/diag_hist24.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arm64_internal.h"

#define LO 0xffff8000082e6dc0ull   /* mod_node_state */
#define HI 0xffff8000082e6f00ull
#define NFIN  ((HI - LO) / 4)
#define RING 64
#define NPAGE 65536                /* hash 页表：4K 粒度 */

static unsigned long long pages[NPAGE];   /* key: pc>>12 hash */
static unsigned long long pagekey[NPAGE];
static unsigned long long fin[64];
static unsigned long long lrs[16], lrcnt[16];
static unsigned long long total, region_total, iter;
static unsigned long long entry_n, b64_n, taken_n, e68_n, ret_n;
static uint64_t a1, rva[8];
static unsigned long long rcnt[8];
static unsigned p2;
static uint64_t ring[RING];
static unsigned ring_i;

static void memhook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    (void)user; (void)bytes; (void)val; (void)walked; (void)pa;
    if (!is_write) {
        for (int k = 0; k < 8; k++) {
            if (rva[k] == va) { rcnt[k]++; break; }
            if (rcnt[k] == 0) { rva[k] = va; rcnt[k] = 1; break; }
        }
    }
}

static void hook(void *user) {
    emu64 *e = user;
    uint64_t pc = e->pc;
    total++;
    uint64_t key = pc >> 12;
    unsigned h = (unsigned)((key * 2654435761u) & (NPAGE - 1));
    for (int probe = 0; probe < 4; probe++) {
        unsigned i = (h + probe * 1021) & (NPAGE - 1);
        if (pages[i] == 0) { pagekey[i] = key; break; }
        if (pagekey[i] == key) break;
    }
    if (pages[h] && pagekey[h] == key) pages[h]++;
    if (pc == LO + 0x28) {   /* 0x6de8 paciasp: 函数入口，记 lr */
        uint64_t lr = e->x[30];
        for (int k = 0; k < 16; k++) {
            if (lrs[k] == lr) { lrcnt[k]++; break; }
            if (lrcnt[k] == 0) { lrs[k] = lr; lrcnt[k] = 1; break; }
        }
    }
    /* cmpxchg 循环观测：e08 ldrb w5,[x8,x1]（期望旧值）与 e7c ldxrb w0,[x4]（实际值）*/
    if (pc == 0xffff8000082e6de8ull) entry_n++;          /* 函数真实进入 */
    if (pc == 0xffff8000082e6e64ull) {                    /* b.ne df0 */
        b64_n++;
        if (!(e->nzcv & 4)) {
            taken_n++;
            if (taken_n < 11) {
                uint64_t pa = (e->x[4] & 0xFFFFFFFFFFFFull) | 0x40000000ull;
                printf("[TAKEN#%llu] x5=%llx x0=%llx x1=%llx x4=%llx nzcv=%x gbyte(pa=%llx)=%02x\n",
                       (unsigned long long)taken_n,
                       (unsigned long long)e->x[5], (unsigned long long)e->x[0],
                       (unsigned long long)e->x[1], (unsigned long long)e->x[4],
                       e->nzcv, (unsigned long long)pa,
                       pa < e->memsz ? e->mem[pa] : 0xEE);
            }
        }
    }
    if (pc == 0xffff8000082e6e68ull) e68_n++;
    if (pc == 0xffff8000082e6e6cull) ret_n++;
    if (pc == 0xffff8000082e6e08ull) {          /* ldrb w5,[x8,x1] 前 */
        a1 = e->x[8] + e->x[1];
        if (iter < 5)
            printf("[PASS] e08 addr=%llx\n", (unsigned long long)a1);
    }
    if (pc == 0xffff8000082e6e0cull && iter < 5) /* ldrb 后，w5=读值 */
        printf("[PASS] e0c w5=%llx\n", (unsigned long long)e->x[5]);
    if (pc == 0xffff8000082e6e7cull && iter < 5) /* ldxrb 前 */
        printf("[PASS] e7c addr=%llx\n", (unsigned long long)e->x[4]);
    if (pc == 0xffff8000082e6e90ull && iter < 5) /* ldxrb 后（已 and） */
        printf("[PASS] e90 w0=%llx\n", (unsigned long long)e->x[0]);
    if (pc == 0xffff8000082e6e08ull) {          /* ldrb w5,[x8,x1] 前 */
        if (taken_n >= 1 && p2 < 4)
            printf("[P2.%llu] e08 x8=%llx x1=%llx addr=%llx\n", p2,
                   (unsigned long long)e->x[8], (unsigned long long)e->x[1],
                   (unsigned long long)(e->x[8] + e->x[1]));
    }
    if (pc == 0xffff8000082e6e0cull && taken_n >= 1 && p2 < 4)
        printf("[P2.%llu] e0c w5=%llx\n", p2, (unsigned long long)e->x[5]);
    if (pc == 0xffff8000082e6e44ull && taken_n >= 1 && p2 < 4)
        printf("[P2.%llu] e44 x8=%llx x4=%llx addr=%llx\n", p2,
               (unsigned long long)e->x[8], (unsigned long long)e->x[4],
               (unsigned long long)(e->x[8] + e->x[4]));
    if (pc == 0xffff8000082e6e90ull && taken_n >= 1 && p2 < 4) {
        p2++;
        printf("[P2.%llu] e90 w0=%llx\n", p2, (unsigned long long)e->x[0]);
    }
    if (pc == 0xffff8000082e6e08ull && iter < 5)
        printf("[it%llu] e08: x8=%llx x1(tpidr)=%llx addr=%llx\n", iter,
               (unsigned long long)e->x[8], (unsigned long long)e->x[1],
               (unsigned long long)(e->x[8] + e->x[1]));
    if (pc == 0xffff8000082e6e44ull && iter < 5)
        printf("[it%llu] e44: x8=%llx x4(tpidr)=%llx addr=%llx\n", iter,
               (unsigned long long)e->x[8], (unsigned long long)e->x[4],
               (unsigned long long)(e->x[8] + e->x[4]));
    if (pc == 0xffff8000082e6e60ull && iter < 8)
        printf("[it%llu] e60(pre-cmp): x5=%llx x0=%llx nzcv=%x\n", iter,
               (unsigned long long)e->x[5], (unsigned long long)e->x[0], e->nzcv);
    if (pc == 0xffff8000082e6e64ull && iter < 8)
        printf("[it%llu] e64(post-cmp): nzcv=%x\n", iter, e->nzcv);
    if (pc == 0xffff8000082e6e90ull && iter < 5) {
        iter++;
        printf("[it%llu] e90: w0(actual)=%llx w5=%llx\n", iter,
               (unsigned long long)e->x[0], (unsigned long long)e->x[5]);
    }
    if (pc >= LO && pc < HI) {
        ring[ring_i] = pc; ring_i = (ring_i + 1) % RING;
        region_total++;
        uint64_t off = (pc - LO) / 4;
        if (off < NFIN) fin[off]++;
        if (pc == LO + 0x54 && region_total % 10000000ull == 0)
            printf("[mod_node_state#%llu] x0=%llx x1=%llx x2=%llx x3=%llx x19=%llx x20=%llx lr=%llx\n",
                   (unsigned long long)region_total,
                   (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                   (unsigned long long)e->x[2], (unsigned long long)e->x[3],
                   (unsigned long long)e->x[19], (unsigned long long)e->x[20],
                   (unsigned long long)e->x[30]);
    }
}

int main(int argc, char **argv) {
    unsigned long long max = argc > 1 ? strtoull(argv[1], 0, 0) : 2000000000ull;
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    emu64_on_output(e, NULL, NULL);
    uint64_t entry;
    if (armemu_boot_setup(e, img, sz, dtb, dsz, &entry) != 0) { printf("setup fail\n"); return 1; }
    emu64_set_step_hook(e, hook, e);
    emu64_set_mem_hook(e, memhook, e);
    int rc = emu64_run(e, entry, max);
    printf("[rc=%d err=%d pc=%llx] total=%llu region=%llu\n", rc, emu64_last_error(e),
           (unsigned long long)e->pc, (unsigned long long)total,
           (unsigned long long)region_total);
    printf("== mod_node_state fine histogram (8B):\n");
    for (unsigned i = 0; i < NFIN; i++)
        if (fin[i])
            printf("  +0x%02x 0x%llx: %llu\n", i * 8,
                   (unsigned long long)(LO + (uint64_t)i * 8),
                   (unsigned long long)fin[i]);
    /* 全局 top-32 热点页 */
    printf("== loop counters: entry(de8)=%llu b.ne(e64)=%llu taken(Z=0)=%llu e68=%llu ret=%llu\n",
           (unsigned long long)entry_n, (unsigned long long)b64_n,
           (unsigned long long)taken_n, (unsigned long long)e68_n,
           (unsigned long long)ret_n);
    printf("== top read VAs:\n");
    for (int k = 0; k < 8; k++)
        if (rcnt[k])
            printf("  va=%llx n=%llu\n", (unsigned long long)rva[k],
                   (unsigned long long)rcnt[k]);
    printf("== runtime bytes 0x82e6dc0..0x82e6f00 (PA off 0x2e6dc0):\n");
    {
        uint64_t off0 = 0x402e6dc0;
        for (unsigned o = 0; o < 0x240; o += 16) {
            printf("  %04x:", o);
            for (unsigned b = 0; b < 16; b++)
                printf(" %02x", e->mem[off0 + o + b]);
            printf("\n");
        }
    }
    printf("== pc ring tail:\n");
    for (int k = 0; k < RING; k++) {
        uint64_t p = ring[(ring_i + k) % RING];
        if (p) printf("  0x%llx\n", (unsigned long long)p);
    }
    printf("== entry lr histogram:\n");
    for (int k = 0; k < 16; k++)
        if (lrcnt[k])
            printf("  lr=0x%llx n=%llu\n", (unsigned long long)lrs[k],
                   (unsigned long long)lrcnt[k]);
    printf("== top hot 4K pages:\n");
    for (int k = 0; k < 32; k++) {
        unsigned long long best = 0; unsigned bi = NPAGE;
        for (unsigned i = 0; i < NPAGE; i++)
            if (pages[i] > best) { best = pages[i]; bi = i; }
        if (!bi || bi == NPAGE) break;
        printf("  page 0x%llx count=%llu\n", (unsigned long long)(pagekey[bi] << 12),
               (unsigned long long)best);
        pages[bi] = 0;
    }
    return 0;
}
