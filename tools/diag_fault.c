/* diag_fault.c — L3.2-B 故障现场探针：跑 boot，命中访存故障时倾倒
 * sctlr_el1/ttbr/tcr 与全部寄存器，并按 TTBR1 手动遍历页表，定位
 * 客户机页表遍历断在哪一级。用法: ./build/diag_fault build/Image build/board.dtb [max] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "arm64.h"
#include "arm64_internal.h"

static emu64 *E;

static unsigned long long prev_ttbr1, prev_sctlr;
/* 盯 bm_pte 页（0x41f72000..0x41f73000）的写入；__set_fixmap 入口参数 */
static uint64_t bm_base = 0x41f72000ull;
static uint64_t bm_prev[512];
static int bm_inited;
/* 盯表项槽位 0x41f70ff8（table@0x41f70000 entry 511）的值变化 */
static uint64_t w2_pa = 0x41f70ff8ull, w2_val = ~0ull, w2_prevpc;
/* 故障前最近指令环形缓冲（pc, insn） */
static uint64_t rb_pc[64], rb_x30[64];
static uint32_t rb_in[64];
static uint64_t va2pa(emu64 *e, uint64_t va);
static unsigned rb_n;
static void hook(void *user) {
    emu64 *e = user;
    if (w2_pa + 8 <= e->memsz) {
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[w2_pa + i] << (8 * i);
        if (v != w2_val) {
            fprintf(stderr, "[desc] %llx = %llx -> %llx (writer pc=%llx, next pc=%llx)\n",
                    (unsigned long long)w2_pa, (unsigned long long)w2_val,
                    (unsigned long long)v, (unsigned long long)w2_prevpc,
                    (unsigned long long)e->pc);
            w2_val = v;
        }
        w2_prevpc = e->pc;
    }
    if (e->pc == 0xffff80000803a360ull)
        fprintf(stderr, "[set_fixmap] x0=%llx x1=%llx x2=%llx x3=%llx\n",
                (unsigned long long)emu64_reg(e, 0), (unsigned long long)emu64_reg(e, 1),
                (unsigned long long)emu64_reg(e, 2), (unsigned long long)emu64_reg(e, 3));
    /* MMU 开启后的 set_pte 写入点：倾倒 phys|prot 与调用者 */
    if (e->pc == 0xffff80000803a3a8ull || e->pc == 0xffff80000803a3acull)
        fprintf(stderr, "[setpte] pc=%llx x1(phys)=%llx x2(prot)=%llx x4(idx)=%llx lr=%llx\n",
                (unsigned long long)e->pc,
                (unsigned long long)emu64_reg(e, 1), (unsigned long long)emu64_reg(e, 2),
                (unsigned long long)emu64_reg(e, 4), (unsigned long long)emu64_reg(e, 30));
    /* 监视 PUD 表项 41f71f68：old_pud 与重读 *pudp 的载体 */
    {
        uint64_t pa = 0x41f71f68ull;
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
        static uint64_t pud_prev = ~0ull;
        if (v != pud_prev) {
            fprintf(stderr, "[pud-entry] 41f71f68 = %llx -> %llx (pc=%llx)\n",
                    (unsigned long long)pud_prev, (unsigned long long)v,
                    (unsigned long long)e->pc);
            pud_prev = v;
        }
    }
    /* alloc_init_pud 内 old_pud 与重读 *pudp 的两次 load */
    if (e->pc == 0xffff80000803ac0cull || e->pc == 0xffff80000803ac20ull)
        fprintf(stderr, "[pud-ld] pc=%llx x6(pudp VA)=%llx x25/x1=%llx\n",
                (unsigned long long)e->pc, (unsigned long long)emu64_reg(e, 6),
                (unsigned long long)emu64_reg(e, 1));
    /* 重读 load 的返回值（0xac20 的下一条指令处 x1） */
    if (e->pc == 0xffff80000803ac24ull)
        fprintf(stderr, "[pud-ld-result] x1=%llx\n", (unsigned long long)emu64_reg(e, 1));
    /* BUG 守卫块：0xb108 ldr x0,[x26]; 0xb10c ldr x1,[sp,0xb0]; 0xb110 cmp */
    if (e->pc == 0xffff80000803b108ull || e->pc == 0xffff80000803b110ull) {
        uint64_t sp = emu64_reg(e, 31);
        uint64_t old = 0;
        /* 经 mem 直接读 sp+0xb0（PA 侧需走翻译，这里 dump 原始值由后续分析） */
        fprintf(stderr, "[bugguard] pc=%llx x26=%llx x0=%llx x1=%llx sp=%llx\n",
                (unsigned long long)e->pc, (unsigned long long)emu64_reg(e, 26),
                (unsigned long long)emu64_reg(e, 0), (unsigned long long)emu64_reg(e, 1),
                (unsigned long long)sp);
    }
    /* VA→PA pc 滑移检测（全局标志版）：曾见 VA 后首个 PA 即停 */
    {
        static int seen_va, slid;
        if (!slid && e->pc >= 0xffff800008000000ull && e->pc < 0xffffc00000000000ull)
            seen_va = 1;
        if (seen_va && !slid && e->pc >= 0x40000000ull && e->pc < 0x50000000ull) {
            slid = 1;
            fprintf(stderr, "[slide] VA->PA first pc=%llx lr=%llx vbar=%llx elr1=%llx\n",
                    (unsigned long long)e->pc, (unsigned long long)emu64_reg(e, 30),
                    (unsigned long long)e->vbar_el1, (unsigned long long)e->elr_el[1]);
        }
    }
    /* clock_was_set per-cpu 指针观测：tpidr_el1 是否污染 x1/x0 */
    if (e->pc == 0xffff800008163ce4ull || e->pc == 0xffff800008163cf0ull)
        fprintf(stderr, "[cws] pc=%llx x1(percpu base)=%llx x0=%llx tpidr=%llx\n",
                (unsigned long long)e->pc, (unsigned long long)emu64_reg(e, 1),
                (unsigned long long)emu64_reg(e, 0),
                (unsigned long long)emu64_reg(e, 4));
    /* put_dec_full8 入口观测：x1=val 应 < 10^8，抓第一个越契约值 */
    if (e->pc == 0xffff800008cad4c0ull || e->pc == 0x40cad4c0ull) {
        static int n_f8;
        uint64_t v = emu64_reg(e, 1);
        if (n_f8 < 8 && (v >= 100000000ull || n_f8 >= 4))
            fprintf(stderr, "[pdf8] n=%d val=%llx buf=%llx\n", n_f8,
                    (unsigned long long)v, (unsigned long long)emu64_reg(e, 0));
        n_f8++;
    }
    /* put_dec 入口观测：x0=buf，x1=被打印的 64 位值 */
    if (e->pc == 0xffff800008cad540ull || e->pc == 0x40cad540ull) {
        static int n_pd;
        if (n_pd++ < 5)
            fprintf(stderr, "[put_dec] buf=%llx val=%llx lr=%llx n=%d\n",
                    (unsigned long long)emu64_reg(e, 0), (unsigned long long)emu64_reg(e, 1),
                    (unsigned long long)emu64_reg(e, 30), n_pd);
    }
    /* put_dec_full8 十进制转换算链逐点观测（r11）：umull→mul→msub→ldrh */
    {
        static const struct { uint64_t va, pa; const char *tag; } pd8[] = {
            { 0xffff800008cad4d8ull, 0x40cad4d8ull, "umull"  },
            { 0xffff800008cad4f8ull, 0x40cad4f8ull, "mul64"  },
            { 0xffff800008cad4fcull, 0x40cad4fcull, "msub1"  },
            { 0xffff800008cad504ull, 0x40cad504ull, "ldrh1"  },
            { 0xffff800008cad508ull, 0x40cad508ull, "mul32"  },
            { 0xffff800008cad510ull, 0x40cad510ull, "msub2"  },
            { 0xffff800008cad518ull, 0x40cad518ull, "ldrh2"  },
        };
        for (size_t i = 0; i < sizeof(pd8) / sizeof(pd8[0]); i++) {
            static int ns[sizeof(pd8) / sizeof(pd8[0])];
            if (e->pc == pd8[i].va || e->pc == pd8[i].pa) {
                if (ns[i]++ < 2)
                    fprintf(stderr, "[pd8-%s] x1=%llx x2=%llx x5=%llx x6=%llx x7=%llx\n",
                            pd8[i].tag,
                            (unsigned long long)emu64_reg(e, 1),
                            (unsigned long long)emu64_reg(e, 2),
                            (unsigned long long)emu64_reg(e, 5),
                            (unsigned long long)emu64_reg(e, 6),
                            (unsigned long long)emu64_reg(e, 7));
            }
        }
    }
    /* fdt_check_header 入口：实测内核经 fixmap 读到的 DTB 头字节 */
    if (e->pc == 0xffff800008c90c70ull || e->pc == 0x40c90c70ull) {
        static int n_fch;
        if (n_fch++ < 3) {
            uint64_t dtv = emu64_reg(e, 0);
            uint64_t pa = va2pa((emu64 *)e, dtv) & 0x0000FFFFFFFFFFFFull;
            fprintf(stderr, "[fdt-chk] va=%llx pa=%llx magic=", (unsigned long long)dtv,
                    (unsigned long long)pa);
            if (pa && pa + 8 <= e->memsz)
                for (int i = 0; i < 8; i++) fprintf(stderr, "%02x", e->mem[pa + i]);
            fprintf(stderr, " totalsize=%08x\n", pa + 4 <= e->memsz
                    ? (unsigned)(e->mem[pa+4]<<24 | e->mem[pa+5]<<16 | e->mem[pa+6]<<8 | e->mem[pa+7])
                    : 0u);
        }
    }
    /* fdt_check_header 内部：magic 实际读到什么 + 走到哪个出口 */
    if (e->pc == 0xffff800008c90c9cull || e->pc == 0x40c90c9cull)
        fprintf(stderr, "[fdt-rev1] w3(version)=%llx\n",
                (unsigned long long)(emu64_reg(e, 3) & 0xFFFFFFFF));
    if (e->pc == 0xffff800008c90cbcull || e->pc == 0x40c90cbcull)
        fprintf(stderr, "[fdt-cmp] w2=%llx w0(lastcomp)=%llx nzcv=%x\n",
                (unsigned long long)(emu64_reg(e, 2) & 0xFFFFFFFF),
                (unsigned long long)(emu64_reg(e, 0) & 0xFFFFFFFF), e->nzcv);
    if (e->pc == 0xffff800008c90c8cull || e->pc == 0x40c90c8cull)
        fprintf(stderr, "[fdt-ldr] x1=%llx w2=%08x\n",
                (unsigned long long)emu64_reg(e, 1),
                (unsigned)(emu64_reg(e, 2) & 0xFFFFFFFFu));
    if (e->pc == 0xffff800008c90c98ull || e->pc == 0x40c90c98ull) {
        uint64_t pa = va2pa((emu64 *)e, emu64_reg(e, 1)) & 0x0000FFFFFFFFFFFFull;
        fprintf(stderr, "[fdt-ver] w4raw=%08x mem[0x14..0x1c]=%02x%02x%02x%02x %02x%02x%02x%02x pa=%llx\n",
                (unsigned)(emu64_reg(e, 4) & 0xFFFFFFFFu),
                pa && pa + 0x1c <= e->memsz ? e->mem[pa+0x14] : 0, pa ? e->mem[pa+0x15] : 0,
                pa ? e->mem[pa+0x16] : 0, pa ? e->mem[pa+0x17] : 0,
                pa ? e->mem[pa+0x18] : 0, pa ? e->mem[pa+0x19] : 0,
                pa ? e->mem[pa+0x1a] : 0, pa ? e->mem[pa+0x1b] : 0,
                (unsigned long long)pa);
    }
    if (e->pc == 0xffff800008c90d68ull || e->pc == 0x40c90d68ull)
        fprintf(stderr, "[fdt-ret] SUCCESS w0=0\n");
    if ((e->pc == 0xffff800008c90d90ull || e->pc == 0x40c90d90ull ||
         e->pc == 0xffff800008c90d98ull || e->pc == 0x40c90d98ull ||
         e->pc == 0xffff800008c90da0ull || e->pc == 0x40c90da0ull ||
         e->pc == 0xffff800008c90da8ull || e->pc == 0x40c90da8ull))
        fprintf(stderr, "[fdt-fail] pc=%llx\n", (unsigned long long)e->pc);
    /* __strstr 入口观测：kaslr_early 的 cmdline 指针演变 */
    if (e->pc == 0xffff800009667134ull || e->pc == 0x41667134ull)
        fprintf(stderr, "[strstr] x0(hay)=%llx x1(needle)=%llx lr=%llx\n",
                (unsigned long long)emu64_reg(e, 0), (unsigned long long)emu64_reg(e, 1),
                (unsigned long long)emu64_reg(e, 30));
    /* strlen 入口观测：抓毒值 x0 的直接调用者 */
    if (e->pc == 0xffff800008c8e9b0ull || e->pc == 0x40c8e9b0ull) {
        static int n_call;
        uint64_t x0 = emu64_reg(e, 0);
        if ((x0 >> 40) == 0xfdfdfdull || (x0 >> 32) == 0xfdfdfdull || (x0 & 0xFFFF000000000000ull) == 0) {
            if (n_call++ < 5)
                fprintf(stderr, "[strlen-call] x0=%llx lr=%llx pc=%llx\n",
                        (unsigned long long)x0, (unsigned long long)emu64_reg(e, 30),
                        (unsigned long long)e->pc);
        }
    }
    /* kaslr_init/cmdline_contains_nokaslr 现场：x22 装载链（PA/VA 双形式） */
    if (e->pc == 0x41667148ull || e->pc == 0x41667158ull ||
        e->pc == 0xffff800009667148ull || e->pc == 0xffff800009667158ull)
        fprintf(stderr, "[nokaslr] pc=%llx x22=%llx x0=%llx\n",
                (unsigned long long)e->pc, (unsigned long long)emu64_reg(e, 22),
                (unsigned long long)emu64_reg(e, 0));
    /* adrp 执行后、add 执行前：单独判定 adrp 结果 */
    if (e->pc == 0x41667144ull || e->pc == 0xffff800009667144ull)
        fprintf(stderr, "[nokaslr-after-adrp] x22=%llx\n",
                (unsigned long long)emu64_reg(e, 22));
    /* nokaslr 字符串常量区内容核对（PA 0x417d89fa，应为 "nokaslr\0"） */
    {
        static int n_str;
        if (n_str++ < 3) {
            uint64_t pa = 0x417d89faull;
            if (pa + 8 <= e->memsz)
                fprintf(stderr, "[nokaslr-str] %.7s (b7=%02x b0=%02x)\n",
                        (const char *)&e->mem[pa], e->mem[pa + 7], e->mem[pa]);
        }
    }
    /* fdt_path_offset 入口观测：hctosys 阶段为何进入 FDT 解析 */
    if (e->pc == 0xffff8000096684a0ull || e->pc == 0x416684a0ull) {
        static int n_fdt;
        if (n_fdt++ < 3)
            fprintf(stderr, "[fdt-po] fdt=%llx path=%llx lr=%llx\n",
                    (unsigned long long)emu64_reg(e, 0), (unsigned long long)emu64_reg(e, 1),
                    (unsigned long long)emu64_reg(e, 30));
    }
    /* strlen 毒值指针现场：倾倒 x0/调用者并沿 fp 链回溯（PA/VA 双形式） */
    if (e->pc == 0xffff800008c8ead4ull || e->pc == 0x40c8ead4ull) {
        uint64_t fp = emu64_reg(e, 29);
        fprintf(stderr, "[strlen-bad] x0=%llx lr=%llx sctlrM=%d ttbr1=%llx ttbr0=%llx\n",
                (unsigned long long)emu64_reg(e, 0), (unsigned long long)emu64_reg(e, 30),
                (int)(e->sctlr_el1 & 1), (unsigned long long)e->ttbr1_el1,
                (unsigned long long)e->ttbr0_el1);
        for (int k = 0; k < 8 && fp; k++) {
            uint64_t pa = fp - 0xffff800008000000ull + 0x40000000ull;
            uint64_t nfp = 0, lr = 0;
            if (pa + 16 > e->memsz) break;
            for (int i = 0; i < 8; i++) nfp |= (uint64_t)e->mem[pa + i] << (8 * i);
            for (int i = 0; i < 8; i++) lr |= (uint64_t)e->mem[pa + 8 + i] << (8 * i);
            fprintf(stderr, "[frame%d] fp=%llx lr=%llx\n", k,
                    (unsigned long long)fp, (unsigned long long)lr);
            fp = nfp;
        }
    }
    /* 核对运行中内核该 PC 处的真实指令字节（PA = VA-0xffff800008000000+0x40000000） */
    if (e->pc == 0xffff80000803ab48ull) {
        uint64_t pa = e->pc - 0xffff800008000000ull + 0x40000000ull;
        uint32_t w = 0;
        for (int i = 0; i < 4; i++) w |= (uint32_t)e->mem[pa + i] << (8 * i);
        fprintf(stderr, "[insn-bytes] pa=%llx w=%08x (expect 8b0102db)\n",
                (unsigned long long)pa, w);
    }
    /* pgd_addr_end 现场观测：add/and/csel 链 */
    if (e->pc == 0xffff80000803ab48ull || e->pc == 0xffff80000803ab4cull ||
        e->pc == 0xffff80000803ab58ull)
        fprintf(stderr, "[pe] pc=%llx x22(addr)=%llx x1=%llx x27=%llx x28=%llx x23=%llx x21=%llx nzcv=%x\n",
                (unsigned long long)e->pc,
                (unsigned long long)emu64_reg(e, 22), (unsigned long long)emu64_reg(e, 1),
                (unsigned long long)emu64_reg(e, 27), (unsigned long long)emu64_reg(e, 28),
                (unsigned long long)emu64_reg(e, 23), (unsigned long long)emu64_reg(e, 21),
                e->nzcv);
    /* __create_pgd_mapping 入口参数：pgdir,phys,virt,size */
    if (e->pc == 0xffff80000803b204ull)
        fprintf(stderr, "[map-call] phys=%llx virt=%llx size=%llx alloc=%llx\n",
                (unsigned long long)emu64_reg(e, 1), (unsigned long long)emu64_reg(e, 2),
                (unsigned long long)emu64_reg(e, 3), (unsigned long long)emu64_reg(e, 5));
    /* 陷阱时刻：沿 fp 链回溯调用者（内核栈 VA→PA 用 legacy 公式） */
    if (e->pc == 0xffff80000803b124ull) {
        uint64_t fp = emu64_reg(e, 29);
        for (int k = 0; k < 6 && fp; k++) {
            uint64_t pa = fp - 0xffff800008000000ull + 0x40000000ull;
            uint64_t nfp = 0, lr = 0;
            if (pa + 16 > e->memsz) break;
            for (int i = 0; i < 8; i++) nfp |= (uint64_t)e->mem[pa + i] << (8 * i);
            for (int i = 0; i < 8; i++) lr |= (uint64_t)e->mem[pa + 8 + i] << (8 * i);
            fprintf(stderr, "[frame%d] fp=%llx lr=%llx\n", k,
                    (unsigned long long)fp, (unsigned long long)lr);
            fp = nfp;
        }
    }
    /* p4d_none 分支的 BUG_ON(!pgtable_alloc) 现场 */
    if (e->pc == 0xffff80000803ae9cull || e->pc == 0xffff80000803aea0ull) {
        uint64_t sp = emu64_reg(e, 31);
        fprintf(stderr, "[alloc-ck] pc=%llx x0(alloc?)=%llx sp=%llx x21=%llx x22=%llx x23=%llx x24=%llx\n",
                (unsigned long long)e->pc, (unsigned long long)emu64_reg(e, 0),
                (unsigned long long)sp, (unsigned long long)emu64_reg(e, 21),
                (unsigned long long)emu64_reg(e, 22), (unsigned long long)emu64_reg(e, 23),
                (unsigned long long)emu64_reg(e, 24));
    }
    /* p4d_none 判定现场：0xab40 ldr x0,[x24]，0xab5c cbz x0 */
    if (e->pc == 0xffff80000803ab40ull || e->pc == 0xffff80000803ab5cull)
        fprintf(stderr, "[p4d-ck] pc=%llx x24=%llx x0(*p4dp)=%llx\n",
                (unsigned long long)e->pc, (unsigned long long)emu64_reg(e, 24),
                (unsigned long long)emu64_reg(e, 0));
    /* 监视 init_pg_dir[503] @4200bfb8 写入时序 */
    {
        uint64_t pa = 0x4200bfb8ull;
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
        static uint64_t prev = ~0ull;
        if (v != prev) {
            fprintf(stderr, "[pgd503] 4200bfb8 = %llx -> %llx (pc=%llx)\n",
                    (unsigned long long)prev, (unsigned long long)v,
                    (unsigned long long)e->pc);
            prev = v;
        }
    }
    if (!bm_inited) {
        memcpy(bm_prev, e->mem + bm_base, sizeof bm_prev);
        bm_inited = 1;
    } else if (memcmp(bm_prev, e->mem + bm_base, sizeof bm_prev) != 0) {
        for (int k = 0; k < 512; k++)
            if (((volatile uint64_t *)bm_prev)[k] != ((volatile uint64_t *)(e->mem + bm_base))[k]) {
                fprintf(stderr, "[bm_pte] [%d] @%llx = %llx (pc=%llx)\n", k,
                        (unsigned long long)(bm_base + k * 8),
                        (unsigned long long)((volatile uint64_t *)(e->mem + bm_base))[k],
                        (unsigned long long)e->pc);
                memcpy(bm_prev, e->mem + bm_base, sizeof bm_prev);
                break;
            }
    }
    /* pointer() 跳表分发链（vsprintf %p）：adr/ldrh/add-ext/br 实证 */
    if (e->pc == 0xffff800008cb2a2cull || e->pc == 0xffff800008cb2a30ull ||
        e->pc == 0xffff800008cb2a34ull || e->pc == 0xffff800008cb2a38ull)
        fprintf(stderr, "[jmptbl] pc=%llx x5=%llx x6=%llx\n",
                (unsigned long long)e->pc, (unsigned long long)emu64_reg(e, 5),
                (unsigned long long)emu64_reg(e, 6));
    rb_pc[rb_n] = e->pc;
    rb_x30[rb_n] = emu64_reg(e, 30);
    /* 观测取指翻译：turn_mmu_on 区间内，手动遍历比对（只能看是否走 ttbr0/ttbr1 一致） */
    if (e->pc >= 0x40cf03c0ull && e->pc < 0x40cf04a0ull) {
        fprintf(stderr, "[fetch] pc=%llx ttbr0=%llx ttbr1=%llx sctlrM=%d\n",
                (unsigned long long)e->pc, (unsigned long long)e->ttbr0_el1,
                (unsigned long long)e->ttbr1_el1, (int)(e->sctlr_el1 & 1));
    }
    rb_in[rb_n] = e->pc + 4 <= e->memsz
        ? (e->mem[e->pc] | (e->mem[e->pc+1]<<8) | (e->mem[e->pc+2]<<16) | ((uint32_t)e->mem[e->pc+3]<<24))
        : 0;
    rb_n = (rb_n + 1) % 64;
    if (e->ttbr1_el1 != prev_ttbr1) {
        printf("[ttbr1] = %llx @pc=%llx\n", (unsigned long long)e->ttbr1_el1,
               (unsigned long long)e->pc);
        prev_ttbr1 = e->ttbr1_el1;
    }
    if ((e->sctlr_el1 ^ prev_sctlr) & 1) {
        printf("[sctlr.M] = %d @pc=%llx sctlr=%llx\n",
               (int)(e->sctlr_el1 & 1), (unsigned long long)e->pc,
               (unsigned long long)e->sctlr_el1);
        prev_sctlr = e->sctlr_el1;
    }
}

/* 手动 4 级页表遍历，带逐级打印 */
static void walk(emu64 *e, uint64_t va) {
    uint64_t root = (va >> 48) ? e->ttbr1_el1 : e->ttbr0_el1;
    root &= 0xFFFFFFFFF000ull;
    printf("walk va=%llx ttbr1=%llx ttbr0=%llx root=%llx\n",
           (unsigned long long)va, (unsigned long long)e->ttbr1_el1,
           (unsigned long long)e->ttbr0_el1, (unsigned long long)root);
    if (!root) { printf("  root=0\n"); return; }
    static const int shifts[4] = {39, 30, 21, 12};
    uint64_t table = root;
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t off = table + ((va >> shifts[lvl]) & 0x1FF) * 8;
        if (off + 8 > e->memsz) { printf("  lvl%d PA=%llx OOM\n", lvl, (unsigned long long)off); return; }
        uint64_t desc = 0;
        for (int i = 0; i < 8; i++) desc |= (uint64_t)e->mem[off + i] << (8 * i);
        printf("  lvl%d pd[%d] @%llx = %llx (%s)\n", lvl, (int)((va >> shifts[lvl]) & 0x1FF),
               (unsigned long long)off, (unsigned long long)desc,
               !(desc & 1) ? "INVALID" : (lvl == 3 || !(desc & 2)) ? "LEAF" : "TABLE");
        if (!(desc & 1)) return;
        if (lvl == 3 || !(desc & 2)) {
            int bb = (lvl == 0) ? 12 : shifts[lvl]; /* lvl0 页(4K)，lvl>=1 块/页按本级位宽 */
            printf("  -> PA=%llx\n", (unsigned long long)((desc & (~0ull << bb) & 0x0000FFFFFFFFFFFFFull) | (va & ((1ull << bb) - 1))));
            return;
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
}

/* 静默 VA→PA（复用页表遍历逻辑，返回 0 表示失败） */
static uint64_t va2pa(emu64 *e, uint64_t va) {
    uint64_t root = (va >> 48) ? e->ttbr1_el1 : e->ttbr0_el1;
    root &= 0xFFFFFFFFF000ull;
    if (!root) return 0;
    static const int shifts[4] = {39, 30, 21, 12};
    uint64_t table = root;
    for (int lvl = 0; lvl < 4; lvl++) {
        uint64_t off = table + ((va >> shifts[lvl]) & 0x1FF) * 8;
        if (off + 8 > e->memsz) return 0;
        uint64_t desc = 0;
        for (int i = 0; i < 8; i++) desc |= (uint64_t)e->mem[off + i] << (8 * i);
        if (!(desc & 1)) return 0;
        if (lvl == 3 || !(desc & 2)) {
            int bb = (lvl == 0) ? 12 : shifts[lvl];
            return (desc & (~0ull << bb) & 0x0000FFFFFFFFFFFFFull) | (va & ((1ull << bb) - 1));
        }
        table = desc & 0x0000FFFFFFFFF000ull;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s Image dtb [max]\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("image"); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *img = malloc(sz); if (fread(img, 1, sz, f) != (size_t)sz) perror("read"); fclose(f);
    f = fopen(argv[2], "rb");
    if (!f) { perror("dtb"); return 1; }
    fseek(f, 0, SEEK_END); long dsz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *dtb = malloc(dsz); if (fread(dtb, 1, dsz, f) != (size_t)dsz) perror("read"); fclose(f);

    uint64_t max = argc > 3 ? strtoull(argv[3], NULL, 0) : 2000ULL * 1000 * 1000;
    E = emu64_new((1ULL << 30) + (64ULL << 20));
    uint64_t entry = 0;
    if (armemu_boot_setup(E, img, sz, dtb, dsz, &entry) != 0) {
        fprintf(stderr, "boot_setup failed\n"); return 1;
    }
    printf("entry=0x%llx max=%llu\n", (unsigned long long)entry, (unsigned long long)max);
    emu64_set_step_hook(E, hook, E);
    int rc = emu64_run(E, entry, max);
    printf("rc=%d pc=%llx err=%d fault_addr=%llx\n", rc, (unsigned long long)emu64_pc(E),
           emu64_last_error(E), (unsigned long long)E->fault_addr);
    /* 故障 pc 处的真实指令字节：经 mmu_walk 翻译（区别于 ring 的 raw 下标读） */
    {
        uint64_t fpc = emu64_pc(E);
        for (int k = -4; k <= 8; k += 4) {
            uint64_t va = fpc + k, pa = va2pa(E, va) & 0x0000FFFFFFFFFFFFull;
            uint32_t w = 0;
            if (pa && pa + 4 <= E->memsz)
                w = E->mem[pa] | (E->mem[pa+1]<<8) | (E->mem[pa+2]<<16) | ((uint32_t)E->mem[pa+3]<<24);
            printf("insn@%llx(pa=%llx) = %08x\n", (unsigned long long)va,
                   (unsigned long long)pa, w);
        }
    }
    printf("sctlr_el1=%llx tcr_el1=%llx\n",
           (unsigned long long)E->sctlr_el1, (unsigned long long)E->tcr_el1);
    for (int i = 0; i < 31; i += 4) {
        printf("x%d=%llx", i, (unsigned long long)emu64_reg(E, i));
        for (int j = 1; j < 4 && i + j < 31; j++)
            printf(" x%d=%llx", i + j, (unsigned long long)emu64_reg(E, i + j));
        printf("\n");
    }
    /* 故障前最近 64 条指令 */
    printf("---- last insns ----\n");
    for (unsigned k = 0; k < 64; k++) {
        unsigned idx = (rb_n + k) % 64;
        if (!rb_pc[idx]) continue;
        printf("pc=%llx insn=%08x x30=%llx\n", (unsigned long long)rb_pc[idx], rb_in[idx],
               (unsigned long long)rb_x30[idx]);
    }
    /* 对故障 VA 与当前 PC 各跑一次手动遍历，另加 fixmap VA（x6） */
    walk(E, emu64_pc(E));
    walk(E, E->fault_addr);
    walk(E, emu64_reg(E, 6));
    /* dump 关键页：TTBR1 root / init_pg_dir PA / swapper_pg_dir PA */
    {
        uint64_t slots[] = {0x41f70ff8, 0x41f71ff8, 0x41f72ff8, 0x41f71f68, 0x41f721a0};
        for (unsigned c = 0; c < sizeof(slots) / sizeof(slots[0]); c++) {
            uint64_t v = 0;
            for (int i = 0; i < 8; i++) v |= (uint64_t)E->mem[slots[c] + i] << (8 * i);
            printf("mem @%llx = %llx\n", (unsigned long long)slots[c], (unsigned long long)v);
        }
    }
    uint64_t cand[] = {0x200b000, 0xa00b000, 0x1653000, 0x1f70000, 0x1f72000};
    for (unsigned c = 0; c < sizeof(cand) / sizeof(cand[0]); c++) {
        printf("mem @%llx:", (unsigned long long)cand[c]);
        for (int k = 0; k < 4; k++) {
            uint64_t pa = cand[c] + k * 8, v = 0;
            if (pa + 8 <= E->memsz)
                for (int i = 0; i < 8; i++) v |= (uint64_t)E->mem[pa + i] << (8 * i);
            printf(" [%d]=%llx", k, (unsigned long long)v);
        }
        printf("\n");
    }
    /* idmap_lvl2 表（ttbr0 root=0x41740000: root[0]->0x41741000, [1]->0x41742000） */
    printf("idmap lvl2 @41742000:");
    for (int k = 0; k < 12; k++) {
        uint64_t pa = 0x41742000 + k * 8, v = 0;
        for (int i = 0; i < 8; i++) v |= (uint64_t)E->mem[pa + i] << (8 * i);
        printf(" [%d]=%llx", k, (unsigned long long)v);
    }
    printf("\n");
    return 0;
}
