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
static long long n_evt, n_svc;

static void snap_event(emu64 *e) {
    /* 环形缓冲：保留最后 RING 条（含致命中止），停机后统一输出 */
    if (n_evt < RING) {} else memmove(ring, ring + 1, (RING - 1) * sizeof(ring[0]));
    long long i = n_evt < RING ? n_evt : RING - 1;
    ring[i].n = n_evt;
    ring[i].esr = e->esr_el1; ring[i].far = e->far_el1; ring[i].elr = e->elr_el[1];
    ring[i].spsr = e->spsr_el[1]; ring[i].sp = e->sp[0];
    for (int k = 0; k < 9; k++) ring[i].x[k] = e->x[k];
    ring[i].insn = rd_user_insn(e, e->elr_el[1]);
    /* 真 SVC（ec=0x15）直接捕获前 40 条（read 的 buf 在 x1，按 x0 过滤会漏） */
    if (((e->esr_el1 >> 26) & 0x3F) == 0x15 && n_svc < 40) {
        printf("[SVC #%lld] pc=%llx x8=%llx x0=%llx x1=%llx x2=%llx\n",
               n_svc, (unsigned long long)e->pc, (unsigned long long)e->x[8],
               (unsigned long long)e->x[0], (unsigned long long)e->x[1],
               (unsigned long long)e->x[2]);
        n_svc++;
    }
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
static long long cap_n = 0, cap_n401098 = 0, n_svc = 0;
#define CAP_MAX 800
static uint64_t cap_pc[CAP_MAX];

static int tr_mode;
static long long t_cnt;
static void step_hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    budget++;
    /* EL0 轨迹：脚本读取停止后 300 条 */
    if (tr_mode && t_cnt < 300 && (e->el & 3) == 0) {
        printf("[T %lld] %llx\n", t_cnt, (unsigned long long)e->pc);
        t_cnt++;
    }
    /* EL0 数据中止捕获（r50 ⑤）：内核 el0_da 向量入口 dump far/esr */
    {
        static int da_cnt = 0;
        if ((e->el & 3) == 1 && e->pc == (e->vbar_el1 + 0x400) &&
            ((e->esr_el1 >> 26) & 0x3F) == 0x24 && da_cnt < 64) {
            printf("[EL0-DA %d] far=%llx esr=%llx elr=%llx x3=%llx x4=%llx x5=%llx\n",
                   da_cnt,
                   (unsigned long long)e->far_el1,
                   (unsigned long long)e->esr_el1,
                   (unsigned long long)e->elr_el[1],
                   (unsigned long long)e->x[3], (unsigned long long)e->x[4],
                   (unsigned long long)e->x[5]);
            da_cnt++;
        }
    }
    /* r50 ⑧/⑨：SVC 号+ERET 返回值跟踪（定位 abort 上游失败系统调用） */
    {
        static long long svc_x8 = -1, svc_pc = 0;
        static int svcc = 0;
        if ((e->el & 3) == 1 && e->pc == (e->vbar_el1 + 0x400) &&
            ((e->esr_el1 >> 26) & 0x3F) == 0x15) {
            svc_x8 = e->x[8]; svc_pc = e->elr_el[1];
        } else if ((e->el & 3) == 0 && svc_x8 >= 0) {
            if (svcc < 48) {
                printf("[SVC %lld] x8=%llx from=%llx ret=%llx\n", svcc,
                       (unsigned long long)svc_x8,
                       (unsigned long long)svc_pc,
                       (unsigned long long)e->x[0]);
                svcc++;
            }
            svc_x8 = -1;
        }
    }
    /* r50 ⑩j：memset 越界检查——范围越过当前 brk（0x3d6deb20）即记录 */
    {
        static int ms_cnt = 0;
        if ((e->el & 3) == 0 && e->pc == 0x402640ull && ms_cnt < 32) {
            uint64_t end = e->x[0] + e->x[2];
            if (end > 0x3d6deb20ull) {
                printf("[MSTRAP %d] x0=%llx x2=%llx end=%llx lr=%llx\n",
                       ms_cnt, (unsigned long long)e->x[0],
                       (unsigned long long)e->x[2],
                       (unsigned long long)end,
                       (unsigned long long)e->x[30]);
                ms_cnt++;
            }
        }
    }
    /* r50 ⑩k：__libc_message_impl 入口捕获——还原 glibc 报错上下文 */
    {
        static int lm_cnt = 0;
        if ((e->el & 3) == 0 && e->pc == 0x41a100ull && lm_cnt < 2) {
            uint64_t a0 = e->x[0], a1 = e->x[1];
            printf("[LIBMSG %d] x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx\n",
                   lm_cnt, (unsigned long long)a0, (unsigned long long)a1,
                   (unsigned long long)e->x[2], (unsigned long long)e->x[3],
                   (unsigned long long)e->x[4], (unsigned long long)e->x[5]);
            for (int b = 0; b < 3; b++) {
                uint64_t p = b == 2 ? e->x[2] : (b ? a1 : a0), wdesc[4];
                printf("[LIBMSG str%d @%llx] ", b, (unsigned long long)p);
                if (armemu_dbg_walk_dump(e, p, wdesc) != 0) {
                    printf("(walk fail)\n");
                    continue;
                }
                uint64_t pa = (wdesc[3] & 0xFFFFFFFFF000ull) | (p & 0xFFF);
                for (int i = 0; i < 96; i++) {
                    uint8_t c = e->mem[pa + i];
                    if (c == 0) break;
                    putchar(c >= 0x20 && c < 0x7f ? c : '?');
                }
                printf("\n");
            }
            lm_cnt++;
        }
    }
    /* r50 ⑩n：memcpy 入口捕获——dest 落堆区且长度≥0x40 的调用者 */
    {
        static int mc_cnt = 0;
        if ((e->el & 3) == 0 && e->pc == 0x401b80ull && mc_cnt < 32) {
            uint64_t d = e->x[0], n = e->x[2];
            if (d >= 0x3d6de000ull && d < 0x3d6deb20ull && n >= 0x40) {
                printf("[MC %d] dst=%llx src=%llx len=%llx lr=%llx\n",
                       mc_cnt, (unsigned long long)d,
                       (unsigned long long)e->x[1],
                       (unsigned long long)n,
                       (unsigned long long)e->x[30]);
                mc_cnt++;
            }
        }
    }
    /* r50 ⑩o：abort 时刻堆区快照——TLS 块周边 256B（chunk 头+top size） */
    {
        static int hs_cnt = 0;
        if ((e->el & 3) == 0 && e->pc == 0x400404ull && hs_cnt < 1) {
            printf("[HEAPSNAP] 0x3d6de700-800:\n");
            for (uint64_t a = 0x3d6de700ull; a < 0x3d6de800ull; a += 32) {
                uint64_t wdesc[4];
                if (armemu_dbg_walk_dump(e, a, wdesc) != 0) continue;
                uint64_t pa = (wdesc[3] & 0xFFFFFFFFF000ull) | (a & 0xFFF);
                printf("  %llx:", (unsigned long long)a);
                for (int i = 0; i < 32; i++)
                    printf(" %02x", e->mem[pa + i]);
                printf("\n");
            }
            hs_cnt++;
        }
    }
    /* r50 ⑩p：堆内 memset 调用点捕获——定位重叠分配（0x730B calloc）调用链 */
    {
        static int hm_cnt = 0;
        if ((e->el & 3) == 0 && e->pc == 0x402640ull && hm_cnt < 16) {
            uint64_t st = e->x[0], n = e->x[2];
            if (st >= 0x3d6de000ull && st < 0x3d6deb20ull) {
                printf("[HMSET %d] x0=%llx x2=%llx lr=%llx\n",
                       hm_cnt, (unsigned long long)st,
                       (unsigned long long)n,
                       (unsigned long long)e->x[30]);
                hm_cnt++;
            }
        }
    }
    /* r50 ⑩c：abort() 入口捕获——抓调用者 lr 定位 abort 上游 */
    {
        static int ab_cnt = 0;
        if ((e->el & 3) == 0 && e->pc == 0x400380ull && ab_cnt < 4) {
            printf("[ABORT %d] lr=%llx x0=%llx\n", ab_cnt,
                   (unsigned long long)e->x[30], (unsigned long long)e->x[0]);
            ab_cnt++;
        }
    }
    /* r50 ⑦：brk 停点返回现场——glibc rt_sigprocmask svc 后的 brk */
    {
        static int brk_cnt = 0;
        if ((e->el & 3) == 0 && e->pc == 0x400404ull && brk_cnt < 2) {
            printf("[BRKRET %d] x0=%llx x1=%llx x2=%llx x8=%llx lr=%llx\n",
                   brk_cnt,
                   (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                   (unsigned long long)e->x[2], (unsigned long long)e->x[8],
                   (unsigned long long)e->x[30]);
            brk_cnt++;
        }
    }
    /* read(fd=10) 返回值取证：SVC 入口记下，ERET 回用户（el 1→0）时打印返回值
     * 与缓冲区即时内容 */
    {
        static uint64_t rd_buf = 0; static int rd_pending = 0, rd_print = 0;
        if ((e->el & 3) == 1 && e->pc == (e->vbar_el1 + 0x400) &&
            ((e->esr_el1 >> 26) & 0x3F) == 0x15 && e->x[8] == 0x3f) {
            rd_buf = e->x[1]; rd_pending = 1;
        } else if (rd_pending && (e->el & 3) == 0) {
            rd_pending = 0;
            if (rd_print < 8) {
                printf("[READRET] x0=%llx buf[:32]:", (unsigned long long)e->x[0]);
                for (int i = 0; i < 32; i++) printf(" %02x", e->mem[rd_buf + i]);
                printf("\n");
                rd_print++;
            }
        }
    }
    /* vbar_el1 变更监视：抓改写指令（正常仅内核启动期一次） */
    {
        static uint64_t last_vbar = 0; static int vn = 0;
        if (e->vbar_el1 != last_vbar) {
            if (vn < 8)
                printf("[VBAR %d] pc=%llx el=%d vbar=%llx\n", vn,
                       (unsigned long long)e->pc, (int)(e->el & 3),
                       (unsigned long long)e->vbar_el1);
            vn++;
            last_vbar = e->vbar_el1;
        }
    }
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
    /* 扫描循环（elr=0x401098）首次进入现场：调用方 x30 + 缓冲区/字符集内容 */
    if ((e->el & 3) == 0 && e->pc == 0x401098ull && cap_n401098 < 2) {
        printf("[401098 #%lld] x30=%llx x0=%llx x1=%llx x6=%llx\n",
               cap_n401098, (unsigned long long)e->x[30],
               (unsigned long long)e->x[0], (unsigned long long)e->x[1],
               (unsigned long long)e->x[6]);
        if (cap_n401098 == 0) {
            printf("[BUF x0+0..31]:");
            for (int i = 0; i < 32; i++) printf(" %02x", e->mem[e->x[0] + i]);
            printf("\n[CS x1+0..31]:");
            for (int i = 0; i < 32; i++) printf(" %02x", e->mem[e->x[1] + i]);
            printf("\n");
        }
        cap_n401098++;
    }
    /* ubfx 计算链取证：0x515ff8（第一条 ubfx 后）与 0x516014（str 前） */
    if ((e->el & 3) == 0 && cap_n401098 < 2) {
        if (e->pc == 0x515ff8ull || e->pc == 0x516014ull)
            printf("[UBFX pc=%llx] x19=%llx x0=%llx x1=%llx\n",
                   (unsigned long long)e->pc, (unsigned long long)e->x[19],
                   (unsigned long long)e->x[0], (unsigned long long)e->x[1]);
    }
}

static void (*old_hook)(void *user, uint64_t va, uint64_t pa, int bytes,
                        uint64_t val, int is_write, int walked);
static void *old_user;
static long long w_cnt, r_cnt, t_cnt, e_cnt, b_cnt;

static void wr_hook(void *user, uint64_t va, uint64_t pa, int bytes,
                    uint64_t val, int is_write, int walked) {
    emu64 *user_e = (emu64 *)user;
    if (old_hook) old_hook(old_user, va, pa, bytes, val, is_write, walked);
    /* r50 ⑩g：堆顶 chunk size 字段写入监视（定位 corrupted top size 越写者） */
    {
        static int ht_cnt = 0;
        if (ht_cnt < 64 && val != 0 &&
            va >= 0x5f9000ull && va < 0x5f9b20ull) {
            printf("[HEAPTOP %d] va=%llx w=%d val=%llx pc=%llx el=%d\n",
                   ht_cnt, (unsigned long long)va,
                   is_write, (unsigned long long)val,
                   (unsigned long long)user_e->pc, user_e->el & 3);
            ht_cnt++;
        }
    }
    /* r50 ⑩d：全局 0x5f38d8（abort 触发检查位）访问序列监视 */
    {
        static int g_cnt = 0;
        if (g_cnt < 24 && va >= 0x5f38d0ull && va < 0x5f38e0ull) {
            printf("[GFLAG %d] va=%llx pa=%llx w=%d val=%llx pc=%llx el=%d\n",
                   g_cnt, (unsigned long long)va, (unsigned long long)pa,
                   is_write, (unsigned long long)val,
                   (unsigned long long)user_e->pc, user_e->el & 3);
            g_cnt++;
        }
    }
    /* strcspn 位图取证：0x40107c（ld1 前栈位图）与 0x401098（ld1 后 v4/v5） */
    if ((user_e->el & 3) == 0 &&
        (user_e->pc == 0x40107cull || user_e->pc == 0x401098ull ||
         user_e->pc == 0x401080ull) && b_cnt < 30) {
        uint64_t sp_real = user_e->sp[user_e->el & 3];
        printf("[BMP pc=%llx sp=%llx sp32(PA-translated)]:",
               (unsigned long long)user_e->pc, (unsigned long long)sp_real);
        uint64_t wdesc[4];
        if (armemu_dbg_walk_dump(user_e, sp_real, wdesc) == 0) {
            uint64_t spa = (wdesc[3] & 0xFFFFFFFFF000ull) | (sp_real & 0xFFF);
            for (int i = 0; i < 32; i++)
                printf(" %02x", user_e->mem[spa + i]);
        } else {
            printf(" (walk fail)");
        }
        printf("\n[V4V5] v4:");
        for (int i = 0; i < 16; i++) printf(" %02x", user_e->fregs[4][i]);
        printf(" v5:");
        for (int i = 0; i < 16; i++) printf(" %02x", user_e->fregs[5][i]);
        printf("\n");
        b_cnt++;
    }
    /* 编码器输出序列监视：pc=0x518834 的全部写（重建编码流） */
    if (is_write && ((emu64 *)user)->pc == 0x518834ull && e_cnt < 80) {
        printf("[ENC %lld] x19=%llx w26=%llx\n",
               e_cnt, (unsigned long long)((emu64 *)user)->x[19],
               (unsigned long long)((emu64 *)user)->x[26]);
        e_cnt++;
    }
    /* CTL 缓冲区本体写入监视：PA [0x41ca4988,0x41ca4b50)，全量 0-200 */
    if (is_write && pa >= 0x41ca4988ull && pa < 0x41ca4b50ull &&
        w_cnt < 200) {
        printf("[WR %lld] pc=%llx va=%llx pa=%llx bytes=%d val=%llx\n",
               w_cnt, (unsigned long long)((emu64 *)user)->pc, (unsigned long long)va,
               (unsigned long long)pa, bytes, (unsigned long long)val);
    }
    if (is_write && pa >= 0x41ca4988ull && pa < 0x41ca4b50ull && w_cnt < 200)
        w_cnt++;
    /* 脚本数据页读取监视：仅 EL0 读取（pc<0x1000000），看 ash 是否消费脚本 */
    if (!is_write && pa >= 0x41ca2150ull && pa < 0x41ca22b8ull &&
        ((emu64 *)user)->pc < 0x1000000ull) {
        if (r_cnt < 200)
            printf("[RD %lld] pc=%llx va=%llx pa=%llx bytes=%d\n",
                   r_cnt, (unsigned long long)((emu64 *)user)->pc,
                   (unsigned long long)va, (unsigned long long)pa, bytes);
        r_cnt++;
        if (r_cnt == 40) tr_mode = 1;
    }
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
    e->mem_hook = wr_hook; e->mem_hook_user = e;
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
    /* 字符串内容取证：起点 128B + 尾部 128B + 区域内首个 0x00 字节位置 */
    uint64_t s = 0x1a2c9988ull, e4k = 0x1a400000ull;
    printf("[STR start]:");
    for (int i = 0; i < 64; i++) printf(" %02x", e->mem[s + i]);
    printf("\n[STR ascii start] %.64s\n", (char *)(e->mem + s));
    printf("[STR tail]:");
    for (int i = 0; i < 64; i++) printf(" %02x", e->mem[e4k - 128 + i]);
    printf("\n[STR ascii tail] %.64s\n", (char *)(e->mem + e4k - 128));
    long long first0 = -1, zeros = 0;
    for (uint64_t a = s; a < e4k; a++) {
        if (e->mem[a] == 0) { if (first0 < 0) first0 = (long long)(a - s); zeros++; }
    }
    printf("[STR zeros] first0_off=%lld zeros=%lld (region %llx..%llx)\n",
           first0, zeros, (unsigned long long)s, (unsigned long long)e4k);
    /* read() 目标缓冲区（SVC#28 read(fd=10,buf=0x1a2ca150,0x3ff)）内容取证 */
    printf("[RDBUF 0x1a2ca150]:");
    for (int i = 0; i < 64; i++) printf(" %02x", e->mem[0x1a2ca150 + i]);
    printf("\n[RDBUF ascii] %.64s\n", (char *)(e->mem + 0x1a2ca150));
    /* 终态用户页 walk：0x1a2ca150 与扫描起点 0x1a2c9988 的映射+内容 */
    {
        uint64_t was[2] = { 0x1a2ca150ull, 0x1a2c9988ull };
        for (int w = 0; w < 2; w++) {
            uint64_t va = was[w];
            uint64_t desc[4];
            int wrc = armemu_dbg_walk_dump(e, va, desc);
            printf("[USERWALK %llx rc=%d L3=%llx]\n", (unsigned long long)va, wrc,
                   wrc == 0 ? (unsigned long long)desc[3] : 0ull);
            if (wrc == 0) {
                uint64_t pa = (desc[3] & 0xFFFFFFFFF000ull) | (va & 0xFFF);
                printf("[USERPA %llx] mem[:64]:", (unsigned long long)pa);
                for (int i = 0; i < 64; i++) printf(" %02x", e->mem[pa + i]);
                printf("\n[USERPA ascii] %.64s\n", (char *)(e->mem + pa));
            }
        }
    }
    /* 物理内存全文搜索：init 脚本文本是否曾写入 RAM（initramfs 解包取证） */
    {
        const char *pats[2] = { "L4-REAL-USERLAND", "#!/bin/sh" };
        for (int p = 0; p < 2; p++) {
            int hits = 0;
            printf("[MEMSEARCH '%s']:", pats[p]);
            for (uint64_t a = 0; a + 64 <= e->memsz && hits < 8; a++) {
                if (e->mem[a] == pats[p][0] &&
                    memcmp(e->mem + a, pats[p], strlen(pats[p])) == 0) {
                    printf(" %llx", (unsigned long long)a);
                    hits++;
                }
            }
            printf(" (hits=%d)\n", hits);
        }
    }
    printf("\n[rc=%d err=%d pc=%llx el=%d halted=%d budget>=%lld events=%lld]\n",
           rc, emu64_last_error(e), (unsigned long long)e->pc, (int)(e->el & 3),
           e->halted, budget, evt_n);
    emu64_free(e);
    return 0;
}
