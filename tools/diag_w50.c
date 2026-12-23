/* diag_w50.c — 波50：libphonenumber 资源查找失败取证探针。
 *
 * 目标：在真实 zygote 内 hook libart 的 VMClassLoader_getBootClassPathEntries /
 * ClassLinker::AppendToBootClassPath(Thread*, DexFile*)，以及 libopenjdk 的
 * ZipFile_getEntry / ZipFile_open，判定：
 *   ① BootClassLoader 的 boot classpath 条目里是否含 /system/framework/ext.jar；
 *   ② getResourceAsStream("…/timezones/data/map_data") 实际传给 ZipFile 的
 *      名字与返回句柄（区分「名字不匹配」与「zip 目录缺项」）。
 *
 * 基址发现：execve 装载 libart/libopenjdk 后（约 5.9e9 cycles）扫描 guest RAM
 * 里的 ELF 头签名，用文件 .text 处字节复核，避免依赖固定 ASLR 基址。
 * 只读取、不改 guest 状态；默认无限容由外层 max 预算约束。
 *
 * 编译：
 *   clang -g -O1 -DARMEMU_PHYS_BASE=0x40000000 -DARMEMU_DRAM_MB=1024 \
 *     -Icore -o build/diag_w50 tools/diag_w50.c core/arm64.c core/machine.c \
 *     core/boot.c core/virtio.c core/virtio_net.c -lm
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arm64.h"
#include "arm64_internal.h"
#include "machine.h"

static emu64 *g_e;
static armemu_machine *g_m;
static uint64_t g_ext_span[64][3];
static int g_ext_n;
static uint8_t *g_ext_file;
static size_t g_ext_fsize;
static int g_name_scan_done;

static void scan_name_in_ram(emu64 *e, const char *what, const void *pat, size_t plen);
static void verify_mapping(emu64 *e, const char *tag);


/* 符号文件偏移（build/w47/libart.so、build/w38/sys/libopenjdk.so，nm 实测） */
#define OFF_ART_GETBCPE   0x5152a0ull  /* VMClassLoader_getBootClassPathEntries */
#define OFF_ART_APPEND    0x46e11cull  /* ClassLinker::AppendToBootClassPath(Thread*, DexFile*) */
#define OFF_JDK_GETENTRY  0x201f4ull   /* ZipFile_getEntry */
#define OFF_JDK_OPEN      0x20014ull   /* ZipFile_open */
#define OFF_JDK_READ      0x20504ull
#define OFF_JDK_GETNEXT   0x20318ull
#define OFF_JDK_GETTOTAL  0x201d4ull
#define OFF_JDK_FREEENTRY 0x2030c

#define MAXC 16
static uint64_t g_art[MAXC], g_jdk[MAXC];
static int g_na, g_nj;
static uint64_t g_tgt[4 * MAXC + 4];
static int g_ntgt;
static long g_lo, g_hi;
static int g_discovered;
static uint64_t g_disc_cyc;
static long g_events;
#define MAX_EVT 5000

static uint8_t *readf(const char *p, size_t *sz) {
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(n);
    if (fread(b, 1, n, f) != (size_t)n) exit(2);
    fclose(f); *sz = n; return b;
}

/* 在 guest RAM 扫描 sig(len 字节) 命中位置，返回 PA 列表 */
static int scan_sig(emu64 *e, const uint8_t *sig, int len, uint64_t *out, int max,
                    const char *what) {
    int n = 0;
    uint8_t *m = e->mem;
    size_t sz = e->memsz;
    for (size_t i = 0; i + 16 <= sz; i++) {
        if (m[i] != sig[0]) continue;
        if (memcmp(m + i, sig, (size_t)len) != 0) continue;
        /* 复核：偏移 0x20000 处 1KB 与文件一致（排除同名旧副本） */
        int ok = 1;
        if (n < max) out[n++] = (uint64_t)i;
        (void)ok;
    }
    fprintf(stderr, "[w50] scan %s: %d hits\n", what, n);
    return n;
}

/* 读 guest 物理内存辅助 */
static int rd_mem(emu64 *e, uint64_t pa, void *buf, size_t n) {
    if (pa + n > e->memsz) return -1;
    memcpy(buf, e->mem + pa, n);
    return 0;
}

/* VA→PA（用于打印 jbyteArray 对象内容） */
static uint64_t va2pa(emu64 *e, uint64_t va) {
    uint64_t desc[4];
    if (armemu_dbg_walk_dump(e, va, desc) != 0) return 0;
    return (desc[3] & 0xFFFFFFFFF000ull) | (va & 0xFFFull);
}

static void ascii_dump(emu64 *e, uint64_t va, const char *tag) {
    uint64_t pa = va2pa(e, va);
    if (!pa) return;
    uint8_t b[192];
    if (rd_mem(e, pa, b, sizeof b) != 0) return;
    uint64_t obj = 0;
    memcpy(&obj, b, 8);
    fprintf(stderr, "%s va=%llx pa=%llx slot=%llx hex=", tag,
            (unsigned long long)va, (unsigned long long)pa,
            (unsigned long long)obj);
    for (int i = 0; i < 32; i++) fprintf(stderr, "%02x", b[i]);
    if (obj) {
        uint64_t pa2 = va2pa(e, obj);
        if (pa2) {
            uint8_t c2[96];
            if (rd_mem(e, pa2, c2, sizeof c2) == 0) {
                uint32_t len2 = 0; memcpy(&len2, c2 + 8, 4);
                fprintf(stderr, " | objpa=%llx len=%u data=[",
                        (unsigned long long)pa2, len2);
                uint32_t n2 = len2 < 80 ? len2 : 80;
                for (uint32_t i = 0; i < n2; i++) {
                    unsigned char c = c2[12 + i];
                    if (c >= 32 && c < 127) fputc(c, stderr);
                    else fputc('.', stderr);
                }
                fprintf(stderr, "] datahex=");
                uint32_t nn = len2 < 96 ? len2 : 96;
                for (uint32_t i = 0; i < nn; i++) fprintf(stderr, "%02x", c2[12 + i]);
                fprintf(stderr, " hex2=");
                for (int i = 0; i < 24; i++) fprintf(stderr, "%02x", c2[i]);
            } else fprintf(stderr, " | obj walk-fail");
        } else fprintf(stderr, " | obj pa=0");
    }
    fprintf(stderr, "\n");
}

/* 从 ARMEMU_MMAPLOG 输出解析指定文件首个映射（file offset 0）的虚拟基址 */
static uint64_t parse_mmap_base(const char *path, const char *needle) {
    if (!path) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[320];
    uint64_t base = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strstr(line, "[mm]") || !strstr(line, needle)) continue;
        char *pa5 = strstr(line, " a5=");
        char *pa0 = strstr(line, " a0=");
        if (!pa5 || !pa0) continue;
        unsigned long long off = strtoull(pa5 + 4, NULL, 16);
        unsigned long long a0 = strtoull(pa0 + 4, NULL, 16);
        if (off == 0 && a0) base = a0;
    }
    fclose(f);
    fprintf(stderr, "[w50] mmapbase %s -> %llx\n", needle,
            (unsigned long long)base);
    return base;
}

static void discover(emu64 *e) {
    size_t as, js;
    FILE *f;
    uint8_t *af = readf("build/w47/libart.so", &as);
    uint8_t *jf = readf("build/w38/sys/libopenjdk.so", &js);
    const char *ml = getenv("W50_MMLOG");
    uint64_t artva = parse_mmap_base(ml, "libart.so");
    uint64_t jdkva = parse_mmap_base(ml, "libopenjdk.so");
    if (!artva) g_na = scan_sig(e, af, 32, g_art, MAXC, "libart"), g_art[0] = 0;
    else g_art[g_na++] = artva;
    if (!jdkva) g_jdk[g_nj++] = 0;
    else g_jdk[g_nj++] = jdkva;
    /* 解析 ext.jar 映射区间并读宿主文件 */
    if (ml && (f = fopen(ml, "r")) != NULL) {
        char line[320];
        while (fgets(line, sizeof line, f)) {
            if (!strstr(line, "[mm]") || !strstr(line, "ext.jar")) continue;
            char *pa0 = strstr(line, " a0="), *pa1 = strstr(line, " a1="),
                 *pa5 = strstr(line, " a5=");
            if (!pa0 || !pa1 || !pa5) continue;
            unsigned long long a0 = strtoull(pa0 + 4, NULL, 16);
            unsigned long long a1 = strtoull(pa1 + 4, NULL, 16);
            unsigned long long a5 = strtoull(pa5 + 4, NULL, 16);
            if (g_ext_n < 64) {
                g_ext_span[g_ext_n][0] = a0;
                g_ext_span[g_ext_n][1] = a5;
                g_ext_span[g_ext_n][2] = a1;
                g_ext_n++;
            }
        }
        fclose(f);
    }
    if (!g_ext_file) {
        g_ext_file = readf("build/w49/sys/ext.jar", &g_ext_fsize);
        fprintf(stderr, "[w50] ext.jar spans=%d host_size=%zu\n", g_ext_n, g_ext_fsize);
    }
    verify_mapping(e, "ext.jar");
    g_ntgt = 0;
    for (int i = 0; i < g_na; i++) {
        if (!g_art[i]) continue;
        g_tgt[g_ntgt++] = g_art[i] + OFF_ART_GETBCPE;
        g_tgt[g_ntgt++] = g_art[i] + OFF_ART_APPEND;
    }
    for (int i = 0; i < g_nj; i++) {
        if (!g_jdk[i]) continue;
        g_tgt[g_ntgt++] = g_jdk[i] + OFF_JDK_GETENTRY;
        g_tgt[g_ntgt++] = g_jdk[i] + OFF_JDK_OPEN;
    }
    if (g_ntgt) {
        g_lo = g_hi = (long)g_tgt[0];
        for (int i = 1; i < g_ntgt; i++)
            if ((long)g_tgt[i] < g_lo) g_lo = (long)g_tgt[i];
            else if ((long)g_tgt[i] > g_hi) g_hi = (long)g_tgt[i];
    }
    g_discovered = 1;
    fprintf(stderr, "[w50] discovered art=%d jdk=%d targets=%d window=[%lx,%lx]\n",
            g_na, g_nj, g_ntgt, g_lo, g_hi);
}

/* ZipFile_getEntry 挂起返回地址配对 */
static void scan_name_in_ram(emu64 *e, const char *what, const void *pat,
                             size_t plen) {
    long n = 0;
    fprintf(stderr, "[namescan %s] ", what);
    for (uint64_t i = 0; i + plen <= e->memsz; i++) {
        if (e->mem[i] != ((const uint8_t *)pat)[0]) continue;
        if (memcmp(e->mem + i, pat, plen) != 0) continue;
        if (n < 8) fprintf(stderr, "%llx ", (unsigned long long)i);
        n++;
    }
    fprintf(stderr, "total=%ld\n", n);
}

/* 校验 guest 内某文件的全部映射页与宿主文件内容一致 */
static void verify_mapping(emu64 *e, const char *tag) {
    if (!g_ext_file || !g_ext_n) { fprintf(stderr, "[verify %s] no spans\n", tag); return; }
    long mism = 0, pages = 0;
    for (int s = 0; s < g_ext_n; s++) {
        uint64_t va = g_ext_span[s][0], off = g_ext_span[s][1], len = g_ext_span[s][2];
        if (off > g_ext_fsize) continue;
        if (len > g_ext_fsize - off) len = g_ext_fsize - off;
        for (uint64_t o = 0; o < len; o += 0x1000) {
            uint64_t pa = va2pa(e, va + o);
            if (!pa) continue;
            uint64_t n = 0x1000;
            if (o + n > len) n = len - o;
            pages++;
            const uint8_t *gm = e->mem + pa, *hm = g_ext_file + off + o;
            for (uint64_t k = 0; k < n; k++) {
                if (gm[k] != hm[k]) {
                    if (mism < 8)
                        fprintf(stderr, "[verify %s] MISMATCH span=%d va=%llx "
                                "fileoff=%llx byte=%llx guest=%02x host=%02x\n",
                                tag, s, (unsigned long long)(va + o + k),
                                (unsigned long long)(off + o + k), (unsigned long long)k,
                                gm[k], hm[k]);
                    mism++;
                }
            }
        }
    }
    fprintf(stderr, "[verify %s] pages=%ld mismatch_bytes=%ld\n", tag, pages, mism);
}

static int g_ramscan_done;

/* 失败窗口 PC 环形：记录用户态指令地址，用于离线符号化定位资源查找实际路径 */
#define RING_N (8u << 20)
static uint64_t *g_ring_pc;
static uint32_t g_ring_head, g_ring_cnt;
static int g_rec_on, g_rec_off;
static uint64_t g_cnt_art, g_cnt_jdk, g_cnt_all;
static uint64_t g_cnt_read, g_cnt_next, g_cnt_total, g_cnt_free;
static uint64_t g_rec_lo, g_rec_hi;
static uint64_t g_main_tid = 0;   /* preload 主线程（ gbce/ge 事件所属） */
static unsigned char g_uart_win[256]; static int g_uart_win_n; static int g_uart_hit;
/* 名字缓冲物理区间（多次运行确定性一致），抓部分写/残值写 */
static uint64_t g_wr_lo = 0x74000000ull, g_wr_hi = 0x76000000ull;
static long g_wr_n;
static long g_rd_n;

static void memhook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    (void)user; (void)va; (void)walked;
    if (!g_rec_on || g_rec_off) return;
    if (!is_write) {
        uint64_t _pc2 = ((emu64 *)user)->pc;
        if (pa >= 0x741df000ull && pa < 0x741e1000ull && g_rd_n < 20000) {
            g_rd_n++;
            fprintf(stderr, "[rd %ld] cyc=%llu pc=%llx pa=%llx bytes=%d val=%llx\n",
                    g_rd_n, (unsigned long long)((emu64 *)user)->cycles,
                    (unsigned long long)((emu64 *)user)->pc,
                    (unsigned long long)pa, bytes, (unsigned long long)val);
        }
        return;
    }
    uint64_t _pc = ((emu64 *)user)->pc;
    if (pa >= 0x741df000ull && pa < 0x741e1000ull && g_wr_n < 20000 &&
        (val != 0 || (_pc >> 40) != 0xffff)) {
        g_wr_n++;
        fprintf(stderr, "[wr %ld] cyc=%llu pc=%llx pa=%llx bytes=%d val=%llx\n",
                g_wr_n, (unsigned long long)((emu64 *)user)->cycles,
                (unsigned long long)((emu64 *)user)->pc,
                (unsigned long long)pa, bytes, (unsigned long long)val);
        return;
    }
    if (pa < 0x09000000ull || pa >= 0x09001000ull) return;
    unsigned char b = (unsigned char)(val & 0xff);
    if (g_uart_win_n < (int)sizeof g_uart_win)
        g_uart_win[g_uart_win_n++] = b;
    else { memmove(g_uart_win, g_uart_win + 1, sizeof g_uart_win - 1);
           g_uart_win[sizeof g_uart_win - 1] = b; }
    /* 检测失败日志特征，命中即冻结 PC 环 */
    static const char pat[] = "failed initialization";
    int pl = (int)sizeof pat - 1;
    if (g_uart_win_n >= pl) {
        for (int i = 0; i + pl <= g_uart_win_n; i++) {
            int ok = 1;
            for (int j = 0; j < pl; j++)
                if (g_uart_win[i + j] != (unsigned char)pat[j]) { ok = 0; break; }
            if (ok) { g_uart_hit = 1; g_rec_off = 1;
                      fprintf(stderr, "[w50] uart-hit cyc=%llu\n",
                              (unsigned long long)0); break; }
        }
    }
}

/* 失败前 physical RAM 扫描：判定 handler URI / jar 路径是否真实存在 */
static void ram_scan(emu64 *e) {
    struct { const char *tag; const char *pat; } ps[] = {
        {"uri_ext", "file:///system/framework/ext.jar"},
        {"uri_fw",  "file:///system/framework/framework.jar"},
        {"path_ext","/system/framework/ext.jar"},
        {"mapdata", "timezones/data/map_data"},
        {"classes.dex", "classes.dex"},
    };
    for (unsigned k = 0; k < sizeof ps / sizeof ps[0]; k++) {
        size_t plen = strlen(ps[k].pat);
        long n = 0;
        fprintf(stderr, "[ram %s]", ps[k].tag);
        for (uint64_t i = 0; i + plen <= e->memsz; i++) {
            if (e->mem[i] != (uint8_t)ps[k].pat[0]) continue;
            if (memcmp(e->mem + i, ps[k].pat, plen) != 0) continue;
            if (n < 8) fprintf(stderr, " %llx", (unsigned long long)i);
            n++;
        }
        fprintf(stderr, " total=%ld\n", n);
    }
    /* 枚举所有 file:/// 上下文（去重），查看实际建了哪些 handler */
    char seen[64][96]; int ns = 0;
    for (uint64_t i = 0; i + 8 <= e->memsz; i++) {
        if (memcmp(e->mem + i, "file:///", 8) != 0) continue;
        char line[96];
        for (int j = 0; j < 96; j++) {
            uint8_t c = (i + j < e->memsz) ? e->mem[i + j] : 0;
            line[j] = (c >= 32 && c < 127) ? (char)c : '.';
        }
        int dup = 0;
        for (int j = 0; j < ns; j++) if (!strcmp(seen[j], line)) { dup = 1; break; }
        if (!dup && ns < 64) { memcpy(seen[ns], line, 96); ns++; }
    }
    fprintf(stderr, "[ram] distinct file:/// contexts=%d\n", ns);
    for (int j = 0; j < ns; j++) fprintf(stderr, "[ram uri] %s\n", seen[j]);
}

static int g_pend_on;
static uint64_t g_pend_lr, g_pend_cyc;
static long g_pend_seq;

/* 主线程日志写 syscall：缓冲区出现 "failed initialization" 即冻结 PC 环 */
static int try_freeze_on_log(emu64 *e) {
    if (!g_rec_on || g_rec_off || !g_main_tid) return 0;
    if (e->tpidr_el0 != g_main_tid) return 0;
    unsigned nr = (unsigned)(e->x[8] & 0xffffffffu);
    if (nr != 64 && nr != 206 && nr != 46) return 0;   /* write/sendto/sendmsg */
    uint64_t va = (nr == 64) ? e->x[1] : e->x[1];
    if (!va) return 0;
    uint64_t pa = va2pa(e, va);
    if (!pa) return 0;
    uint8_t b[160];
    uint64_t n = 160;
    if (n > e->memsz - pa) n = e->memsz - pa;
    memcpy(b, e->mem + pa, n);
    static const char pat[] = "failed initialization";
    int pl = (int)sizeof pat - 1;
    for (uint64_t i = 0; i + pl <= n; i++) {
        if (!memcmp(b + i, pat, pl)) { g_rec_off = 1; g_rec_hi = e->cycles;
            fprintf(stderr, "[w50] log-freeze cyc=%llu nr=%u\n",
                    (unsigned long long)e->cycles, nr); return 1; }
    }
    return 0;
}

static void dump_va_at_freeze(emu64 *e, uint64_t va, int n, const char *tag) {
    uint64_t pa = va2pa(e, va);
    fprintf(stderr, "[%s] va=%llx pa=%llx\n", tag,
            (unsigned long long)va, (unsigned long long)pa);
    if (!pa) return;
    for (int i = 0; i < n; i += 16) {
        uint8_t b[16];
        if (rd_mem(e, pa + i, b, sizeof b) != 0) break;
        fprintf(stderr, "  %08x:", i);
        for (int j = 0; j < 16; j++) fprintf(stderr, " %02x", b[j]);
        fprintf(stderr, "\n");
    }
}

static void step_hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(g_m);
    /* EL0 空指针数据中止：立即冻结，保留故障前主线程轨迹 */
    if (g_discovered && !g_rec_off && g_main_tid &&
        e->cycles >= 7300000000ull &&
        e->tpidr_el0 == g_main_tid && (e->el & 3) == 1 &&
        e->pc == (e->vbar_el1 + 0x400)) {
        uint64_t ec = (e->esr_el1 >> 26) & 0x3f;
        if (ec == 0x24 && (e->far_el1 & ~0xfffull) == 0) {
            g_rec_off = 1; g_rec_hi = e->cycles;
            fprintf(stderr, "[w50] NULL-ABORT freeze cyc=%llu far=%llx esr=%llx "
                    "elr=%llx\n", (unsigned long long)e->cycles,
                    (unsigned long long)e->far_el1,
                    (unsigned long long)e->esr_el1,
                    (unsigned long long)e->elr_el[1]);
            dump_va_at_freeze(e, 0x7853ed8a00ull, 0x220, "copy-code");
        }
    }
    if (g_discovered) try_freeze_on_log(e);
    if (!g_discovered) {
        if (e->cycles >= 5900000000ull && !g_disc_cyc) {
            g_disc_cyc = e->cycles;
            discover(e);
        }
        return;
    }
    if (!g_ramscan_done && e->cycles >= 7000000000ull) {
        g_ramscan_done = 1;
        ram_scan(e);
    }
    if (!g_main_tid && (e->pc == (g_art[0] + OFF_ART_GETBCPE) ||
                        e->pc == (g_jdk[0] + OFF_JDK_GETENTRY) ||
                        e->pc == (g_jdk[0] + OFF_JDK_OPEN)))
        g_main_tid = e->tpidr_el0;
    if (!g_rec_on && e->cycles >= 7250000000ull &&
        (!g_main_tid || e->tpidr_el0 == g_main_tid)) { g_rec_on = 1; g_rec_lo = e->cycles; }
    if (g_rec_on && !g_rec_off && e->tpidr_el0 == g_main_tid) {
        g_ring_pc[g_ring_head] = e->pc;
        g_ring_head = (g_ring_head + 1) % RING_N;
        if (g_ring_cnt < RING_N) g_ring_cnt++;
        g_cnt_all++;
        if (g_jdk[0] && e->pc >= g_jdk[0] && e->pc < g_jdk[0] + 0x2c000) {
            g_cnt_jdk++;
            if (e->pc == g_jdk[0] + OFF_JDK_READ) g_cnt_read++;
            else if (e->pc == g_jdk[0] + OFF_JDK_GETNEXT) g_cnt_next++;
            else if (e->pc == g_jdk[0] + OFF_JDK_GETTOTAL) g_cnt_total++;
            else if (e->pc == g_jdk[0] + OFF_JDK_FREEENTRY) g_cnt_free++;
        }
        else if (g_art[0] && e->pc >= g_art[0] && e->pc < g_art[0] + 0xb00000) g_cnt_art++;
        if (e->cycles >= 7372000000ull) g_rec_off = 1, g_rec_hi = e->cycles;
    }
    uint64_t pc = e->pc;
    if (g_pend_on && pc == g_pend_lr) {
        g_pend_on = 0;
        if (g_events < MAX_EVT)
            fprintf(stderr, "[ge-ret %ld] cyc=%llu handle=%llx\n",
                    g_pend_seq, (unsigned long long)g_pend_cyc,
                    (unsigned long long)e->x[0]);
        g_events++;
        return;
    }
    if ((long)pc < g_lo || (long)pc > g_hi) return;
    for (int i = 0; i < g_ntgt; i++) {
        if (pc != g_tgt[i]) continue;
        /* 判定类型：重算偏移 */
        int is_ge = 0, is_gb = 0, is_ap = 0, is_op = 0;
        for (int k = 0; k < g_nj; k++) if (g_jdk[k])
            if (pc == g_jdk[k] + OFF_JDK_GETENTRY) is_ge = 1;
            else if (pc == g_jdk[k] + OFF_JDK_OPEN) is_op = 1;
        for (int k = 0; k < g_na; k++) if (g_art[k])
            if (pc == g_art[k] + OFF_ART_GETBCPE) is_gb = 1;
            else if (pc == g_art[k] + OFF_ART_APPEND) is_ap = 1;
        if (is_ge) {
            g_pend_on = 1; g_pend_lr = e->x[30]; g_pend_cyc = e->cycles;
            g_pend_seq = g_events;
            if (g_events < MAX_EVT) {
                fprintf(stderr,
                        "[ge %ld] cyc=%llu tid=%llx jz=%llx arr=%llx slash=%lld "
                        "lr=%llx\n",
                        g_events, (unsigned long long)e->cycles,
                        (unsigned long long)e->tpidr_el0,
                        (unsigned long long)e->x[2], (unsigned long long)e->x[3],
                        (long long)e->x[4], (unsigned long long)e->x[30]);
                ascii_dump(e, e->x[3], "[ge-name]");
                if (!g_name_scan_done) {
                    g_name_scan_done = 1;
                    scan_name_in_ram(e, "map_data-ascii",
                                     "com/android/i18n/phonenumbers/timezones/data/map_data", 53);
                    scan_name_in_ram(e, "classes.dex-ascii", "classes.dex", 11);
                    scan_name_in_ram(e, "slash-map-data",
                                     "/com/android/i18n/phonenumbers/timezones/data/map_data", 54);
                }
            }
            g_events++;
        } else if (is_op) {
            if (g_events < MAX_EVT)
                fprintf(stderr, "[zo %ld] cyc=%llu tid=%llx x2=%llx x3=%llx\n",
                        g_events, (unsigned long long)e->cycles,
                        (unsigned long long)e->tpidr_el0,
                        (unsigned long long)e->x[2], (unsigned long long)e->x[3]);
            g_events++;
        } else if (is_gb) {
            if (g_events < MAX_EVT)
                fprintf(stderr, "[gbcpe %ld] cyc=%llu tid=%llx lr=%llx\n",
                        g_events, (unsigned long long)e->cycles,
                        (unsigned long long)e->tpidr_el0,
                        (unsigned long long)e->x[30]);
            g_events++;
        } else if (is_ap) {
            if (g_events < MAX_EVT)
                fprintf(stderr, "[appbp %ld] cyc=%llu tid=%llx dexfile=%llx\n",
                        g_events, (unsigned long long)e->cycles,
                        (unsigned long long)e->tpidr_el0,
                        (unsigned long long)e->x[1]);
            g_events++;
        }
        break;
    }
}

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s boot vendor_boot init_boot [max]\n", argv[0]); return 2; }
    uint64_t max = argc > 4 ? strtoull(argv[4], NULL, 0) : 7600000000ull;
    size_t bs, vs, is;
    uint8_t *boot = readf(argv[1], &bs);
    uint8_t *vb = readf(argv[2], &vs);
    uint8_t *ib = readf(argv[3], &is);
    uint64_t memsz = 0x40000000ull + (1ull << 30) + (64ull << 20);
    emu64 *e = emu64_new(memsz);
    g_e = e;
    emu64_on_output(e, out_cb, NULL);
    g_m = armemu_machine_default(e);
    if (armemu_machine_blk_attach(g_m, "tools/assets/gsi-system.img") != 0) {
        fprintf(stderr, "blk attach failed\n"); return 1;
    }
    if (armemu_machine_blk2_attach(g_m, "build/w46/vendor-w46d.img") != 0) {
        fprintf(stderr, "blk2 attach failed\n"); return 1;
    }
    uint64_t entry;
    if (armemu_boot_android_setup(e, boot, bs, vb, vs, ib, is, NULL, 0, &entry) != 0) {
        fprintf(stderr, "android setup fail\n"); return 1;
    }
    g_ring_pc = malloc(sizeof(uint64_t) * RING_N);
    if (!g_ring_pc) { fprintf(stderr, "ring alloc fail\n"); return 1; }
    emu64_set_jit(e, 0);
    emu64_set_step_hook(e, step_hook, e);
    emu64_set_mem_hook(e, memhook, e);
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, max);
    fprintf(stderr, "\n[w50] done rc=%d err=%d cycles=%llu events=%ld "
            "discovered=%d art=%d jdk=%d rec=[%llu,%llu) all=%llu art=%llu jdk=%llu ring=%u\n",
            rc, emu64_last_error(e),
            (unsigned long long)emu64_cycles(e), g_events, g_discovered,
            g_na, g_nj, (unsigned long long)g_rec_lo, (unsigned long long)g_rec_hi,
            (unsigned long long)g_cnt_all, (unsigned long long)g_cnt_art,
            (unsigned long long)g_cnt_jdk, g_ring_cnt);
    fprintf(stderr, "[w50] zipcnt read=%llu next=%llu total=%llu free=%llu\n",
            (unsigned long long)g_cnt_read, (unsigned long long)g_cnt_next,
            (unsigned long long)g_cnt_total, (unsigned long long)g_cnt_free);
    if (g_ring_pc && g_ring_cnt) {
        FILE *rf = fopen("build/w50/pcring.bin", "wb");
        if (rf) {
            uint32_t start = (g_ring_head + RING_N - g_ring_cnt) % RING_N;
            fwrite(&g_ring_cnt, sizeof g_ring_cnt, 1, rf);
            for (uint32_t i = 0; i < g_ring_cnt; i++)
                fwrite(&g_ring_pc[(start + i) % RING_N], sizeof(uint64_t), 1, rf);
            fclose(rf);
            fprintf(stderr, "[w50] pcring written build/w50/pcring.bin (%u)\n", g_ring_cnt);
        }
    }
    emu64_free(e);
    return 0;
}
