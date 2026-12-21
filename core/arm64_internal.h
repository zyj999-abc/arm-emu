/* arm64_internal.h — 内核私有结构定义（供 device model 复用，非对外 ABI） */
#ifndef ARM_EMU_ARM64_INTERNAL_H
#define ARM_EMU_ARM64_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "arm64.h"

#define ARMEMU_MAX_MMIO 16

/* 波36：MMU 翻译缓存（TLB）。定义在 arm64.c，此处仅前置声明。 */
struct armemu_tlb;

/* 诊断开关：ARMEMU_DIAG 非空时恢复全部取证/限容探针的 stderr 输出。
 * 默认静默，避免污染正常 boot 的串口/日志；环境变量只读取一次并缓存。
 * 用法：ARMEMU_DIAG=1 ./build/armemu boot ... */
static inline int armemu_diag_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("ARMEMU_DIAG") ? 1 : 0;
    return on;
}

/* 波25 限容写点探针：ARMEMU_WATCH_VA（十六进制）命中的每次 guest 写打印
 * pc/值/字节数，用于定位被污染的内核元数据写入者。 */
static inline unsigned long long armemu_watch_va(void) {
    static unsigned long long va = 0;
    static int init = 0;
    if (!init) {
        const char *s = getenv("ARMEMU_WATCH_VA");
        if (s) va = strtoull(s, NULL, 16);
        init = 1;
    }
    return va;
}

/* 波28 诊断/单测钩子：预置「刚发生失败的 boringssl_self_test32 execve」状态，
 * 用于验证 exit_group(127)→0 规避（仅 test_core/诊断工具使用）。 */
void armemu_selftest_prime_bad_exec(uint64_t cyc);

/* ---------- 波32：mem_write 区间 watchpoint（元数据污染写入者抓捕） ----------
 * 环境变量（进程内只读一次并缓存；armemu_watch_reset() 供单测重配）：
 *   ARMEMU_WATCH_LO / ARMEMU_WATCH_HI   命中地址区间（含端点，VA 或 PA）；
 *                      LO2..LO4/HI2..HI4 可选第 2..4 段
 *   ARMEMU_WATCH_KIND=va|pa|both        匹配域，默认 both
 *   ARMEMU_WATCH_MASK                   掩码模式：(addr & mask)==(lo & mask)
 *   ARMEMU_WATCH_ANOM=ptr               仅记录「8 字节非规范指针值」的写
 *                                      （val!=0 且 bits63:39 非全 1）
 *   ARMEMU_WATCH_MIN                    异常过滤附加阈值（默认 0）
 *   ARMEMU_WATCH_STOP=1                 首次命中异常值/值匹配时置停止标志
 *   ARMEMU_WATCH_VAL / _VAL2 / _VAL_MASK 值匹配触发：写入值 & mask 等于
 *                                      VAL（或 VAL2）时同样置停止标志
 *   ARMEMU_WATCH_MAX / _PRINT / _OUT    环形容量 / 打印条数 / 二进制 dump
 *   ARMEMU_ABORT_NOTE=1                 内核态非规范 FAR 中止且落在
 *                                      kmem_cache_alloc[_bulk] 时，打印
 *                                      tpidr_el1 + *(s) 偏移 + cpu_slab VA
 *                                      + freelist 现值
 * 记录字段语义见结构体；pc/el/bytes 为执行写指令的第一现场。 */
struct armemu_watch_rec {
    uint64_t cyc, pc, va, pa, val;
    uint8_t el, bytes;
};
int armemu_watch_active(void);
uint32_t armemu_watch_count(void);
const struct armemu_watch_rec *armemu_watch_at(uint32_t idx);
uint32_t armemu_watch_anomaly(uint64_t *cyc, uint64_t *pc, uint64_t *val);
void armemu_watch_dump(emu64 *e);
void armemu_watch_report_stop(emu64 *e);
void armemu_watch_reset(void);

typedef int (*armemu_mmio_rd_fn)(uint64_t offset, int bytes, uint64_t *val, void *user);
typedef int (*armemu_mmio_wr_fn)(uint64_t offset, int bytes, uint64_t val, void *user);

struct armemu_mmio_region_impl {
    uint64_t start, end;
    armemu_mmio_rd_fn rd;
    armemu_mmio_wr_fn wr;
    void *user;
};

struct emu64 {
    uint64_t x[32];
    uint64_t pc;
    uint64_t sp[4];
    uint8_t  el;                 /* 当前异常级 1..3 */
    uint32_t nzcv;
    uint64_t daif;               /* D A I F（bit3..0） */
    uint8_t *mem;
    size_t   memsz;
    int      mem_mmap;           /* 波9：mem 来自 mmap(NORESERVE) 时为 1 */
    int      last_err;
    uint64_t fault_addr;         /* 最近一次访存/取指越界的地址（诊断用） */
    int       halted;              /* semihosting SYS_EXIT 置位（与 pc==0 解耦） */
    uint64_t cycles;             /* 已执行步数（设备计时基准） */

    int irq_pending, fiq_pending;

    void (*step_hook)(void *user);       /* 每步回调（设备模型计时/中断源） */
    void *step_hook_user;

    /* r50 D13：当前访存是否来自 LDTR/STTR（unprivileged load/store）。
     * 为 1 时按 EL0 翻译域（TTBR0）与 EL0 AP 权限检查——即使执行在 EL1。
     * 内核 copy_from/to_user 与信号 sigframe 落盘依赖此语义。 */
    int unpriv_access;

    /* 访存观测 hook（r18 诊断用，未设置零开销）：va=翻译前 VA，pa=翻译后 PA，
     * walked=1 表示 mmu_walk 成功、0 表示走了 legacy 回落（探针据此分辨翻译路径） */
    void (*mem_hook)(void *user, uint64_t va, uint64_t pa, int bytes,
                     uint64_t val, int is_write, int walked);
    void *mem_hook_user;

    struct sysreg {
        const char *name;
        uint32_t mrs_pat;
        uint32_t msr_pat;
        uint64_t *storage;
    } sysregs[256];
    int nsysregs;
    /* r24：debug 断点寄存器族（DBGBCR/DBGBVR/DBGWVR/DBGWCR 0..15，内核
     * hw-breakpoint reset 路径 write_wb_reg 清零全组，未注册即非法指令停机） */
    uint64_t dbgregs[80];

    uint64_t sctlr_el1, tcr_el1, ttbr0_el1, ttbr1_el1, mair_el1, vbar_el1;
    uint64_t vbar_el2;
    uint64_t cntfrq_el0, cntpct_el0, cntvct_el0;
    /* r26：SIMD/FP 寄存器文件 v0-v31（128 位/个）——内核 fpsimd_save/load_state
     * 的 LDP/STP q 形式与用户态 NEON 使用；fpcr/fpsr 走 sysreg 表 */
    uint8_t  fregs[32][16];
    /* r26：EL0 同步异常注入（用户页按需分页）——FAR/ESR_EL1 与“已注入”标记
     * （emu64_run 见 1 则从异常向量续跑而非停机）。L4A-02 起该标记泛化为
     * 「刚注入的同步异常，续跑时不得当作 fatal」。 */
    uint64_t far_el1, esr_el1;
    /* 波25：PAR_EL1——AT 地址翻译指令结果（F=bit0、FST=bits[6:1]，
     * PA=bits[47:12]）。内核 is_spurious_el1_translation_fault() 依赖
     * AT S1E1R+PAR 区分「伪故障」与真实 translation fault；缺失时
     * PAR 恒 0（F=0）把所有 EL1 translation fault 误判为伪故障 →
     * __do_kernel_fault WARN 后 return 重放指令 → 活锁。 */
    uint64_t par_el1;
    int      exc_injected;
    /* L4A-02：取指到的当前指令快照（非法指令注入 ISS 用） */
    uint32_t cur_insn;
    /* L4A-02：异步/调试异常 pending（设备模型或测试置位，指令边界采样路由 EL1） */
    int      serror_pending;
    uint32_t serror_iss;
    int      debug_kind;         /* 0=无；非 0=ARMEMU_DBG_* */
    uint32_t debug_iss;
    uint64_t cntp_ctl, cntp_cval, cntv_ctl, cntv_cval; /* architected timer（r20） */
    uint64_t cntkctl_el1;                              /* EL1 定时器控制（r20） */
    uint64_t sp_el0;
    /* r27：FP 状态控制寄存器——内核上下文切换进出用户态保存/恢复 */
    uint64_t fpcr, fpsr;
    uint64_t hcr_el2, sctlr_el2, vttbr_el2, cnthctl_el2;
    uint64_t elr_el[4], spsr_el[4];

    /* 只读标识/定时器寄存器（合理默认值，供内核早期探测） */
    uint64_t midr, mpidr, id_pfr0, id_isar0, id_mmfr0, ctr_el0;
    uint64_t rndr_state;         /* r50 ⑩：RNDR xorshift 状态 */
    uint64_t id_pfr1, id_isar1, id_isar2;
    /* ID 空间兜底：CRn=0/op1=0 的 (CRm,op2) 组合统一只读注册，值 0 = 无特性 */
    uint64_t id_space[64];
    uint64_t revidr_el1;
    /* cache 属性组（r16）：CLIDR/CCSIDR/CSSELR，__cpuinfo_store_cpu 读 CLIDR 卡点 */
    uint64_t clidr_el1, ccsidr_el1, csselr_el1;
    uint64_t cntvoff_el2, id_dfr0, pmcr_el0, pmbidr_el1, pmscr_el2;
    uint64_t mdcr_el2, id_mmfr1, lorc_el1, icc_sre_el2, ich_hcr_el2;
    uint64_t id_mmfr2;
    uint64_t hstr_el2, vpidr_el2, vmpidr_el2, cptr_el2;
    uint64_t cpacr_el1, mdscr_el1, pmuserenr_el0, amuserenr_el0, tpidr_el2;
    uint64_t disr_el1, apiakeylo_el1, apiakeyhi_el1;
    uint64_t dczid_el0;
    uint64_t tpidr_el1, tpidr_el0, tpidrro_el0, contextidr_el1;
    uint64_t osdlr_el1, oslar_el1;

    /* __bug_table 缓存（r16）：内核 Image 内嵌 bug_entry 表的镜像，
     * bug_off = 表项内 bug_addr 的文件偏移（= Image 内偏移，因装载即平铺），
     * bug_flags = BUGFLAG_* 位（bit0=WARN）。brk #0x800 命中时按语义分流 */
    uint32_t *bug_off;
    uint16_t *bug_flags;
    int       nbug;

    struct armemu_mmio_region_impl regions[ARMEMU_MAX_MMIO];
    int nregions;
    uint64_t mmio_end_max;   /* 波36：已注册 MMIO 的最大 end；addr>=它必为 RAM */

    armemu_output_fn out_cb;
    void *out_user;

    /* 波5：JIT 上下文（默认 NULL=关闭；见 arm64.h JIT 基础设施）。
     * 惰性分配，仅 emu64_set_jit()/ARMEMU_JIT 开启时创建。 */
    void *jit;

    /* 波6 块级 TCG：翻译块执行期与解释器共享的运行时字段。
     * 翻译代码直接读写这些槽位（偏移经 __builtin_offsetof 编入机器码），
     * 解释器不感知；均为宿主侧运行时簿记，非 guest 架构状态。 */
    uint32_t jit_chain_count;   /* 本次 jit_run_entry 调用已退役 guest 指令数（累加） */
    uint32_t jit_budget;        /* 链式预算：每经过一个出口 -1，归零回调度器采样中断 */
    int32_t  jit_last_exit;     /* 最后经过的出口号（全局 exits 下标），-1=无 */
    uint8_t  jit_fault;         /* 翻译块内访存/注入异常，需回解释器 */
    uint8_t  jit_smc;           /* 翻译块内 store 触发了 SMC 失效 */
    uint64_t jit_seq;       /* 失效序号：SMC/IC flush 自增，供 store helper 判定 */

    /* 波32：本地独占监视器（LDXR/LDXP → STXR/STXP）。ARM 语义：异常入口 /
     * ERET 清除；对被监视地址的存储清除；STXR/STXP 仅在监视有效且地址/
     * 尺寸匹配时成功。旧实现恒成功，与架构语义存在分歧（是否为本波动
     * freelist 污染根因未证实，见 L4B-STATUS §29）。 */
    uint64_t excl_addr;
    uint32_t excl_size;
    uint8_t  excl_valid;

    /* 波36：MMU 翻译缓存与页表页位图（惰性分配；见 arm64.c）。 */
    struct armemu_tlb *tlb;
    uint64_t *ptbm;          /* 页表页物理页位图（写命中 -> TLB 全失效） */
    uint32_t ptbm_words;

    /* 波36：翻译/访存统计。默认构建不累加（#ifdef ARMEMU_MMU_STATS），
     * 仅诊断二进制（tools/diag_w36_sample.c）打开，用于 Android 长跑归因。 */
    uint64_t n_walk;        /* mmu_walk_full 调用次数 */
    uint64_t n_fetch_walk;  /* 其中取指路径 */
    uint64_t n_data_walk;   /* 其中数据 load/store 路径 */
    uint64_t n_walk_mem;    /* 页表遍历读取的描述符字节组数 */
    uint64_t n_walk_fault;  /* 遍历失败次数 */
    uint64_t n_read;        /* mem_read 调用次数 */
    uint64_t n_write;       /* mem_write 调用次数 */
};

#endif
