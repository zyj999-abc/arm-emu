/* diag_w8.c — 波8：全量捕获异常入口现场（不限容），定位每次 SIGSEGV 的
 * elr/far/esr(EC/ISS)/触发指令编码，并把串口事件（Segmentation fault / panic）
 * 与最近若干中止现场（ring）关联。
 *
 * 用法：clang -g -O1 -Icore -Itools -o build/diag_w8 tools/diag_w8.c \
 *        core/arm64.c core/machine.c core/boot.c
 *      ./build/diag_w8 [max_insns] [initrd]
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64_internal.h"
#include "machine.h"

static armemu_machine *M;
static long long n_ev, n_undef, n_da, n_svc, n_other;
static int stop_flag;

#define RING 32
static char ring[RING][512];
static int ring_n;                     /* 已写入条数（循环） */

/* 串口累积（保留尾部 2MB） */
static char ser[2 << 20];
static size_t ser_len;
static const char *SIGMSG = "Segmentation fault";
static size_t sig_scan;
static int n_sigmsg;

static uint32_t rd_user_insn(emu64 *e, uint64_t va) {
    uint64_t desc[4] = {0, 0, 0, 0};
    if (armemu_dbg_walk_dump(e, va, desc) != 0) return 0xFFFFFFFFu;
    uint64_t pa = (desc[3] & 0xFFFFFFFFF000ull) | (va & 0xFFFull);
    if (pa + 4 > e->memsz) return 0xFFFFFFFFu;
    uint32_t w; memcpy(&w, e->mem + pa, 4);
    return w;
}

static void push_ring(const char *s) {
    int idx = ring_n % RING;
    snprintf(ring[idx], sizeof(ring[idx]), "%s", s);
    ring_n++;
}

static void dump_ring(const char *tag) {
    printf("[RING %s] last %d events (oldest->newest):\n", tag,
           ring_n < RING ? ring_n : RING);
    int start = ring_n < RING ? 0 : ring_n % RING;
    for (int k = 0; k < (ring_n < RING ? ring_n : RING); k++) {
        int idx = (start + k) % RING;
        printf("  R%02d %s\n", k, ring[idx]);
    }
    fflush(stdout);
}

static void out_cb(const char *s, void *user) {
    (void)user;
    size_t n = strlen(s);
    if (ser_len + n >= sizeof(ser)) {
        size_t drop = ser_len + n - sizeof(ser) + 1;
        if (drop >= ser_len) { ser_len = 0; sig_scan = 0; }
        else {
            memmove(ser, ser + drop, ser_len - drop);
            ser_len -= drop;
            if (sig_scan > drop) sig_scan -= drop; else sig_scan = 0;
        }
    }
    memcpy(ser + ser_len, s, n);
    ser_len += n; ser[ser_len] = 0;
    while (sig_scan + 18 <= ser_len) {
        if (memcmp(ser + sig_scan, SIGMSG, 18) == 0) {
            n_sigmsg++;
            printf("[SERIAL-EVT] #%d Segmentation fault @ser_off=%zu\n",
                   n_sigmsg, sig_scan);
            char tag[32]; snprintf(tag, sizeof(tag), "before-sig%d", n_sigmsg);
            dump_ring(tag);
            sig_scan += 18;
        } else sig_scan++;
    }
    if (!stop_flag && strstr(ser, "Attempted to kill init")) {
        stop_flag = 1;
        printf("[SERIAL-EVT] panic -> halt\n"); fflush(stdout);
    }
}

static uint64_t last_sig[4];
static int have_last;

/* 内核信号投递探针：ARM64 Linux 6.1 符号（System.map）：
 *   arm64_force_sig_fault  ffff80000801fd40  (x0=signo,x1=si_code,x2=addr,x3=msg)
 *   force_sig_fault        ffff8000080ace60
 *   do_bad                 ffff800008038900
 * 命中入口即打印，定位 SIGSEGV(11) 的确切 fault addr。 */
static uint64_t last_kern[3];
static int have_kern;

static void kern_probe(emu64 *e) {
    static const struct { uint64_t pc; const char *name; } tab[] = {
        { 0xffff80000801fd40ull, "arm64_force_sig_fault" },
        { 0xffff8000080ace60ull, "force_sig_fault" },
        { 0xffff800008038900ull, "do_bad" },
    };
    for (unsigned k = 0; k < sizeof(tab) / sizeof(tab[0]); k++) {
        /* step_hook 在指令执行后调用，pc 已越进入口；取入口后 4..20B 窗口 */
        if (e->pc < tab[k].pc + 4 || e->pc >= tab[k].pc + 20) continue;
        uint64_t sig[3] = { e->pc, e->x[0], e->x[2] };
        if (have_kern && !memcmp(sig, last_kern, sizeof(sig))) return;
        memcpy(last_kern, sig, sizeof(sig));
        have_kern = 1;
        printf("[KERN %s] x0(signo)=%lld x1(code)=%lld x2(addr)=%llx "
               "x3=%llx lastEL0far=%llx lastEL0elr=%llx\n",
               tab[k].name, (long long)e->x[0], (long long)e->x[1],
               (unsigned long long)e->x[2], (unsigned long long)e->x[3],
               (unsigned long long)e->far_el1, (unsigned long long)e->elr_el[1]);
        fflush(stdout);
        dump_ring(tab[k].name);
        return;
    }
}

static void step_hook(void *user) {
    emu64 *e = (emu64 *)user;
    armemu_machine_tick(M);
    if (stop_flag) { e->halted = 1; return; }
    if ((e->el & 3) == 1) kern_probe(e);

    if ((e->el & 3) != 1) return;
    if (e->pc != (e->vbar_el1 + 0x400)) return;
    uint64_t sig[4] = { e->esr_el1, e->far_el1, e->elr_el[1], e->pc };
    if (have_last && !memcmp(sig, last_sig, sizeof(sig))) return;
    memcpy(last_sig, sig, sizeof(sig));
    have_last = 1;

    uint64_t ec = (e->esr_el1 >> 26) & 0x3F;
    uint64_t iss = e->esr_el1 & 0x1FFFFFF;
    uint32_t insn = (ec == 0x24 || ec == 0x20 || ec == 0)
                        ? rd_user_insn(e, e->elr_el[1]) : 0xFFFFFFFFu;
    n_ev++;
    if (ec == 0) n_undef++;
    else if (ec == 0x24) n_da++;
    else if (ec == 0x15) n_svc++;
    else n_other++;

    int fsc = iss & 0x3F;
    int interesting = (ec != 0x15) && (ec != 0x24 || fsc != 0x05);
    char line[512];
    snprintf(line, sizeof(line),
             "[EV %lld] ec=%llx iss=%llx elr=%llx far=%llx esr=%llx insn=%08x "
             "x0=%llx x1=%llx x2=%llx x30=%llx sp0=%llx ttbr0=%llx",
             n_ev, (unsigned long long)ec, (unsigned long long)iss,
             (unsigned long long)e->elr_el[1], (unsigned long long)e->far_el1,
             (unsigned long long)e->esr_el1, insn,
             (unsigned long long)e->x[0], (unsigned long long)e->x[1],
             (unsigned long long)e->x[2], (unsigned long long)e->x[30],
             (unsigned long long)e->sp[0], (unsigned long long)e->ttbr0_el1);
    push_ring(line);
    if (interesting) {
        printf("%s\n", line);
        fflush(stdout);
    }
}

int main(int argc, char **argv) {
    unsigned long long b = argc > 1 ? strtoull(argv[1], 0, 0) : 3000000000ull;
    FILE *f = fopen("build/Image", "rb");
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *img = malloc(sz); if (fread(img, 1, sz, f) <= 0) return 1; fclose(f);
    f = fopen("build/board.dtb", "rb"); fseek(f, 0, SEEK_END); long dsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) <= 0) return 1; fclose(f);
    f = fopen(argc > 2 ? argv[2] : "build/rootfs.cpio.gz", "rb"); fseek(f, 0, SEEK_END); long isz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *ird = malloc(isz); if (fread(ird, 1, isz, f) <= 0) return 1; fclose(f);
    emu64 *e = emu64_new(0x44000000);
    setbuf(stdout, NULL);
    M = armemu_machine_default(e);
    emu64_on_output(e, out_cb, NULL);
    emu64_set_step_hook(e, step_hook, e);
    uint64_t entry;
    if (armemu_boot_setup_initrd(e, img, sz, dtb, dsz, ird, isz, &entry) != 0) {
        printf("setup fail\n"); return 1;
    }
    int rc = emu64_run(e, entry, b);
    printf("[END] rc=%d err=%d cycles=%llu pc=%llx el=%d ev=%lld undef=%lld da=%lld "
           "svc=%lld other=%lld sigmsg=%d\n",
           rc, e->last_err, (unsigned long long)e->cycles,
           (unsigned long long)e->pc, (int)(e->el & 3), n_ev, n_undef, n_da,
           n_svc, n_other, n_sigmsg);
    dump_ring("final");
    printf("[END-SERIAL-TAIL]\n");
    size_t off = ser_len > 4000 ? ser_len - 4000 : 0;
    fwrite(ser + off, 1, ser_len - off, stdout);
    printf("\n[END]\n");
    return 0;
}
