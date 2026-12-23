/* diag_w51.c — 波51：钉死资源名缓冲构建缺陷。
 *
 * 目标：对 libicuuc 的 ucnv_fromUnicode_UTF8_72（guest PC 基址+0x147a38）
 * 在失败窗口内做入口参数/源 UChar 缓冲转储，并对命中目标缓冲的调用做
 * 逐指令寄存器跟踪；用于区分「源已损坏」与「模拟器转换语义错误」。
 *
 * 基址：ARMEMU_MMAPLOG 实测多次运行恒为 0x783fa08000（norandmaps）；
 * 运行时以 guest 内存字节与宿主 libicuuc.so 的 .text 复核，不符即报错退出。
 *
 * 编译：
 *   clang -g -O1 -DARMEMU_PHYS_BASE=0x40000000 -DARMEMU_DRAM_MB=1024 \
 *     -Icore -o build/diag_w51 tools/diag_w51.c core/arm64.c core/machine.c \
 *     core/boot.c core/virtio.c core/virtio_net.c -lm
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arm64.h"
#include "arm64_internal.h"
#include "machine.h"

#define ICU_VA_BASE   0x783fa08000ull
#define ICU_ENTRY_OFF 0x147a38ull
#define ICU_END_OFF   0x147c88ull
#define ART_VA_BASE    0x75ad400000ull
#define ART_GCCR_OFF   0x6d3720ull   /* JNI<false>::GetCharArrayRegion */

static emu64 *g_e;
static armemu_machine *g_m;
static uint8_t *g_file;
static size_t g_fsize;
static uint8_t *g_art;
static size_t g_artz;
static int g_verified;
static int g_art_verified;

static int g_focus;
static long g_tr_n;
static uint64_t g_sw_lo_cyc = 7308930000ull, g_sw_hi_cyc = 7308942700ull;
static uint64_t g_sw_lo_va = 0x7ffce3ae00ull, g_sw_hi_va = 0x7ffce3b200ull;
static long g_sw_n;
static long g_sw_max = 60000;
static unsigned long long g_stat_allwr, g_stat_stkwr;
static uint64_t g_gccr_cyc;
static uint64_t g_rd_lo = 7308941400ull, g_rd_hi = 7308941700ull;
static long g_rd_n;
static long g_rd_max = 300;
static uint64_t g_src_va, g_src_lim, g_tgt_va, g_tgt_lim, g_args_va;
static uint64_t g_focus_pa_lo, g_focus_pa_hi;
static long g_wr_n;
static uint64_t g_main_tid;

static uint8_t *readf(const char *p, size_t *sz) {
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(n);
    if (fread(b, 1, n, f) != (size_t)n) exit(2);
    fclose(f); *sz = n; return b;
}

static uint64_t va2pa(uint64_t va) {
    uint64_t desc[4];
    if (armemu_dbg_walk_dump(g_e, va, desc) != 0) return 0;
    return (desc[3] & 0xFFFFFFFFF000ull) | (va & 0xFFFull);
}

static int rd_mem(uint64_t pa, void *buf, size_t n) {
    if (!pa || pa + n > g_e->memsz) return -1;
    memcpy(buf, g_e->mem + pa, n);
    return 0;
}

static int rd_u64_va(uint64_t va, uint64_t *out) {
    uint64_t pa = va2pa(va);
    if (!pa) return -1;
    return rd_mem(pa, out, 8);
}

static void hexdump_line(const char *tag, const uint8_t *b, size_t n) {
    fprintf(stderr, "%s", tag);
    for (size_t i = 0; i < n; i++) fprintf(stderr, "%02x", b[i]);
    fprintf(stderr, "\n");
}

/* 入口：读取 UConverterFromUnicodeArgs 并解码 source（UTF-16LE） */
static void dump_entry(void) {
    uint64_t args = g_e->x[0], status = g_e->x[1];
    uint64_t conv = 0, src = 0, srcL = 0, tgt = 0, tgtL = 0;
    int okc = rd_u64_va(args + 8, &conv);
    int oks = rd_u64_va(args + 0x10, &src);
    int okl = rd_u64_va(args + 0x18, &srcL);
    int okt = rd_u64_va(args + 0x20, &tgt);
    int oktl = rd_u64_va(args + 0x28, &tgtL);
    g_args_va = args; g_src_va = src; g_src_lim = srcL;
    g_tgt_va = tgt; g_tgt_lim = tgtL;
    uint64_t tgt_pa = va2pa(tgt);
    uint64_t src_pa = va2pa(src);
    uint32_t st = 0;
    if (status) rd_u64_va(status, (uint64_t *)&st);

    /* 解码 source 前 80 个 UChar */
    char ascii[128]; int na = 0; int bad = 0;
    uint8_t ub[160];
    uint64_t nbytes = srcL > src ? (srcL - src) : 0;
    if (nbytes > sizeof ub) nbytes = sizeof ub;
    if (src_pa && rd_mem(src_pa, ub, nbytes) == 0) {
        for (uint64_t i = 0; i + 1 < nbytes && na < 100; i += 2) {
            unsigned c = ub[i] | (ub[i + 1] << 8);
            if (c < 32 || c >= 127) { ascii[na++] = '.'; if (c) bad++; }
            else ascii[na++] = (char)c;
        }
    } else bad = -1;
    ascii[na] = 0;

    fprintf(stderr,
            "[icu-entry] cyc=%llu tid=%llx args=%llx(%d) status=%llx st=%u "
            "conv=%llx src=%llx srclim=%llx srcpa=%llx tgt=%llx tgtlim=%llx "
            "tgtpa=%llx srcok=%d srclimok=%d tgtok=%d lr=%llx content=[%s]\n",
            (unsigned long long)g_e->cycles,
            (unsigned long long)g_e->tpidr_el0, (unsigned long long)args, okc,
            (unsigned long long)status, st, (unsigned long long)conv,
            (unsigned long long)src, (unsigned long long)srcL,
            (unsigned long long)src_pa, (unsigned long long)tgt,
            (unsigned long long)tgtL, (unsigned long long)tgt_pa,
            oks, okl, okt,
            (unsigned long long)g_e->x[30], ascii);
    if (src_pa && nbytes) {
        hexdump_line("[icu-src-hex] ", ub, nbytes > 64 ? 64 : nbytes);
    }
    /* 关注条件：内容含 phonenumbers/phonenumb，或目标 PA 落在名称缓冲窗口 */
    int focus = (strstr(ascii, "phonenumb") != NULL) ||
                (tgt_pa >= 0x741df000ull && tgt_pa < 0x741e1000ull);
    if (focus) {
        g_focus = 1; g_tr_n = 0;
        g_focus_pa_lo = tgt_pa; g_focus_pa_hi = tgt_pa + 256;
        fprintf(stderr,
                "[icu-focus] ON cyc=%llu tgtpa=%llx x0..x30:\n",
                (unsigned long long)g_e->cycles,
                (unsigned long long)tgt_pa);
        for (int i = 0; i < 31; i++)
            fprintf(stderr, "  x%-2d=%016llx\n", i,
                    (unsigned long long)g_e->x[i]);
        fprintf(stderr, "  sp0=%016llx nzcv=%x el=%u lr=%016llx\n",
                (unsigned long long)g_e->sp[0], g_e->nzcv, g_e->el,
                (unsigned long long)g_e->x[30]);
        /* 帧链回溯：x29 -> 保存的 x29/x30 */
        uint64_t fp = g_e->x[29];
        for (int k = 0; k < 12; k++) {
            uint64_t pa = va2pa(fp);
            if (!pa || pa + 16 > g_e->memsz) break;
            uint64_t nfp = 0, lr = 0;
            memcpy(&nfp, g_e->mem + pa, 8);
            memcpy(&lr, g_e->mem + pa + 8, 8);
            fprintf(stderr, "  frame[%d] fp=%llx lr=%llx\n", k,
                    (unsigned long long)fp, (unsigned long long)lr);
            if (!nfp || nfp <= fp) break;
            fp = nfp;
        }
    }
}

static void step_hook(void *user) {
    (void)user;
    armemu_machine_tick(g_m);
    uint64_t pc = g_e->pc;

    if (!g_verified && g_e->cycles >= 5900000000ull) {
        /* 用宿主文件复核 VA 基址 */
        uint64_t pa_txt = va2pa(ICU_VA_BASE + 0xc0000ull);
        uint64_t pa_ent = va2pa(ICU_VA_BASE + ICU_ENTRY_OFF);
        uint8_t b1[16], b2[4];
        int ok = 1;
        if (!pa_txt || rd_mem(pa_txt, b1, 16) != 0) ok = 0;
        else if (memcmp(b1, g_file + 0xc0000, 16) != 0) ok = 0;
        if (ok) {
            if (!pa_ent || rd_mem(pa_ent, b2, 4) != 0) ok = 0;
            else if (memcmp(b2, g_file + ICU_ENTRY_OFF, 4) != 0) ok = 0;
        }
        uint64_t art_pa = va2pa(ART_VA_BASE + ART_GCCR_OFF);
        uint8_t ab[4];
        if (!art_pa || rd_mem(art_pa, ab, 4) != 0 ||
            memcmp(ab, g_art + ART_GCCR_OFF, 4) != 0) g_art_verified = 0;
        else g_art_verified = 1;
        fprintf(stderr, "[w51] art base=%llx pa=%llx ok=%d\n",
                (unsigned long long)ART_VA_BASE, (unsigned long long)art_pa,
                g_art_verified);
        g_verified = ok;
        fprintf(stderr, "[w51] verify icu base=%llx txt_pa=%llx ent_pa=%llx ok=%d\n",
                (unsigned long long)ICU_VA_BASE, (unsigned long long)pa_txt,
                (unsigned long long)pa_ent, ok);
        if (!ok) { fprintf(stderr, "[w51] BASE VERIFY FAIL\n"); }
    }

    if (g_art_verified &&
        (pc == ART_VA_BASE + ART_GCCR_OFF || pc == ART_VA_BASE + 0x4720acull) &&
        g_e->cycles >= 7308000000ull) {
        int slen = (int)g_e->x[3];
        if (slen >= 40 && slen <= 70) {
            g_gccr_cyc = g_e->cycles;
            fprintf(stderr,
                    "[gccr] cyc=%llu pc=%llx env=%llx arr=%llx start=%d len=%d "
                    "dst=%llx lr=%llx\n",
                    (unsigned long long)g_e->cycles,
                    (unsigned long long)pc,
                    (unsigned long long)g_e->x[0], (unsigned long long)g_e->x[1],
                    (int)g_e->x[2], slen, (unsigned long long)g_e->x[4],
                    (unsigned long long)g_e->x[30]);
            const char *av = getenv("W51_ARR_VA");
            if (av) {
                unsigned long long ava = strtoull(av, NULL, 16);
                uint64_t apa = va2pa(ava);
                uint8_t ab[128];
                fprintf(stderr, "[arrdump] cyc=%llu va=%llx pa=%llx ",
                        (unsigned long long)g_e->cycles,
                        (unsigned long long)ava, (unsigned long long)apa);
                if (apa && rd_mem(apa, ab, sizeof ab) == 0) {
                    for (int i = 0; i < 128; i++) fprintf(stderr, "%02x", ab[i]);
                    fprintf(stderr, " | ");
                    for (int i = 0; i + 1 < 128; i += 2) {
                        unsigned c = ab[i] | (ab[i + 1] << 8);
                        fputc(c >= 32 && c < 127 ? (int)c : '.', stderr);
                    }
                }
                fprintf(stderr, "\n");
            }
        }
    }
    if (g_verified && pc == ICU_VA_BASE + ICU_ENTRY_OFF &&
        g_e->cycles >= 7290000000ull && g_e->cycles <= 7315000000ull) {
        if (!g_main_tid) g_main_tid = g_e->tpidr_el0;
        dump_entry();
    }

    if (g_focus) {
        if (pc >= ICU_VA_BASE + ICU_ENTRY_OFF && pc < ICU_VA_BASE + ICU_END_OFF) {
            if (g_tr_n < 900) {
                /* 读取当前 source 指针处的 UChar（若可翻译） */
                uint64_t cur = g_e->x[9];
                uint64_t cur_pa = va2pa(cur);
                uint64_t u = 0xffffffffffffffffull;
                if (cur_pa && cur_pa + 2 <= g_e->memsz)
                    u = g_e->mem[cur_pa] | ((uint64_t)g_e->mem[cur_pa + 1] << 8);
                fprintf(stderr,
                        "[tr %ld] cyc=%llu pc=%llx x9=%llx x10=%llx x11=%llx "
                        "x12=%llx x13=%llx w15=%llx w16=%llx w17=%llx "
                        "cur_u=%llx\n",
                        g_tr_n, (unsigned long long)g_e->cycles,
                        (unsigned long long)pc,
                        (unsigned long long)g_e->x[9], (unsigned long long)g_e->x[10],
                        (unsigned long long)g_e->x[11], (unsigned long long)g_e->x[12],
                        (unsigned long long)g_e->x[13],
                        (unsigned long long)(g_e->x[15] & 0xffff),
                        (unsigned long long)(g_e->x[16] & 0xffff),
                        (unsigned long long)(g_e->x[17] & 0xffff),
                        (unsigned long long)u);
                g_tr_n++;
            }
        } else if (g_tr_n > 0) {
            fprintf(stderr, "[icu-focus] OFF cyc=%llu tr=%ld nextpc=%llx\n",
                    (unsigned long long)g_e->cycles, g_tr_n,
                    (unsigned long long)pc);
            g_focus = 0;
        }
    }
}

static void memhook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    (void)user; (void)walked;
    if (!is_write) {
        if (g_rd_n < g_rd_max && g_e->cycles >= g_rd_lo &&
            g_e->cycles <= g_rd_hi && bytes >= 8) {
            g_rd_n++;
            fprintf(stderr,
                    "[rd %ld] cyc=%llu pc=%llx va=%llx pa=%llx bytes=%d "
                    "val=%llx\n",
                    g_rd_n, (unsigned long long)g_e->cycles,
                    (unsigned long long)g_e->pc, (unsigned long long)va,
                    (unsigned long long)pa, bytes, (unsigned long long)val);
        }
        return;
    }
    /* 目标转换缓冲写点 */
    if (g_focus && g_wr_n < 400 &&
        pa >= g_focus_pa_lo && pa < g_focus_pa_hi) {
        g_wr_n++;
        fprintf(stderr,
                "[fw %ld] cyc=%llu pc=%llx va=%llx pa=%llx bytes=%d val=%llx\n",
                g_wr_n, (unsigned long long)g_e->cycles,
                (unsigned long long)g_e->pc, (unsigned long long)va,
                (unsigned long long)pa, bytes,
                (unsigned long long)val);
        return;
    }
    /* 计数：确认 mem_hook 的 va 对用户栈写有效 */
    if (g_e->cycles >= g_sw_lo_cyc && g_e->cycles <= g_sw_hi_cyc) {
        g_stat_allwr++;
        if (va >= 0x7ffc000000ull) g_stat_stkwr++;
    }
    /* 源 UChar 栈缓冲写点（窄周期窗，抓首个污染写者） */
    if (g_sw_n < g_sw_max && g_e->cycles >= g_sw_lo_cyc &&
        g_e->cycles <= g_sw_hi_cyc && va >= g_sw_lo_va && va < g_sw_hi_va) {
        g_sw_n++;
        fprintf(stderr,
                "[sw %ld] cyc=%llu pc=%llx va=%llx pa=%llx bytes=%d val=%llx\n",
                g_sw_n, (unsigned long long)g_e->cycles,
                (unsigned long long)g_e->pc, (unsigned long long)va,
                (unsigned long long)pa, bytes, (unsigned long long)val);
    }
}

static void out_cb(const char *s, void *user) { (void)user; fputs(s, stdout); }

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s boot vendor_boot init_boot [max]\n", argv[0]); return 2; }
    uint64_t max = argc > 4 ? strtoull(argv[4], NULL, 0) : 7311000000ull;
    { const char *s = getenv("W51_SRCW_CYC"); if (s) {
        unsigned long long a, b; if (sscanf(s, "%llu-%llu", &a, &b) == 2) {
            g_sw_lo_cyc = a; g_sw_hi_cyc = b; } } }
    { const char *s = getenv("W51_SRCW_VA"); if (s) {
        unsigned long long a, b; if (sscanf(s, "%llx-%llx", &a, &b) == 2) {
            g_sw_lo_va = a; g_sw_hi_va = b; } } }
    { const char *s = getenv("W51_RDW_CYC"); if (s) {
        unsigned long long a, b; if (sscanf(s, "%llu-%llu", &a, &b) == 2) {
            g_rd_lo = a; g_rd_hi = b; } } }
    size_t bs, vs, is;
    uint8_t *boot = readf(argv[1], &bs);
    uint8_t *vb = readf(argv[2], &vs);
    uint8_t *ib = readf(argv[3], &is);
    g_file = readf("build/w51_libicuuc.so", &g_fsize);
    g_art = readf("build/w47/libart.so", &g_artz);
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
    emu64_set_jit(e, 0);
    emu64_set_step_hook(e, step_hook, e);
    emu64_set_mem_hook(e, memhook, e);
    setbuf(stdout, NULL); setbuf(stderr, NULL);
    int rc = emu64_run(e, entry, max);
    fprintf(stderr,
            "\n[w51] win=[%llu,%llu] vawin=[%llx,%llx]\n",
            (unsigned long long)g_sw_lo_cyc, (unsigned long long)g_sw_hi_cyc,
            (unsigned long long)g_sw_lo_va, (unsigned long long)g_sw_hi_va);
    fprintf(stderr, "[w51] done rc=%d err=%d cycles=%llu verified=%d focus=%d wr=%ld sw=%ld allwr=%llu stkwr=%llu\n",
            rc, emu64_last_error(e), (unsigned long long)emu64_cycles(e),
            g_verified, g_focus, g_wr_n, g_sw_n, g_stat_allwr, g_stat_stkwr);
    emu64_free(e);
    return 0;
}
