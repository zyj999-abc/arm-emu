/* diag_r50g.c — r50 ⑪：corrupted top size 写入者定位（main_arena 锚点版）
 *
 * 符号锚点（由静态 busybox 反汇编推定，非 dbgsym）：
 *   main_arena        = 0x5f0f90   （malloc 代码多处 `adrp #0x5f0000; add #0xf90`
 *                                    与 x6(av) 比较，判定是否主 arena）
 *   av->top           = 0x5f0f90 + 0x60 = 0x5f0ff0
 *   av->system_mem    = 0x5f0f90 + 0x830 = 0x5f17c0
 *   _int_malloc       = 0x423bac（含 corrupted top size 判定 0x424454 /
 *                        printerr 分支 0x4245ec / "malloc(): corrupted top size"
 *                        字符串引用 0x4245f0）
 *   malloc 入口       = 0x423bac
 *   abort             = 0x400380
 *   brk syscall       = x8=0xd6
 *
 * 监视策略：
 *   ① brk 跟踪得到堆区间 [heap_lo, heap_hi)；
 *   ② 每次写 av->top（0x5f0ff0）记录旧/新值（malloc/free/sysmalloc 更新点）；
 *   ③ 每次写当前 top chunk 头（cur_top+8，8 字节）记录 val/pc/lr——这是
 *      "corrupted top size" 被写入的第一现场；
 *   ④ abort 时刻打印 av->top / top size / system_mem，并扫描整个堆找
 *      「不可能 chunk size」（> system_mem 且 < 2^40），输出地址与值。
 *
 * 纪律：所有打印限容（计数上限），输出重定向到 build/ 小文件。
 * 编译：clang -g -O1 -I core -I tools -o build/diag_r50g tools/diag_r50g.c \
 *       core/arm64.c core/machine.c core/boot.c
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static armemu_machine *M;
static long long budget;
#define MAXP 500

static uint64_t rd_u64(emu64 *e, uint64_t va, int *ok) {
    uint64_t desc[4];
    if (armemu_dbg_walk_dump(e, va, desc) != 0) { if (ok) *ok = 0; return 0; }
    uint64_t pa = (desc[3] & 0xFFFFFFFFF000ull) | (va & 0xFFFull);
    if (pa + 8 > e->memsz) { if (ok) *ok = 0; return 0; }
    uint64_t v; memcpy(&v, e->mem + pa, 8);
    if (ok) *ok = 1;
    return v;
}

static void dump_bytes(emu64 *e, uint64_t va, int n, const char *tag) {
    uint64_t desc[4];
    printf("%s @%llx:", tag, (unsigned long long)va);
    if (armemu_dbg_walk_dump(e, va, desc) != 0) { printf(" (walk fail)\n"); return; }
    uint64_t pa = (desc[3] & 0xFFFFFFFFF000ull) | (va & 0xFFFull);
    if (pa + n > e->memsz) { printf(" (oob)\n"); return; }
    /* 只读同一物理页，避免跨页翻译不一致 */
    uint64_t room = 0x1000 - (va & 0xFFFull);
    if ((uint64_t)n > room) n = (int)room;
    for (int i = 0; i < n; i++) {
        uint8_t c = e->mem[pa + i];
        printf("%02x", c);
    }
    printf("  |");
    for (int i = 0; i < n; i++) {
        uint8_t c = e->mem[pa + i];
        putchar(c >= 0x20 && c < 0x7f ? c : '.');
    }
    printf("|\n");
}

static void dump_fp_chain(emu64 *e, uint64_t fp, int maxdepth) {
    for (int i = 0; i < maxdepth; i++) {
        int ok1, ok2;
        uint64_t nfp = rd_u64(e, fp, &ok1);
        uint64_t lr = rd_u64(e, fp + 8, &ok2);
        if (!ok1 || !ok2) break;
        printf("  frame%d fp=%llx lr=%llx\n", i,
               (unsigned long long)fp, (unsigned long long)lr);
        if (nfp <= fp || nfp > 0x10000000ull) break;
        fp = nfp;
    }
}

static uint64_t cur_top = 0;      /* 最近一次观测到的 av->top */
static uint64_t cur_av = 0;       /* 最近一次 malloc 入口传入的 av */
static uint64_t heap_lo = 0, heap_hi = 0;
static int n_brk = 0, n_topf = 0, n_tops = 0, n_mall = 0;
static int n_mcp = 0, n_w30 = 0, n_join = 0, n_joinm = 0, n_st = 0;
static int st_tr = 0;

static void step_hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    budget++;

    /* brk 系统调用：SVC 入口记参数，ERET 回 EL0 记返回值 */
    static int brk_pending = 0;
    static uint64_t brk_arg = 0, brk_from = 0;
    if ((e->el & 3) == 1 && e->pc == (e->vbar_el1 + 0x400) &&
        ((e->esr_el1 >> 26) & 0x3F) == 0x15 && e->x[8] == 0xd6) {
        brk_pending = 1; brk_arg = e->x[0]; brk_from = e->elr_el[1];
    } else if ((e->el & 3) == 0 && brk_pending) {
        brk_pending = 0;
        if (n_brk < MAXP) {
            printf("[BRK %d] req=%llx from=%llx ret=%llx\n", n_brk,
                   (unsigned long long)brk_arg, (unsigned long long)brk_from,
                   (unsigned long long)e->x[0]);
        }
        n_brk++;
        uint64_t r = e->x[0];
        if (r > 0 && r != 0xffffffffffffffffull) {
            if (!heap_lo) heap_lo = r;
            heap_hi = r;
        }
    }

    /* _int_malloc 入口（0x423ba0）：x0=av, x1=bytes；记录请求尺寸与调用链 */
    if ((e->el & 3) == 0 && e->pc == 0x423ba0ull) {
        cur_av = e->x[0];
        if (n_mall < MAXP) {
            printf("[MALLOC %d] av=%llx size=%llx lr=%llx fp=%llx\n", n_mall,
                   (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                   (unsigned long long)e->x[30], (unsigned long long)e->x[29]);
            dump_fp_chain(e, e->x[29], 8);
        }
        n_mall++;
    }

    /* memcpy 入口（0x400ac0）：dst=x0 src=x1 len=x2，记录调用链 */
    if ((e->el & 3) == 0 && e->pc == 0x400ac0ull && n_mcp < 160) {
        printf("[MEMCPY %d] dst=%llx src=%llx x2=%llx x3=%llx lr=%llx fp=%llx\n",
               n_mcp, (unsigned long long)e->x[0], (unsigned long long)e->x[1],
               (unsigned long long)e->x[2], (unsigned long long)e->x[3],
               (unsigned long long)e->x[30], (unsigned long long)e->x[29]);
        dump_bytes(e, e->x[0], 48, "  dst");
        dump_bytes(e, e->x[1], 96, "  src");
        dump_fp_chain(e, e->x[29], 8);
        n_mcp++;
    }
    /* strlen（0x402c80..0x402d60）指令级跟踪：定位 57 字节串返回 32 的原因 */
    if ((e->el & 3) == 0 && e->pc == 0x402c84ull && e->x[0] == 0x5faa50ull)
        n_st = 0, st_tr = 1;
    if ((e->el & 3) == 0 && st_tr && e->pc >= 0x402c80ull &&
        e->pc <= 0x402d60ull && n_st < 260) {
        uint64_t v1lo = 0, v1hi = 0, v2lo = 0, v2hi = 0;
        for (int k = 0; k < 8; k++) {
            v1lo |= (uint64_t)e->fregs[1][k] << (8*k);
            v1hi |= (uint64_t)e->fregs[1][8+k] << (8*k);
            v2lo |= (uint64_t)e->fregs[2][k] << (8*k);
            v2hi |= (uint64_t)e->fregs[2][8+k] << (8*k);
        }
        printf("[ST %d] pc=%llx x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx "
               "x5=%llx x6=%llx x8=%llx v1=%016llx%016llx v2=%016llx%016llx\n",
               n_st, (unsigned long long)e->pc,
               (unsigned long long)e->x[0], (unsigned long long)e->x[1],
               (unsigned long long)e->x[2], (unsigned long long)e->x[3],
               (unsigned long long)e->x[4], (unsigned long long)e->x[5],
               (unsigned long long)e->x[6], (unsigned long long)e->x[8],
               (unsigned long long)v1hi, (unsigned long long)v1lo,
               (unsigned long long)v2hi, (unsigned long long)v2lo);
        n_st++;
    }
    if ((e->el & 3) == 0 && st_tr && (e->pc < 0x402c80ull || e->pc > 0x402d60ull)) {
        printf("[ST-EXIT] pc=%llx x0=%llx\n", (unsigned long long)e->pc,
               (unsigned long long)e->x[0]);
        st_tr = 0;
    }

    /* join 函数（0x54aef0）：strlen 返回点与 malloc 尺寸点 */
    if ((e->el & 3) == 0 && e->pc == 0x54af98ull && n_join < 32) {
        int okp;
        uint64_t sva = rd_u64(e, e->x[21], &okp);
        int okg;
        uint64_t gotv = rd_u64(e, 0x5efae0ull, &okg);
        printf("[JOIN-LEN %d] strlen_ret=%llx slot=%llx(str=%llx ok=%d) "
               "w19=%llx strlen_got=%llx(ok=%d)\n", n_join,
               (unsigned long long)e->x[0],
               (unsigned long long)e->x[21], (unsigned long long)sva,
               okp, (unsigned long long)e->x[19], (unsigned long long)gotv, okg);
        if (okp && sva) dump_bytes(e, sva, 72, "  str");
        n_join++;
    }
    if ((e->el & 3) == 0 && e->pc == 0x54afacull && n_joinm < 8) {
        printf("[JOIN-MALLOC %d] req=%llx\n", n_joinm,
               (unsigned long long)e->x[0]);
        n_joinm++;
    }

    /* 破坏写指令本身：stur q0,[x3,#-0x10] @0x400bc8 */
    if ((e->el & 3) == 0 && e->pc == 0x400bc8ull && n_w30 < 8) {
        printf("[W400BC8 %d] x3=%llx lr=%llx q0lo=%016llx q0hi=%016llx\n",
               n_w30, (unsigned long long)e->x[3],
               (unsigned long long)e->x[30],
               (unsigned long long)e->fregs[0][0],
               (unsigned long long)e->fregs[0][8]);
        n_w30++;
    }

    /* abort 时刻：dump av 各候选字段 */
    if ((e->el & 3) == 0 && e->pc == 0x400380ull) {
        uint64_t av = cur_av ? cur_av : 0x5f0f90ull;
        printf("[ABORT-AV] av=%llx heap=[%llx,%llx) cur_top_seen=%llx\n",
               (unsigned long long)av, (unsigned long long)heap_lo,
               (unsigned long long)heap_hi, (unsigned long long)cur_top);
        static const uint64_t offs[] = {0, 8, 0x10, 0x18, 0x20, 0x28, 0x30,
                                       0x58, 0x60, 0x68, 0x70, 0x800, 0x808,
                                       0x810, 0x828, 0x830};
        for (unsigned i = 0; i < sizeof(offs)/sizeof(offs[0]); i++) {
            int ok;
            uint64_t v = rd_u64(e, av + offs[i], &ok);
            printf("[AV+%llx] %llx(ok=%d)\n", (unsigned long long)offs[i],
                   (unsigned long long)v, ok);
        }
        int okt;
        uint64_t top = rd_u64(e, av + 8, &okt);
        if (okt) {
            int okh;
            uint64_t hsize = rd_u64(e, top + 8, &okh);
            printf("[TOP@av+8] va=%llx size_field=%llx(ok=%d)\n",
                   (unsigned long long)top, (unsigned long long)hsize, okh);
            uint64_t smem; int oks;
            smem = rd_u64(e, av + 0x830, &oks);
            int cnt = 0;
            for (uint64_t va2 = heap_lo & ~7ull; va2 + 8 <= heap_hi && cnt < 40;
                 va2 += 8) {
                int ok;
                uint64_t v = rd_u64(e, va2, &ok);
                if (!ok) continue;
                uint64_t sz = v & ~7ull;
                if (sz > (oks ? smem : 0x1000000ull) && sz < 0x10000000000ull &&
                    (v & 7) == 1) {
                    printf("[BADCHUNK %d] va=%llx raw=%llx\n", cnt,
                           (unsigned long long)va2, (unsigned long long)v);
                    cnt++;
                }
            }
        }
    }
}

static void (*old_hook)(void *user, uint64_t va, uint64_t pa, int bytes,
                        uint64_t val, int is_write, int walked);
static void *old_user;

static void wr_hook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    emu64 *e = (emu64 *)user;
    if (old_hook) old_hook(old_user, va, pa, bytes, val, is_write, walked);

    if (is_write && cur_av && va == (cur_av + 8) && n_topf < MAXP) {
        printf("[TOPFIELD %d] newtop=%llx oldtop=%llx pc=%llx lr=%llx el=%d\n",
               n_topf, (unsigned long long)val, (unsigned long long)cur_top,
               (unsigned long long)e->pc, (unsigned long long)e->x[30],
               (int)(e->el & 3));
        fflush(stdout);
        n_topf++;
    }
    if (is_write && cur_top && va == (cur_top + 8) && n_tops < MAXP) {
        printf("[TOPSIZE %d] val=%llx pc=%llx lr=%llx bytes=%d el=%d\n",
               n_tops, (unsigned long long)val, (unsigned long long)e->pc,
               (unsigned long long)e->x[30], bytes, (int)(e->el & 3));
        fflush(stdout);
        n_tops++;
    }
    if (is_write && cur_av && va == (cur_av + 8)) cur_top = val;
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
    old_hook = e->mem_hook; old_user = e->mem_hook_user;
    e->mem_hook = wr_hook;
    e->mem_hook_user = e;
    emu64_set_step_hook(e, step_hook, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, b);
    printf("[END] rc=%d err=%d pc=%llx budget=%lld brk=%d topf=%d tops=%d mall=%d\n",
           rc, e->last_err, (unsigned long long)e->pc, budget, n_brk, n_topf, n_tops,
           n_mall);
    return 0;
}
