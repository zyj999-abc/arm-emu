/* arm64.c — 从 0 自研 ARM64(AArch64) 解释执行内核 v0.1
 *
 * 设计原则：
 *  - 纯 C11、零依赖，便于被 Go(cgo) / Python(ctypes) 复用同一份实现；
 *  - 所有指令编码均以 clang(--target=aarch64-linux-gnu) 产物为基准对拍过；
 *  - 解码用「字段提取」而非巨型 switch，便于按 ISA 手册扩展。
 *
 * v0.1 覆盖：NOP / MOVZ|MOVK / ADD|SUB(imm&reg,含 flags) / AND|ORR|EOR(reg)
 *           MUL / UDIV|SDIV / B / BL / BR / RET / B.cond / CBZ|CBNZ
 *           LDR|STR(unsigned imm, byte/word/dword) / SVC(semihosting)
 *           MRS|MSR(系统寄存器子集) / ERET
 */
#include "arm64.h"
#include "arm64_internal.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>   /* 波5 JIT：mmap/mprotect 可执行代码缓冲区 */
#include <fenv.h>       /* 波7a：宿主 SSE 异常 → ARM FPSR 位映射 */
#include <math.h>        /* 波7a：nearbyint/rint/sqrt 等宿主 FP 语义 */

/* 波5 JIT-01：热路径小工具强制内联。-O1 下 static 函数默认不内联，
 * 每条 ADD/SUB 都会调用 do_shift、ADDS/SUBS 调用 set_flags、
 * B.cond 调用 cond_ok——这些调用边界是紧整数基准的主要固定开销。 */
#if defined(__GNUC__)
#define ARMEMU_INLINE __attribute__((always_inline)) static inline
#else
#define ARMEMU_INLINE static inline
#endif

/* ---------- 小工具 ---------- */
ARMEMU_INLINE uint32_t fld(uint32_t insn, int hi, int lo) {
    return (insn >> lo) & ((1u << (hi - lo + 1)) - 1u);
}
ARMEMU_INLINE int64_t sext(uint64_t v, int bits) {
    uint64_t m = 1ull << (bits - 1);
    return (int64_t)((v ^ m) - m);
}

/* 波7a 前置声明：标量 FP / 关键 NEON / CSEL 共享语义层。
 * 解释器在 step() 分派前接管；JIT 翻译时以 helper call 复用同一实现，
 * 保证「同编码两条路径、同一 oracle」。定义见文件后部语义层区块。 */
static int wave7a_exec(emu64 *e, uint32_t insn, uint64_t next);
static int wave7a_claim(uint32_t insn);

/* ================= 波5：JIT 基础设施（默认关闭） =================
 * 本波只落「可执行代码缓冲区 + 字节发射 API + 解释器切换点 + 运行期开关」，
 * 不含翻译器：armemu_jit_lookup() 恒返回 NULL，emu64_run 仍走解释器兜底。
 * 下一波块级 TCG 在 lookup 内查/填 TB 缓存并返回 host 入口；
 * SMC 策略与键设计见 docs/design/jit.md。 */
struct armemu_codebuf {
    uint8_t *base;
    size_t   size;       /* mmap 长度 */
    size_t   off;        /* 已发射偏移 */
    int      err;        /* 溢出/系统调用失败置 1，后续发射静默丢弃 */
    int      sealed;     /* 已 mprotect R|X */
};

int armemu_codebuf_init(armemu_codebuf **out, size_t size) {
    if (!out || size == 0) return -1;
    armemu_codebuf *cb = (armemu_codebuf *)calloc(1, sizeof(*cb));
    if (!cb) return -1;
    /* W^X 两步：先 RW 写入，seal 时才 mprotect R|X。 */
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { free(cb); return -1; }
    cb->base = (uint8_t *)p;
    cb->size = size;
    *out = cb;
    return 0;
}

void armemu_codebuf_free(armemu_codebuf *cb) {
    if (!cb) return;
    if (cb->base) munmap(cb->base, cb->size);
    free(cb);
}

uint8_t *armemu_codebuf_base(armemu_codebuf *cb) { return cb ? cb->base : NULL; }
size_t   armemu_codebuf_size(armemu_codebuf *cb) { return cb ? cb->size : 0; }
size_t   armemu_codebuf_offset(armemu_codebuf *cb) { return cb ? cb->off : 0; }
int      armemu_codebuf_ok(armemu_codebuf *cb) { return cb && !cb->err; }
int      armemu_codebuf_writable(armemu_codebuf *cb) { return cb && !cb->sealed && !cb->err; }

int armemu_codebuf_seal(armemu_codebuf *cb) {
    if (!cb || cb->err || cb->sealed) return cb ? 0 : -1;
    if (mprotect(cb->base, cb->size, PROT_READ | PROT_EXEC) != 0) {
        cb->err = 1;
        return -1;
    }
    __builtin___clear_cache((char *)cb->base, (char *)cb->base + cb->off);
    cb->sealed = 1;
    return 0;
}

static void emit_raw(armemu_codebuf *cb, const void *p, size_t n) {
    if (!cb || cb->sealed || cb->err) return;
    if (cb->off + n > cb->size) { cb->err = 1; return; }
    memcpy(cb->base + cb->off, p, n);
    cb->off += n;
}
void armemu_emit8(armemu_codebuf *cb, uint8_t b) { emit_raw(cb, &b, 1); }
void armemu_emit16(armemu_codebuf *cb, uint16_t v) { emit_raw(cb, &v, 2); }
void armemu_emit32(armemu_codebuf *cb, uint32_t v) { emit_raw(cb, &v, 4); }
void armemu_emit64(armemu_codebuf *cb, uint64_t v) { emit_raw(cb, &v, 8); }
void armemu_emit_bytes(armemu_codebuf *cb, const void *p, size_t n) { emit_raw(cb, p, n); }
int  armemu_emit_align(armemu_codebuf *cb, unsigned align) {
    if (!cb || align == 0 || (align & (align - 1))) return -1;
    size_t pad = (align - (cb->off & (align - 1))) & (align - 1);
    while (pad--) emit_raw(cb, "\x90", 1);   /* x86 NOP 填充；仅用于对齐 */
    return cb->err ? -1 : 0;
}

#if defined(__x86_64__)
void armemu_emit_x86_mov_eax_imm32(armemu_codebuf *cb, uint32_t imm) {
    armemu_emit8(cb, 0xB8);          /* mov eax, imm32 */
    armemu_emit32(cb, imm);
}
void armemu_emit_x86_ret(armemu_codebuf *cb) { armemu_emit8(cb, 0xC3); }
#endif

#define JIT_CODE_BYTES    (2u * 1024 * 1024)
#define JIT_TB_MAX        16384
#define JIT_CACHE_SIZE    65536
#define JIT_EXIT_MAX      32768
#define JIT_INSN_MAX      64
#define JIT_CHAIN_BUDGET  64

typedef struct {
    uint64_t pc;
    uint64_t key0, key1;   /* 波7d：翻译时的映射指纹（TTBR0/TTBR1^M），防映射切换后用旧块 */
    uint8_t *host;      /* 可执行入口；NULL=该 PC 仅支持解释器兜底 */
    int      n_insn;
    int      fallback;
} jit_tb;

typedef struct {
    uint8_t **slot;       /* 指向 RW 槽位（uint8_t*）的地址，供直链回填 */
    int dyn;              /* 波7d：动态目标出口（BR/BLR/RET）——同一桩的
                           * 运行期目标会变化，直链会跳错，禁止链接，交调度器 */
} jit_exit;

static uint64_t mmu_boot_translate(emu64 *e, uint64_t addr);
/* 波32：mem_write 区间 watchpoint 记录入口（实现在文件后部，配置 env 门控） */
static void armemu_watch_try(emu64 *e, uint64_t va, uint64_t pa,
                             int bytes, uint64_t val);
static int mmu_walk_leaf(emu64 *e, uint64_t va, uint64_t *pa_out, uint64_t *desc_out);
/* 波7d：带页表页收集的页表遍历（tbl[] 记录访问过的表页 PA）。 */
static int mmu_walk_core(emu64 *e, uint64_t va, uint64_t *pa_out,
                         uint64_t *desc_out, uint64_t *tbl, int *ntbl,
                         int maxtbl);
static int mem_read(emu64 *e, uint64_t addr, int bytes, uint64_t *out);
static int mem_write(emu64 *e, uint64_t addr, int bytes, uint64_t val);

/* ---- JIT 上下文（每 emu64 惰性创建；默认关闭）---- */
struct armemu_jit {
    int      enabled;         /* -1=跟随 env；0/1=显式覆盖 */
    uint64_t lookups, hits, translations, links, flushes;
    uint64_t wave7a_calls;     /* 波7a：已发射的 FP/NEON helper 调用数（覆盖统计） */
    struct armemu_codebuf *cb;   /* 波6：翻译块代码缓冲区（惰性分配） */
    uint8_t *ret_tramp;       /* cb 头部 C3 跳板：未链接出口回调度器 */
    uint8_t *dyn_target;      /* cb 头部 8 字节数据槽（保留） */
    int      rxmode, ready;
    size_t   ntbs, nexits;    /* 已用 TB / 出口数 */
    jit_tb  *tbs;             /* TB 数组（PC -> host/n_insn/fallback） */
    uint64_t *cache;          /* pc 直接映射缓存 -> tb 下标+1 */
    jit_exit *exits;          /* 全局出口表（含指针槽地址与 count 回填点） */
    uint8_t **slots;          /* 与 exits 等长的 RW 指针槽（直链目标） */
    int      dirty;           /* 波7d：映射/代码页写入待失效，调度器入口合并执行 */
    uint64_t *pbits;          /* 已翻译物理页位图（SMC 粒度） */
    size_t   pbits_words;
    uint64_t *ptbits;         /* 波7d：页表页位图（PTE 写入 -> 整体失效） */
    size_t   ptbits_words;
};

static struct armemu_jit *jit_of(const emu64 *e) {
    return e ? (struct armemu_jit *)e->jit : NULL;
}
static struct armemu_jit *jit_get(emu64 *e) {
    if (!e) return NULL;
    if (!e->jit) {
        struct armemu_jit *j = (struct armemu_jit *)calloc(1, sizeof(*j));
        if (!j) return NULL;
        j->enabled = -1;
        e->jit = j;
    }
    return jit_of(e);
}
static void jit_ctx_free(void *p) {
    struct armemu_jit *j = (struct armemu_jit *)p;
    if (!j) return;
    if (j->cb) armemu_codebuf_free(j->cb);
    free(j->tbs);
    free(j->cache);
    free(j->exits);
    free(j->slots);
    free(j->pbits);
    free(j->ptbits);
    free(j);
}

int armemu_jit_env_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *s = getenv("ARMEMU_JIT");
        on = (s && s[0] && strcmp(s, "0") != 0) ? 1 : 0;
    }
    return on;
}

/* 波7a：是否把标量 FP / NEON / CSEL 发射为 helper（默认开）。
 * ARMEMU_JIT_FP=0 用于性能对照「JIT on 但仅旧覆盖」——FP/NEON 在块内回退解释器。 */
int armemu_jit_fp_env_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *s = getenv("ARMEMU_JIT_FP");
        on = (s && s[0] && strcmp(s, "0") == 0) ? 0 : 1;
    }
    return on;
}

int emu64_set_jit(emu64 *e, int on) {
    struct armemu_jit *j = jit_get(e);
    if (!j) return -1;
    j->enabled = on ? 1 : 0;
    return 0;
}

int emu64_jit_enabled(const emu64 *e) {
    struct armemu_jit *j = jit_of(e);
    if (j && j->enabled >= 0) return j->enabled;
    return armemu_jit_env_enabled();
}

/* ================= 波6：模板式 x86_64 发射原语 =================
 * 仅 JIT 内部使用：绕过 armemu_codebuf 的 sealed 检查，由 JIT 自己用
 * mprotect 管理 RW/RX（armemu_codebuf_seal 仍供公共 API/单测使用）。 */
static void jraw8(struct armemu_codebuf *cb, uint8_t b) {
    if (cb->err) return;
    if (cb->off + 1 > cb->size) { cb->err = 1; return; }
    cb->base[cb->off++] = b;
}
static void jraw32(struct armemu_codebuf *cb, uint32_t v) {
    if (cb->err) return;
    if (cb->off + 4 > cb->size) { cb->err = 1; return; }
    memcpy(cb->base + cb->off, &v, 4);
    cb->off += 4;
}
static void jraw64(struct armemu_codebuf *cb, uint64_t v) {
    if (cb->err) return;
    if (cb->off + 8 > cb->size) { cb->err = 1; return; }
    memcpy(cb->base + cb->off, &v, 8);
    cb->off += 8;
}

#define JO_(f)   ((int)__builtin_offsetof(emu64, f))
#define JX_(r)   (JO_(x) + 8 * (r))
#define JEL_OFF  JO_(el)
#define JSP_OFF  JO_(sp)
#define JPC_OFF  JO_(pc)
#define JNZCV_OFF JO_(nzcv)
#define JCOUNT_OFF JO_(jit_chain_count)
#define JBUDGET_OFF JO_(jit_budget)
#define JEXIT_OFF  JO_(jit_last_exit)
#define JFAULT_OFF JO_(jit_fault)
#define JSMC_OFF   JO_(jit_smc)

typedef struct {
    emu64 *e;
    struct armemu_jit *j;
    struct armemu_codebuf *cb;
    int ended;
    int npend;
    uint32_t nret;         /* 本块本次出口实际退役指令数 */
    struct { uint8_t *patch; uint64_t target; uint32_t nret; } pend[8];
} jtx;

/* ---- 波7d：页表页位图辅助（PTE 写入检测，命中即整体失效） ---- */
static void jit_pt_mark(struct armemu_jit *j, uint64_t pa) {
    if (!j || !j->ptbits) return;
    uint64_t pg = pa >> 12;
    if ((pg >> 6) < j->ptbits_words)
        j->ptbits[pg >> 6] |= 1ull << (pg & 63);
}
static int jit_pt_test(const struct armemu_jit *j, uint64_t pa) {
    if (!j || !j->ptbits) return 0;
    uint64_t pg = pa >> 12;
    return (pg >> 6) < j->ptbits_words &&
           ((j->ptbits[pg >> 6] >> (pg & 63)) & 1);
}

/* 波7d：某 VA 当前是否落在「已翻译代码物理页」。用于 IC IVAU 这类按 VA
 * 的指令缓存维护——只有关联到已翻译代码页时才需要失效，数据/地址维护
 * （DC/AT/TLBI）不改变内存或页表，对本模型的翻译缓存无副作用。 */
static int jit_code_va_hit(emu64 *e, uint64_t va) {
    struct armemu_jit *j = jit_of(e);
    if (!j || !j->ready) return 0;
    uint64_t pa;
    if (mmu_walk_leaf(e, va, &pa, NULL) != 0) return 1;   /* 遍历失败保守失效 */
    if (pa + 4 > e->memsz) return 1;
    uint64_t pg = pa >> 12;
    return (pg >> 6) < j->pbits_words &&
           ((j->pbits[pg >> 6] >> (pg & 63)) & 1);
}

/* 波7d：MMU 感知的取指判定。
 * 返回 1 表示该 VA 当前可用「真指令字节」取指，pa_out=物理地址；
 * 返回 0 表示无法保守确认映射，调用方必须回退解释器逐条执行。
 *
 * - M=0：无页表，沿用 boot 恒等回落（与 step() 取指语义一致）；
 * - M=1：真实遍历客户机页表（TTBR0/TTBR1、EL 域由 mmu_walk_core 选择）。
 *   遍历成功只说明「此刻可取」，映射稳定性由两类事件保证：
 *   ① TTBR0/TTBR1/SCTLR/TCR 写、TLBI/IC/DC 维护 -> jit_flush；
 *   ② 对页表页的数据写（翻译时收集进 ptbits）-> jit_flush。
 *   此外 TB 缓存带映射指纹，切换后旧块不会命中。 */
static int jit_fetch_pa(emu64 *e, uint64_t va, uint64_t *pa_out) {
    struct armemu_jit *j = jit_of(e);
    uint64_t pa;
    if (!(e->sctlr_el1 & 1)) {
        /* M=0：无页表，沿用 boot 恒等/线性回落（与 step() 取指语义一致） */
        pa = mmu_boot_translate(e, va);
    } else {
        uint64_t tbl[8];
        int ntbl = 0;
        if (mmu_walk_core(e, va, &pa, NULL, tbl, &ntbl, 8) != 0) return 0;
        /* 记录本次遍历经过的表页：其后这些页被写即意味着 PTE 变更 */
        if (j && j->ready)
            for (int i = 0; i < ntbl; i++) jit_pt_mark(j, tbl[i]);
    }
    if (pa + 4 > e->memsz) return 0;
    *pa_out = pa;
    return 1;
}

/* 真正的 32 位上下文槽写入（如 jit_last_exit）：只落 4 字节，不动邻接字段。 */
static void je_mov_ctx_imm32(struct armemu_codebuf *cb, int disp, uint32_t imm) {
    jraw8(cb, 0xC7); jraw8(cb, 0x83); jraw32(cb, (uint32_t)disp); jraw32(cb, imm);
}
/* 64 位上下文槽（guest PC / x 寄存器）立即数写：必须落满 8 字节，否则
 * 高 4 字节保留旧值（MOVZ 语义被破坏）。imm32 非负时用 REX.W C7 符号
 * 扩展；更大值走 movabs+store。 */
static void je_movabs(struct armemu_codebuf *cb, int r, uint64_t v);
static void je_st_ctx(struct armemu_codebuf *cb, int r, int disp);
static void je_store_ctx_u64(struct armemu_codebuf *cb, int disp, uint64_t v) {
    if (v <= 0x7FFFFFFFull) {
        jraw8(cb, 0x48); jraw8(cb, 0xC7); jraw8(cb, 0x83);
        jraw32(cb, (uint32_t)disp); jraw32(cb, (uint32_t)v);
    } else {
        je_movabs(cb, 0, v);
        je_st_ctx(cb, 0, disp);
    }
}
static void je_ld_ctx(struct armemu_codebuf *cb, int r, int disp) {
    jraw8(cb, (uint8_t)(0x48 | (r >= 8 ? 4 : 0))); jraw8(cb, 0x8B);
    jraw8(cb, (uint8_t)(0x83 | ((r & 7) << 3))); jraw32(cb, (uint32_t)disp);
}
static void je_ld_ctx32(struct armemu_codebuf *cb, int r, int disp) {
    if (r >= 8) jraw8(cb, 0x44);                     /* REX.R：仅高位寄存器需要 */
    jraw8(cb, 0x8B);
    jraw8(cb, (uint8_t)(0x83 | ((r & 7) << 3))); jraw32(cb, (uint32_t)disp);
}
static void je_st_ctx(struct armemu_codebuf *cb, int r, int disp) {
    jraw8(cb, (uint8_t)(0x48 | (r >= 8 ? 4 : 0))); jraw8(cb, 0x89);
    jraw8(cb, (uint8_t)(0x83 | ((r & 7) << 3))); jraw32(cb, (uint32_t)disp);
}
static void je_movabs(struct armemu_codebuf *cb, int r, uint64_t v) {
    jraw8(cb, (uint8_t)(0x48 | (r >= 8 ? 1 : 0)));
    jraw8(cb, (uint8_t)(0xB8 | (r & 7)));
    jraw64(cb, v);
}
static void je_call_abs(struct armemu_codebuf *cb, const void *fn) {
    /* 块入口 rsp≡8（经 call 进入）；压 8 使 call 前 rsp≡0，
     * 从而 helper/回调入口满足 SysV rsp≡8 的 ABI 对齐要求。 */
    jraw8(cb, 0x48); jraw8(cb, 0x83); jraw8(cb, 0xEC); jraw8(cb, 0x08); /* sub rsp,8 */
    je_movabs(cb, 10, (uint64_t)(uintptr_t)fn);   /* r10 */
    jraw8(cb, 0x41); jraw8(cb, 0xFF); jraw8(cb, 0xD2); /* call r10 */
    jraw8(cb, 0x48); jraw8(cb, 0x83); jraw8(cb, 0xC4); jraw8(cb, 0x08); /* add rsp,8 */
}
/* guest PC / x 寄存器：完整 64 位写（见 je_store_ctx_u64 说明）。 */
static void je_store_ctx_imm(struct armemu_codebuf *cb, int disp, uint64_t v) {
    je_store_ctx_u64(cb, disp, v);
}
static void je_store_reg_imm(struct armemu_codebuf *cb, int r, uint64_t v) {
    if (r == 31) return;
    je_store_ctx_imm(cb, JX_(r), v);
}
/* SP 装载/写回：ctx->sp[el]。索引用 edx，避免破坏待读写的 rax。 */
static void je_ld_sp(struct armemu_codebuf *cb, int dst) {
    jraw8(cb, 0x0F); jraw8(cb, 0xB6); jraw8(cb, 0x93); jraw32(cb, (uint32_t)JEL_OFF);
    jraw8(cb, 0xC1); jraw8(cb, 0xE2); jraw8(cb, 0x03);          /* shl edx,3 */
    jraw8(cb, (uint8_t)(0x48 | (dst >= 8 ? 4 : 0))); jraw8(cb, 0x8B);
    jraw8(cb, (uint8_t)(0x84 | ((dst & 7) << 3))); jraw8(cb, 0x13);
    jraw32(cb, (uint32_t)JSP_OFF);
}
static void je_st_sp(struct armemu_codebuf *cb, int src) {
    jraw8(cb, 0x0F); jraw8(cb, 0xB6); jraw8(cb, 0x93); jraw32(cb, (uint32_t)JEL_OFF);
    jraw8(cb, 0xC1); jraw8(cb, 0xE2); jraw8(cb, 0x03);
    jraw8(cb, (uint8_t)(0x48 | (src >= 8 ? 4 : 0))); jraw8(cb, 0x89);
    jraw8(cb, (uint8_t)(0x84 | ((src & 7) << 3))); jraw8(cb, 0x13);
    jraw32(cb, (uint32_t)JSP_OFF);
}

/* ---- 标志打包：NZCV nibble（N=8,Z=4,C=2,V=1），与解释器 set_flags 同构 ----
 * 用 PUSHFQ/POP 一次抓取宿主 EFL：CF=bit0、ZF=bit6、SF=bit7、OF=bit11。
 * 注意 N 必须取符号位（SF），不能用 SETNE（非零≠负）。 */
static void je_flags_addsub(jtx *t, int is_sub) {
    struct armemu_codebuf *cb = t->cb;
    jraw8(cb, 0x9C); jraw8(cb, 0x58);                                   /* pushfq; pop rax */
    jraw8(cb, 0x89); jraw8(cb, 0xC1);                                   /* mov ecx,eax */
    jraw8(cb, 0xC1); jraw8(cb, 0xE9); jraw8(cb, 0x06);                  /* shr ecx,6 */
    jraw8(cb, 0x83); jraw8(cb, 0xE1); jraw8(cb, 0x01);                  /* and ecx,1 → Z */
    jraw8(cb, 0xC1); jraw8(cb, 0xE1); jraw8(cb, 0x02);                  /* shl ecx,2 → Z<<2 */
    jraw8(cb, 0x89); jraw8(cb, 0xC2);                                   /* mov edx,eax */
    jraw8(cb, 0xC1); jraw8(cb, 0xEA); jraw8(cb, 0x0B);                  /* shr edx,11 */
    jraw8(cb, 0x83); jraw8(cb, 0xE2); jraw8(cb, 0x01);                  /* and edx,1 → V */
    jraw8(cb, 0x09); jraw8(cb, 0xD1);                                   /* or ecx,edx */
    jraw8(cb, 0x89); jraw8(cb, 0xC2);                                   /* mov edx,eax */
    jraw8(cb, 0xC1); jraw8(cb, 0xEA); jraw8(cb, 0x07);                  /* shr edx,7 */
    jraw8(cb, 0x83); jraw8(cb, 0xE2); jraw8(cb, 0x01);                  /* and edx,1 → N */
    jraw8(cb, 0xC1); jraw8(cb, 0xE2); jraw8(cb, 0x03);                  /* shl edx,3 → N<<3 */
    jraw8(cb, 0x09); jraw8(cb, 0xD1);                                   /* or ecx,edx */
    jraw8(cb, 0x89); jraw8(cb, 0xC2);                                   /* mov edx,eax */
    jraw8(cb, 0x83); jraw8(cb, 0xE2); jraw8(cb, 0x01);                  /* and edx,1 → CF（借位） */
    if (is_sub) { jraw8(cb, 0x83); jraw8(cb, 0xF2); jraw8(cb, 0x01); }  /* SUB：C=!借位 */
    jraw8(cb, 0xC1); jraw8(cb, 0xE2); jraw8(cb, 0x01);                  /* shl edx,1 → C<<1 */
    jraw8(cb, 0x09); jraw8(cb, 0xD1);                                   /* or ecx,edx */
    jraw8(cb, 0x0F); jraw8(cb, 0xB6); jraw8(cb, 0x93); jraw32(cb, (uint32_t)JNZCV_OFF);
    jraw8(cb, 0x83); jraw8(cb, 0xE2); jraw8(cb, 0xF0);                  /* and edx,0xF0 */
    jraw8(cb, 0x09); jraw8(cb, 0xCA);                                   /* or edx,ecx */
    jraw8(cb, 0x88); jraw8(cb, 0x93); jraw32(cb, (uint32_t)JNZCV_OFF);  /* mov [nzcv],dl */
}
static void je_flags_logic(jtx *t) {                    /* ANDS：C=V=0，N=SF，Z=ZF */
    struct armemu_codebuf *cb = t->cb;
    jraw8(cb, 0x9C); jraw8(cb, 0x58);                                   /* pushfq; pop rax */
    jraw8(cb, 0x89); jraw8(cb, 0xC1);                                   /* mov ecx,eax */
    jraw8(cb, 0xC1); jraw8(cb, 0xE9); jraw8(cb, 0x07);                  /* shr ecx,7 */
    jraw8(cb, 0x83); jraw8(cb, 0xE1); jraw8(cb, 0x01);                  /* and ecx,1 → N */
    jraw8(cb, 0xC1); jraw8(cb, 0xE1); jraw8(cb, 0x03);                  /* shl ecx,3 → N<<3 */
    jraw8(cb, 0x89); jraw8(cb, 0xC2);                                   /* mov edx,eax */
    jraw8(cb, 0xC1); jraw8(cb, 0xEA); jraw8(cb, 0x06);                  /* shr edx,6 */
    jraw8(cb, 0x83); jraw8(cb, 0xE2); jraw8(cb, 0x01);                  /* and edx,1 → Z */
    jraw8(cb, 0xC1); jraw8(cb, 0xE2); jraw8(cb, 0x02);                  /* shl edx,2 → Z<<2 */
    jraw8(cb, 0x09); jraw8(cb, 0xD1);                                   /* or ecx,edx */
    jraw8(cb, 0x0F); jraw8(cb, 0xB6); jraw8(cb, 0x93); jraw32(cb, (uint32_t)JNZCV_OFF);
    jraw8(cb, 0x83); jraw8(cb, 0xE2); jraw8(cb, 0xF0);                  /* and edx,0xF0 */
    jraw8(cb, 0x09); jraw8(cb, 0xCA);                                   /* or edx,ecx */
    jraw8(cb, 0x88); jraw8(cb, 0x93); jraw32(cb, (uint32_t)JNZCV_OFF);  /* mov [nzcv],dl */
}

/* ---- 条件分支：返回 rel32 回填点；cond==14(AL) 恒跳、cond==15(NV) 恒不跳 ---- */
static uint8_t *je_cond_branch(jtx *t, uint32_t cond) {
    struct armemu_codebuf *cb = t->cb;
    if (cond == 15) return NULL;                       /* NV：按解释器语义恒不成立 */
    if (cond == 14) {                                  /* AL：无条件跳转 */
        jraw8(cb, 0xE9);
        uint8_t *p = cb->base + cb->off;
        jraw32(cb, 0);
        return p;
    }
    if (cond >= 8) {                                   /* 复合条件：eax=bool */
        /* nibble 位序：V=bit0, C=bit1, Z=bit2, N=bit3；用 bt+setcc 组布尔，
         * 仅使用 eax/ecx/edx 临时寄存器（rbx 保存 ctx，不可动）。 */
        jraw8(cb, 0x0F); jraw8(cb, 0xB6); jraw8(cb, 0x8B);
        jraw32(cb, (uint32_t)JNZCV_OFF);               /* movzx ecx,[nzcv] */
        switch (cond) {
        case 8:                                        /* HI：C && !Z */
            jraw8(cb, 0x0F); jraw8(cb, 0xBA); jraw8(cb, 0xE1); jraw8(cb, 0x01); /* bt ecx,1(C) */
            jraw8(cb, 0x0F); jraw8(cb, 0x92); jraw8(cb, 0xC0); /* setc al */
            jraw8(cb, 0x0F); jraw8(cb, 0xBA); jraw8(cb, 0xE1); jraw8(cb, 0x02); /* bt ecx,2(Z) */
            jraw8(cb, 0x0F); jraw8(cb, 0x93); jraw8(cb, 0xC2); /* setnc dl */
            jraw8(cb, 0x20); jraw8(cb, 0xD0);          /* and al,dl */
            break;
        case 9:                                        /* LS：!C || Z */
            jraw8(cb, 0x0F); jraw8(cb, 0xBA); jraw8(cb, 0xE1); jraw8(cb, 0x01); /* bt ecx,1(C) */
            jraw8(cb, 0x0F); jraw8(cb, 0x93); jraw8(cb, 0xC0); /* setnc al */
            jraw8(cb, 0x0F); jraw8(cb, 0xBA); jraw8(cb, 0xE1); jraw8(cb, 0x02); /* bt ecx,2(Z) */
            jraw8(cb, 0x0F); jraw8(cb, 0x92); jraw8(cb, 0xC2); /* setc dl */
            jraw8(cb, 0x08); jraw8(cb, 0xD0);          /* or al,dl */
            break;
        case 10:                                       /* GE：!(N ^ V) */
        case 11: {                                     /* LT：N ^ V */
            jraw8(cb, 0x0F); jraw8(cb, 0xBA); jraw8(cb, 0xE1); jraw8(cb, 0x03); /* bt ecx,3(N) */
            jraw8(cb, 0x0F); jraw8(cb, 0x92); jraw8(cb, 0xC0); /* setc al */
            jraw8(cb, 0x0F); jraw8(cb, 0xBA); jraw8(cb, 0xE1); jraw8(cb, 0x00); /* bt ecx,0(V) */
            jraw8(cb, 0x0F); jraw8(cb, 0x92); jraw8(cb, 0xC2); /* setc dl */
            jraw8(cb, 0x30); jraw8(cb, 0xD0);          /* xor al,dl */
            if (cond == 10) { jraw8(cb, 0x80); jraw8(cb, 0xF0); jraw8(cb, 0x01); } /* GE: al ^= 1 */
            break;
        }
        case 12:                                       /* GT：!Z && !(N^V) == !(Z | (N^V)) */
            jraw8(cb, 0x0F); jraw8(cb, 0xBA); jraw8(cb, 0xE1); jraw8(cb, 0x03); /* bt ecx,3(N) */
            jraw8(cb, 0x0F); jraw8(cb, 0x92); jraw8(cb, 0xC0); /* setc al */
            jraw8(cb, 0x0F); jraw8(cb, 0xBA); jraw8(cb, 0xE1); jraw8(cb, 0x00); /* bt ecx,0(V) */
            jraw8(cb, 0x0F); jraw8(cb, 0x92); jraw8(cb, 0xC2); /* setc dl */
            jraw8(cb, 0x30); jraw8(cb, 0xD0);          /* xor al,dl（N^V） */
            jraw8(cb, 0x0F); jraw8(cb, 0xBA); jraw8(cb, 0xE1); jraw8(cb, 0x02); /* bt ecx,2(Z) */
            jraw8(cb, 0x0F); jraw8(cb, 0x92); jraw8(cb, 0xC2); /* setc dl */
            jraw8(cb, 0x08); jraw8(cb, 0xD0);          /* or al,dl */
            jraw8(cb, 0x80); jraw8(cb, 0xF0); jraw8(cb, 0x01); /* xor al,1（取反） */
            break;
        default:                                       /* LE：Z || (N^V) */
            jraw8(cb, 0x0F); jraw8(cb, 0xBA); jraw8(cb, 0xE1); jraw8(cb, 0x03); /* bt ecx,3(N) */
            jraw8(cb, 0x0F); jraw8(cb, 0x92); jraw8(cb, 0xC0); /* setc al */
            jraw8(cb, 0x0F); jraw8(cb, 0xBA); jraw8(cb, 0xE1); jraw8(cb, 0x00); /* bt ecx,0(V) */
            jraw8(cb, 0x0F); jraw8(cb, 0x92); jraw8(cb, 0xC2); /* setc dl */
            jraw8(cb, 0x30); jraw8(cb, 0xD0);          /* xor al,dl（N^V） */
            jraw8(cb, 0x0F); jraw8(cb, 0xBA); jraw8(cb, 0xE1); jraw8(cb, 0x02); /* bt ecx,2(Z) */
            jraw8(cb, 0x0F); jraw8(cb, 0x92); jraw8(cb, 0xC2); /* setc dl */
            jraw8(cb, 0x08); jraw8(cb, 0xD0);          /* or al,dl */
            break;
        }
        jraw8(cb, 0x0F); jraw8(cb, 0xB6); jraw8(cb, 0xC0);  /* movzx eax,al */
        jraw8(cb, 0x85); jraw8(cb, 0xC0);                   /* test eax,eax */
        jraw8(cb, 0x0F); jraw8(cb, 0x85);                   /* jnz rel32 */
    } else {
        /* 简单条件：直接测 nibble 位（EQ:Z bit2、CS:C bit1、MI:N bit3、VS:V bit0） */
        static const uint8_t bit[8] = {4, 4, 2, 2, 8, 8, 1, 1};
        jraw8(cb, 0x0F); jraw8(cb, 0xB6); jraw8(cb, 0x83);
        jraw32(cb, (uint32_t)JNZCV_OFF);                    /* movzx eax,[nzcv] */
        jraw8(cb, 0xF6); jraw8(cb, 0xC0); jraw8(cb, bit[cond]); /* test al,bit */
        jraw8(cb, 0x0F); jraw8(cb, (uint8_t)((cond & 1) ? 0x84 : 0x85)); /* jz/jnz */
    }
    uint8_t *p = cb->base + cb->off;
    jraw32(cb, 0);
    return p;
}

/* ---- 块出口桩：计数累加、PC/last_exit 提交、链式预算、指针槽间接跳转 ---- */
static int j_exit(jtx *t, uint64_t target, int dyn) {
    struct armemu_codebuf *cb = t->cb;
    struct armemu_jit *j = t->j;
    if (j->nexits >= JIT_EXIT_MAX) return -1;
    int idx = (int)j->nexits;
    jit_exit *ex = &j->exits[idx];
    jraw8(cb, 0x81); jraw8(cb, 0x83); jraw32(cb, (uint32_t)JCOUNT_OFF);
    jraw32(cb, t->nret);                            /* 本出口实际退役指令数 */
    if (dyn) je_st_ctx(cb, 0, JPC_OFF);          /* 动态目标已在 rax */
    else     je_store_ctx_imm(cb, JPC_OFF, target);
    je_mov_ctx_imm32(cb, JEXIT_OFF, (uint32_t)idx);
    ex->dyn = dyn;
    ex->slot = &j->slots[idx];
    j->slots[idx] = j->ret_tramp;
    je_movabs(cb, 0, (uint64_t)(uintptr_t)&j->slots[idx]);
jraw8(cb, 0x81); jraw8(cb, 0xAB); jraw32(cb, (uint32_t)JBUDGET_OFF); jraw32(cb, 1);
jraw8(cb, 0x75); jraw8(cb, 0x01);            /* jnz +1：预算未耗尽则直跳 jmp [slot] */
jraw8(cb, 0xC3);                             /* ret 回调度器 */
jraw8(cb, 0xFF); jraw8(cb, 0x20);            /* jmp [rax] */
    j->nexits++;
    return 0;
}

/* ---- 访存 helper（rdi=ctx, rsi=addr, edx/ecx=bytes/val） ---- */
static uint64_t jit_helper_ld(emu64 *e, uint64_t addr, int bytes) {
    uint64_t v = 0;
    if (mem_read(e, addr, bytes, &v) != 0) e->jit_fault = 1;
    return v;
}
static void jit_helper_st(emu64 *e, uint64_t addr, uint64_t val, int bytes) {
uint64_t seq = e->jit_seq;
    if (mem_write(e, addr, bytes, val) != 0) { e->jit_fault = 1; return; }
    if (e->jit_seq != seq) e->jit_smc = 1;
}

static void je_shift_rcx(jtx *t, int type, int amt, int sf) {
    struct armemu_codebuf *cb = t->cb;
    int width = sf ? 64 : 32;
    switch (type) {
    case 0:                                      /* LSL */
        if (amt) {
            if (sf) jraw8(cb, 0x48);
            jraw8(cb, 0xC1); jraw8(cb, 0xE1); jraw8(cb, (uint8_t)amt);
        }
        break;
    case 1:                                      /* LSR */
        if (amt) {
            if (sf) jraw8(cb, 0x48);
            jraw8(cb, 0xC1); jraw8(cb, 0xE9); jraw8(cb, (uint8_t)amt);
        }
        break;
    case 2: {                                    /* ASR */
        int a = amt;
        if (a >= width) a = width - 1;
        if (a) {
            if (sf) jraw8(cb, 0x48);
            jraw8(cb, 0xC1); jraw8(cb, 0xF9); jraw8(cb, (uint8_t)a);
        }
        break;
    }
    default: {                                   /* ROR（amt=0 → 恒等，与解释器一致） */
        int a = amt & (width - 1);
        if (a) {
            if (sf) jraw8(cb, 0x48);
            jraw8(cb, 0xC1); jraw8(cb, 0xC9); jraw8(cb, (uint8_t)a);
        }
        break;
    }
    }
}

/* ---- 指令翻译：返回 0 继续 / 1 控制流结束 / -1 不支持（回退解释器） ---- */
static int jit_emit_insn(jtx *t, int idx, uint64_t pc, uint32_t insn) {
    struct armemu_codebuf *cb = t->cb;

    if (insn == 0xD503201Fu) return 0;           /* NOP */

    /* MOVZ/MOVK/MOVN */
    if (((insn >> 23) & 0x3Fu) == 0x25u) {
        int sf = (insn >> 31) & 1, opc = (insn >> 29) & 3, hw = (insn >> 21) & 3;
        uint32_t rd = insn & 31;
        if (opc == 1) return -1;                 /* 未定义编码 */
        if (rd == 31) return 0;                  /* XZR/WZR：丢弃 */
        uint64_t v = (uint64_t)fld(insn, 20, 5) << (16 * hw);
        uint64_t m = sf ? ~0ull : 0xFFFFFFFFull;
        if (opc == 3) {                          /* MOVK：读-改-写 */
            uint64_t keep = (~(0xFFFFull << (16 * hw))) & m;
            je_ld_ctx(cb, 0, JX_(rd));
            je_movabs(cb, 1, keep);
            jraw8(cb, 0x48); jraw8(cb, 0x21); jraw8(cb, 0xC8);  /* and rax,rcx */
            if (v) {
                je_movabs(cb, 1, v);
                jraw8(cb, 0x48); jraw8(cb, 0x09); jraw8(cb, 0xC8); /* or rax,rcx */
            }
            je_st_ctx(cb, 0, JX_(rd));
        } else {
            uint64_t val = (opc == 0) ? ((~v) & m) : (v & m);
            je_store_ctx_imm(cb, JX_(rd), val);
        }
        return 0;
    }

    /* ADD/SUB 立即数 */
    if (((insn >> 23) & 0x3Fu) == 0x22u) {
        int sf = (insn >> 31) & 1, is_sub = (insn >> 30) & 1, s = (insn >> 29) & 1;
        int sh = (insn >> 22) & 1;
        uint32_t rn = fld(insn, 9, 5), rd = insn & 31;
        uint32_t imm = fld(insn, 21, 10) << (sh ? 12 : 0);
        if (rn == 31) je_ld_sp(cb, 0);
        else if (sf) je_ld_ctx(cb, 0, JX_(rn));
        else         je_ld_ctx32(cb, 0, JX_(rn));
        if (sf) { jraw8(cb, 0x48); jraw8(cb, is_sub ? 0x2D : 0x05); jraw32(cb, imm); }
        else    { jraw8(cb, is_sub ? 0x2D : 0x05); jraw32(cb, imm); }
        if (s) {
            if (rd != 31) je_st_ctx(cb, 0, JX_(rd));
            je_flags_addsub(t, is_sub);
        } else if (rd == 31) {
            je_st_sp(cb, 0);
        } else {
            je_st_ctx(cb, 0, JX_(rd));
        }
        return 0;
    }

    /* ADD/SUB 寄存器（shifted）；扩展寄存器形式（ext=1）回退 */
    if (((insn >> 24) & 0x1Fu) == 0x0Bu) {
        int sf = (insn >> 31) & 1, is_sub = (insn >> 30) & 1, s = (insn >> 29) & 1;
        int ext = (insn >> 21) & 1;
        if (ext) return -1;
        uint32_t rm = fld(insn, 20, 16), stype = (insn >> 22) & 3;
        int amt = (int)fld(insn, 15, 10);
        uint32_t rn = fld(insn, 9, 5), rd = insn & 31;
        if (rm == 31) { jraw8(cb, 0x31); jraw8(cb, 0xC9); }      /* xor ecx,ecx */
        else if (sf) je_ld_ctx(cb, 1, JX_(rm));
        else         je_ld_ctx32(cb, 1, JX_(rm));
        je_shift_rcx(t, (int)stype, amt, sf);
        if (rn == 31) { jraw8(cb, 0x48); jraw8(cb, 0x31); jraw8(cb, 0xC0); } /* xor rax,rax */
        else if (sf) je_ld_ctx(cb, 0, JX_(rn));
        else         je_ld_ctx32(cb, 0, JX_(rn));
        if (sf) jraw8(cb, 0x48);
        jraw8(cb, is_sub ? 0x29 : 0x01); jraw8(cb, 0xC8);
        if (s) {
            if (rd != 31) je_st_ctx(cb, 0, JX_(rd));
            je_flags_addsub(t, is_sub);
        } else if (rd != 31) {
            je_st_ctx(cb, 0, JX_(rd));
        }
        return 0;
    }

    /* AND/ORR/EOR/ANDS（移位寄存器） */
    if (((insn >> 24) & 0x1Fu) == 0x0Au) {
        int sf = (insn >> 31) & 1, opc = (insn >> 29) & 3, inv = (insn >> 21) & 1;
        uint32_t rm = fld(insn, 20, 16), stype = (insn >> 22) & 3;
        int amt = (int)fld(insn, 15, 10);
        uint32_t rn = fld(insn, 9, 5), rd = insn & 31;
        if (rm == 31) { jraw8(cb, 0x31); jraw8(cb, 0xC9); }
        else if (sf) je_ld_ctx(cb, 1, JX_(rm));
        else         je_ld_ctx32(cb, 1, JX_(rm));
        je_shift_rcx(t, (int)stype, amt, sf);
        if (inv) {
            if (sf) { jraw8(cb, 0x48); jraw8(cb, 0xF7); jraw8(cb, 0xD1); }
            else    { jraw8(cb, 0xF7); jraw8(cb, 0xD1); }              /* not rcx/ecx */
        }
        if (rn == 31) { jraw8(cb, 0x48); jraw8(cb, 0x31); jraw8(cb, 0xC0); }
        else if (sf) je_ld_ctx(cb, 0, JX_(rn));
        else         je_ld_ctx32(cb, 0, JX_(rn));
        if (sf) jraw8(cb, 0x48);
        /* opc：00=AND 01=ORR 10=EOR 11=ANDS。ANDS 必须发 AND（原实现误发 XOR，
         * 使 BICS/ANDS/TST 结果与标志全错；恒等映射期极少命中该编码，波7d
         * MMU 翻译放开后被真实内核路径暴露）。 */
        if (opc == 0 || opc == 0x3) jraw8(cb, 0x21);                    /* AND / ANDS */
        else if (opc == 0x1)        jraw8(cb, 0x09);                    /* ORR */
        else                        jraw8(cb, 0x31);                    /* EOR */
        jraw8(cb, 0xC8);
        if (rd != 31) je_st_ctx(cb, 0, JX_(rd));
        if (opc == 3) je_flags_logic(t);
        return 0;
    }

    /* LDR/STR（无符号立即数偏移）：仅 opc=0/1（符号扩展/PRFM 回退） */
    if (((insn >> 24) & 0x3Fu) == 0x39u) {
        uint32_t size = (insn >> 30) & 3, opc = (insn >> 22) & 3;
        if (opc != 0 && opc != 1) return -1;
        uint32_t rn = fld(insn, 9, 5), rt = insn & 31;
        int bytes = 1 << size;
        uint32_t off = fld(insn, 21, 10) * (uint32_t)bytes;
        if (rn == 31) je_ld_sp(cb, 0);
        else          je_ld_ctx(cb, 0, JX_(rn));
        if (off) { jraw8(cb, 0x48); jraw8(cb, 0x05); jraw32(cb, off); } /* add rax,off */
        jraw8(cb, 0x48); jraw8(cb, 0x89); jraw8(cb, 0xDF);              /* mov rdi,rbx */
        jraw8(cb, 0x48); jraw8(cb, 0x89); jraw8(cb, 0xC6);              /* mov rsi,rax */
        je_store_ctx_imm(cb, JPC_OFF, pc);                              /* 精确 PC */
        if (opc == 1) {                                                 /* LDR */
            jraw8(cb, 0xBA); jraw32(cb, (uint32_t)bytes);               /* mov edx,bytes */
            je_call_abs(cb, (const void *)jit_helper_ld);
            jraw8(cb, 0x80); jraw8(cb, 0xBB); jraw32(cb, (uint32_t)JFAULT_OFF); jraw8(cb, 0);
            jraw8(cb, 0x74); jraw8(cb, 0x0B);                           /* je +11：跳过 add+ret */
            jraw8(cb, 0x81); jraw8(cb, 0x83); jraw32(cb, (uint32_t)JCOUNT_OFF);
            jraw32(cb, (uint32_t)idx);                                  /* 故障前缀计数 */
            jraw8(cb, 0xC3);
            if (size == 2 && rt != 31) {                                /* LDR Wt：零扩展 */
                jraw8(cb, 0x48); jraw8(cb, 0x25); jraw32(cb, 0xFFFFFFFFu);
            }
            if (rt != 31) je_st_ctx(cb, 0, JX_(rt));
        } else {                                                        /* STR */
            if (rt == 31) { jraw8(cb, 0x31); jraw8(cb, 0xD2); }          /* xor edx,edx */
            else je_ld_ctx(cb, 2, JX_(rt));
            jraw8(cb, 0xB9); jraw32(cb, (uint32_t)bytes);               /* mov ecx,bytes */
            je_call_abs(cb, (const void *)jit_helper_st);
            jraw8(cb, 0x80); jraw8(cb, 0xBB); jraw32(cb, (uint32_t)JFAULT_OFF); jraw8(cb, 0);
            jraw8(cb, 0x74); jraw8(cb, 0x0B);                           /* je +11：跳过 add+ret */
            jraw8(cb, 0x81); jraw8(cb, 0x83); jraw32(cb, (uint32_t)JCOUNT_OFF);
            jraw32(cb, (uint32_t)idx);
            jraw8(cb, 0xC3);
            /* SMC：store 触发失效则提前出块（旧 host 代码已不可信） */
            jraw8(cb, 0x80); jraw8(cb, 0xBB); jraw32(cb, (uint32_t)JSMC_OFF); jraw8(cb, 0);
            jraw8(cb, 0x75); jraw8(cb, 0x05);                           /* jnz smc_body */
            jraw8(cb, 0xE9); jraw32(cb, 28);                            /* jmp cont：body=28 字节 */
            je_movabs(cb, 0, pc + 4);
            je_st_ctx(cb, 0, JPC_OFF);
            jraw8(cb, 0x81); jraw8(cb, 0x83); jraw32(cb, (uint32_t)JCOUNT_OFF);
            jraw32(cb, (uint32_t)(idx + 1));
            jraw8(cb, 0xC3);
        }
        return 0;
    }

    /* B / BL */
    if ((insn & 0x7C000000u) == 0x14000000u) {
        int bl = (insn >> 31) & 1;
        int64_t off = sext(fld(insn, 25, 0), 26) * 4;
        uint64_t target = (uint64_t)((int64_t)pc + off);
        if (bl) je_store_reg_imm(cb, 30, pc + 4);
        if (j_exit(t, target, 0) < 0) return -1;
        t->ended = 1;
        return 1;
    }

    /* B.cond */
    if ((insn & 0xFF000010u) == 0x54000000u) {
        uint32_t cond = insn & 0xF;
        int64_t off = sext(fld(insn, 23, 5), 19) * 4;
        uint64_t target = (uint64_t)((int64_t)pc + off);
        if (t->npend >= 8) return -1;
        uint8_t *patch = je_cond_branch(t, cond);
        if (patch) {
            t->pend[t->npend].patch = patch;
            t->pend[t->npend].target = target;
            t->pend[t->npend].nret = t->nret;
            t->npend++;
        }
        if (j_exit(t, pc + 4, 0) < 0) return -1;
        t->ended = 1;
        return 1;
    }

    /* CBZ / CBNZ */
    {
        uint32_t key = (insn >> 24) & 0xFF;
        if (key == 0x34 || key == 0x35 || key == 0xB4 || key == 0xB5) {
            int ne = key & 1, sf = (key >> 7) & 1;
            uint32_t rt = insn & 31;
            int64_t off = sext(fld(insn, 23, 5), 19) * 4;
            uint64_t target = (uint64_t)((int64_t)pc + off);
            if (rt == 31) { jraw8(cb, 0x48); jraw8(cb, 0x31); jraw8(cb, 0xC0); }
            else if (sf) je_ld_ctx(cb, 0, JX_(rt));
            else         je_ld_ctx32(cb, 0, JX_(rt));
            jraw8(cb, 0x48); jraw8(cb, 0x85); jraw8(cb, 0xC0);          /* test rax,rax */
            jraw8(cb, 0x0F); jraw8(cb, ne ? 0x85 : 0x84);               /* jnz/jz */
            if (t->npend >= 8) return -1;
            t->pend[t->npend].patch = cb->base + cb->off;
            t->pend[t->npend].target = target;
            t->pend[t->npend].nret = t->nret;
            t->npend++;
            jraw32(cb, 0);
            if (j_exit(t, pc + 4, 0) < 0) return -1;
            t->ended = 1;
            return 1;
        }
    }

    /* TBZ / TBNZ */
    {
        uint32_t k7 = (insn >> 24) & 0x7F;
        if (k7 == 0x36 || k7 == 0x37 || k7 == 0x3E || k7 == 0x3F) {
            int nz = k7 & 1, sf = (insn >> 31) & 1;
            uint32_t bit = ((insn >> 31) << 5) | fld(insn, 23, 19);
            uint32_t rt = insn & 31;
            int64_t off = sext(fld(insn, 18, 5), 14) * 4;
            uint64_t target = (uint64_t)((int64_t)pc + off);
            if (rt == 31) { jraw8(cb, 0x48); jraw8(cb, 0x31); jraw8(cb, 0xC0); }
            else if (sf) je_ld_ctx(cb, 0, JX_(rt));
            else         je_ld_ctx32(cb, 0, JX_(rt));
            jraw8(cb, 0x48); jraw8(cb, 0x0F); jraw8(cb, 0xBA);
            jraw8(cb, 0xE0); jraw8(cb, (uint8_t)bit);                   /* bt rax,bit（0F BA /4） */
            jraw8(cb, 0x0F); jraw8(cb, nz ? 0x82 : 0x83);               /* jc/jnc */
            if (t->npend >= 8) return -1;
            t->pend[t->npend].patch = cb->base + cb->off;
            t->pend[t->npend].target = target;
            t->pend[t->npend].nret = t->nret;
            t->npend++;
            jraw32(cb, 0);
            if (j_exit(t, pc + 4, 0) < 0) return -1;
            t->ended = 1;
            return 1;
        }
    }

    /* BR / BLR / RET */
    if ((insn & 0xFFFFFC00u) == 0xD63F0000u ||
        (insn & 0xFFFFFC00u) == 0xD61F0000u ||
        (insn & 0xFFFFFC00u) == 0xD65F0000u) {
        int bl = (insn & 0xFFFFFC00u) == 0xD63F0000u;
        uint32_t rn = fld(insn, 9, 5);
        if (bl) je_store_reg_imm(cb, 30, pc + 4);
        if (rn == 31) { jraw8(cb, 0x48); jraw8(cb, 0x31); jraw8(cb, 0xC0); }
        else je_ld_ctx(cb, 0, JX_(rn));
        if (j_exit(t, 0, 1) < 0) return -1;
        t->ended = 1;
        return 1;
    }

    /* 波7a：标量 FP / 关键 NEON / CSEL —— 统一 helper call，复用共享语义层。
     * 契约：rdi=ctx, esi=insn, edx=next；helper 成功写 ctx.pc=next。
     * 访存故障/非法经 jit_fault 走故障出口；存储触发 SMC 经 jit_smc
     * 提前出块（与 STR 路径同构）。 */
    if (armemu_jit_fp_env_enabled() && wave7a_claim(insn)) {
        jraw8(cb, 0x48); jraw8(cb, 0x89); jraw8(cb, 0xDF);      /* mov rdi,rbx */
        jraw8(cb, 0xBE); jraw32(cb, insn);                     /* mov esi,insn */
        jraw8(cb, 0xBA); jraw32(cb, (uint32_t)(pc + 4));         /* mov edx,next */
        je_store_ctx_imm(cb, JPC_OFF, pc);                      /* 精确 PC */
        if (t->j) t->j->wave7a_calls++;
        je_call_abs(cb, (const void *)wave7a_exec);
        jraw8(cb, 0x80); jraw8(cb, 0xBB); jraw32(cb, (uint32_t)JFAULT_OFF); jraw8(cb, 0);
        jraw8(cb, 0x74); jraw8(cb, 0x0B);                       /* je +11：跳过 add+ret */
        jraw8(cb, 0x81); jraw8(cb, 0x83); jraw32(cb, (uint32_t)JCOUNT_OFF);
        jraw32(cb, (uint32_t)idx);                              /* 故障前缀计数 */
        jraw8(cb, 0xC3);
        /* SMC：store 触发失效则提前出块（旧 host 代码已不可信） */
        jraw8(cb, 0x80); jraw8(cb, 0xBB); jraw32(cb, (uint32_t)JSMC_OFF); jraw8(cb, 0);
        jraw8(cb, 0x75); jraw8(cb, 0x05);                       /* jnz smc_body */
        jraw8(cb, 0xE9); jraw32(cb, 28);                        /* jmp cont：body=28 字节 */
        je_movabs(cb, 0, pc + 4);
        je_st_ctx(cb, 0, JPC_OFF);
        jraw8(cb, 0x81); jraw8(cb, 0x83); jraw32(cb, (uint32_t)JCOUNT_OFF);
        jraw32(cb, (uint32_t)(idx + 1));
        jraw8(cb, 0xC3);
        return 0;
    }

    return -1;
}

/* ---- 代码缓冲区 RW/RX 切换 ---- */
static int jit_cb_write_begin(struct armemu_jit *j) {
    if (j->rxmode) {
        if (mprotect(j->cb->base, j->cb->size, PROT_READ | PROT_WRITE) != 0) return -1;
        j->rxmode = 0;
    }
    return 0;
}
static void jit_cb_write_end(struct armemu_jit *j) {
    if (!j->rxmode) {
        mprotect(j->cb->base, j->cb->size, PROT_READ | PROT_EXEC);
        __builtin___clear_cache((char *)j->cb->base, (char *)j->cb->base + j->cb->off);
        j->rxmode = 1;
    }
}

/* ---- 惰性初始化 ---- */
static int jit_ensure(emu64 *e) {
    struct armemu_jit *j = jit_get(e);
    if (!j) return -1;
    if (j->ready) return 0;
    j->cb = NULL;
    j->tbs = (jit_tb *)calloc(JIT_TB_MAX, sizeof(jit_tb));
    j->cache = (uint64_t *)calloc(JIT_CACHE_SIZE, sizeof(uint64_t));
    j->exits = (jit_exit *)calloc(JIT_EXIT_MAX, sizeof(jit_exit));
    j->slots = (uint8_t **)calloc(JIT_EXIT_MAX, sizeof(uint8_t *));
    if (!j->tbs || !j->cache || !j->exits || !j->slots) return -1;
    if (armemu_codebuf_init(&j->cb, JIT_CODE_BYTES) != 0) return -1;
    j->ret_tramp = j->cb->base + 16;
    j->dyn_target = j->cb->base + 18;
    j->cb->base[16] = 0xC3;                     /* 未链接出口：ret 回调度器 */
    memset(j->cb->base + 17, 0, 8);
    j->cb->off = 24;
    j->rxmode = 0;
    uint64_t npages = ((uint64_t)e->memsz + 4095u) >> 12;
    if (npages > (1ull << 20)) npages = 1ull << 20;   /* 位图上限 4GB 物理空间 */
    j->pbits_words = (size_t)((npages + 63) / 64);
    j->pbits = (uint64_t *)calloc(j->pbits_words ? j->pbits_words : 1, sizeof(uint64_t));
    if (!j->pbits) return -1;
    /* 波7d：页表页位图与 pbits 同尺寸（PA 页粒度） */
    j->ptbits_words = j->pbits_words;
    j->ptbits = (uint64_t *)calloc(j->ptbits_words ? j->ptbits_words : 1, sizeof(uint64_t));
    if (!j->ptbits) return -1;
    j->ntbs = 0;
    j->nexits = 0;
    j->ready = 1;
    return 0;
}

/* ---- 失效：整体 flush（首版正确优先） ---- */
static void jit_flush(emu64 *e) {
    struct armemu_jit *j = jit_of(e);
    if (!j || !j->ready) return;
    j->dirty = 0;
    j->flushes++;
    e->jit_seq++;
    for (size_t i = 0; i < (size_t)j->nexits; i++) j->slots[i] = j->ret_tramp;
    memset(j->cache, 0, sizeof(uint64_t) * JIT_CACHE_SIZE);
    j->ntbs = 0;
    j->nexits = 0;
    if (j->pbits_words) memset(j->pbits, 0, j->pbits_words * sizeof(uint64_t));
    if (j->ptbits_words) memset(j->ptbits, 0, j->ptbits_words * sizeof(uint64_t));
    if (jit_cb_write_begin(j) != 0) return;
    /* 头部 16..23 永久保留给 ret_tramp 跳板；翻译从 24 开始，避免覆盖 */
    j->cb->off = 24;
    j->cb->err = 0;
    j->cb->base[16] = 0xC3;
    memset(j->cb->base + 17, 0, 8);
    jit_cb_write_end(j);
}
static void jit_flush_if_on(emu64 *e) {
    /* 波7d：页表构建/自修改代码会连续写同一批页，逐写整体 flush 会造成
     * 翻译缓存抖动。先置脏，调度器真正取指前合并失效一次，语义不变。 */
    struct armemu_jit *j = e ? jit_of(e) : NULL;
    if (j && j->ready && emu64_jit_enabled(e)) {
        j->dirty = 1;
        /* 序号自增：翻译块内的 store helper 据此置 jit_smc，在当前出口
         * 提前出块回调度器；否则同一 host 链会继续执行失效前译好的旧字节。 */
        e->jit_seq++;
        /* 关键：当前 host 链可能正跑在旧翻译块上。把所有直链槽复位到
         * ret_tramp，迫使链上下一个出口回到调度器；调度器见 dirty 会
         * 先整体失效再取指，避免继续执行过期块（否则页表/代码页写入
         * 后在同一条链内会继续按旧映射执行，实测大块缓存下会踩堆）。 */
        for (size_t i = 0; i < (size_t)j->nexits; i++) j->slots[i] = j->ret_tramp;
    }
}

/* ---- TB 缓存 ---- */
static jit_tb *jit_cache_find(struct armemu_jit *j, uint64_t pc) {
    uint64_t h = (pc >> 2) % JIT_CACHE_SIZE;
    uint64_t v = j->cache[h];
    if (v && j->tbs[v - 1].pc == pc) return &j->tbs[v - 1];
    return NULL;
}
static void jit_cache_put(struct armemu_jit *j, jit_tb *tb) {
    j->cache[(tb->pc >> 2) % JIT_CACHE_SIZE] = (uint64_t)(tb - j->tbs) + 1;
}

/* ---- 翻译一个基本块 ---- */
static jit_tb *jit_translate(emu64 *e, uint64_t pc) {
    struct armemu_jit *j = jit_of(e);
    if (!j || !j->ready || j->ntbs >= JIT_TB_MAX) return NULL;
    if (jit_cb_write_begin(j) != 0) return NULL;
    struct armemu_codebuf *cb = j->cb;
    size_t start_off = cb->off;
    jtx t;
    memset(&t, 0, sizeof(t));
    t.e = e; t.j = j; t.cb = cb;
    jit_tb *tb = &j->tbs[j->ntbs];
    memset(tb, 0, sizeof(*tb));
    tb->pc = pc;
    /* 波7d：映射指纹（TTBR0、TTBR1^M）；映射切换后旧块不得命中 */
    /* 波36：键只取页表物理基址（屏蔽 ASID 域），否则每次进程切换都失配。 */
    tb->key0 = e->ttbr0_el1 & 0x0000FFFFFFFFF000ull;
    tb->key1 = (e->ttbr1_el1 & 0x0000FFFFFFFFF000ull) ^ (e->sctlr_el1 & 1);
    tb->host = cb->base + cb->off;
    jraw8(cb, 0x48); jraw8(cb, 0x89); jraw8(cb, 0xFB);   /* mov rbx,rdi */
    uint64_t cur = pc;
    int count = 0;
    while (count < JIT_INSN_MAX) {
        /* 波7d：逐条解析 VA->PA；任一页不可保守取真字节即收块 */
        uint64_t pa = 0;
        if (!jit_fetch_pa(e, cur, &pa)) break;
        uint32_t insn;
        memcpy(&insn, e->mem + pa, 4);
        /* 记录覆盖的物理页：guest 写这些页即 SMC，必须失效重译 */
        { uint64_t pg = pa >> 12;
          if ((pg >> 6) < j->pbits_words)
              j->pbits[pg >> 6] |= 1ull << (pg & 63); }
        t.nret = (uint32_t)count + 1;    /* 本条指令若触发出口即退役 count+1 条 */
        int r = jit_emit_insn(&t, count, cur, insn);
        if (r < 0) break;
        count++;
        cur += 4;
        if (r == 1) break;
    }
    int failed = 0;
    if (count == 0) {
        /* 首条即不支持：兜底块（host=NULL），缓存避免反复尝试 */
        cb->off = start_off;
        tb->fallback = 1;
        tb->host = NULL;
        tb->n_insn = 1;
        j->ntbs++;
        jit_cb_write_end(j);
        return tb;
    }
    if (!t.ended) {
        t.nret = (uint32_t)count;        /* 顺序执行到块尾：全部 count 条退役 */
        if (j_exit(&t, cur, 0) < 0) failed = 1;
    }
    for (int i = 0; !failed && i < t.npend; i++) {
        uint8_t *stub = cb->base + cb->off;
        /* 代码缓冲写满时 off 冻结、emit 静默丢弃；patch 可能贴到缓冲末尾，
         * 此时回写 rel32 会越界（曾导致运行期 SIGSEGV/堆破坏）。 */
        if (cb->err || !t.pend[i].patch ||
            t.pend[i].patch + 4 > cb->base + cb->size) { failed = 1; break; }
        t.nret = t.pend[i].nret;         /* 条件分支出口：仅退役到该分支 */
        if (j_exit(&t, t.pend[i].target, 0) < 0) { failed = 1; break; }
        int32_t rel = (int32_t)(stub - (t.pend[i].patch + 4));
        memcpy(t.pend[i].patch, &rel, 4);
    }
    if (failed || cb->err) {
        /* 代码缓冲写满/系统调用失败：回卷到本块起点，后续可继续翻译其他块 */
        cb->off = start_off;
        cb->err = 0;
        jit_cb_write_end(j);
        return NULL;
    }
    jit_cb_write_end(j);
    if (getenv("ARMEMU_TRACE_TR"))
        fprintf(stderr, "[TR] pc=%llx count=%d\n", (unsigned long long)pc, count);
    tb->n_insn = count;
    j->ntbs++;
    j->translations++;
    return tb;
}

/* ---- 直接块链接：把最后出口槽指向目标块 host+3（跳过 prologue） ---- */
static void jit_link_last(emu64 *e) {
    struct armemu_jit *j = jit_of(e);
    if (!j || !j->ready) return;
    int32_t le = e->jit_last_exit;
    if (le < 0 || le >= (int32_t)j->nexits) return;
    /* 动态出口（BR/BLR/RET）目标随 x30/xn 变化，槽位直链只记得上次的
     * 目标；再次以不同目标执行同一桩会跳错（波7d 真实内核路径暴露）。
     * 首版正确优先：动态出口不链接，由调度器按当次 pc 查块。 */
    if (j->exits[le].dyn) return;
    jit_tb *ntb = jit_cache_find(j, e->pc);
    if (!ntb || ntb->fallback || !ntb->host) return;
    *j->exits[le].slot = ntb->host + 3;
    j->links++;
}

/* ---- 调用翻译块：调用约定 ctx=rdi；退出后状态回写共享字段 ---- */
static uintptr_t jit_saved_sp;   /* 调用块期间保存宿主 rsp（JIT 会用 r10） */
static void jit_call(emu64 *e, uint8_t *entry) {
    /* 操作数必须钉在固定寄存器；原 rsp 经内存保存——JIT 代码把 r10
     * 当 helper 调用暂存（je_call_abs），寄存器暂存在 call 后不可信。 */
    register emu64 *ctx __asm__("r11") = e;
    register uint8_t *target __asm__("rax") = entry;
    __asm__ volatile(
        "movq %%rsp, %[save]\n\t"
        "testq $15, %%rsp\n\t"
        "jz 1f\n\t"
        "subq $8, %%rsp\n\t"
        "1:\n\t"
        "movq %[ctx], %%rdi\n\t"
        "call *%[ent]\n\t"
        "movq %[save], %%rsp\n\t"
        : [save] "+m"(jit_saved_sp)
        : [ctx] "r"(ctx), [ent] "r"(target)
        : "rbx", "rcx", "rdx", "rsi", "rdi",
          "r8", "r9", "r10", "memory", "cc");
}


void *armemu_jit_lookup(emu64 *e, uint64_t pc, uint32_t el,
                        uint32_t daif, uint32_t nzcv) {
    if (!emu64_jit_enabled(e)) return NULL;
    struct armemu_jit *j = jit_get(e);
    if (!j) return NULL;
    j->lookups++;
    (void)el; (void)daif; (void)nzcv;
    /* 波7d：M=1 时 PC 是内核高地址 VA，可能远大于 memsz（1G+64M），
     * 不能按线性模型拒绝；能否取真字节由 jit_translate 的页表遍历判定。 */
    if ((pc & 3) || (!(e->sctlr_el1 & 1) && pc >= e->memsz)) return NULL;
    /* 波7d：取指页表遍历与解释器一致——不受前一条 LDTR/STTR 的域标记影响 */
    e->unpriv_access = 0;
    if (jit_ensure(e) != 0) return NULL;
    if (j->dirty) jit_flush(e);   /* 波7d：合并的映射/SMC 失效在此真正执行 */
    uint64_t k0 = e->ttbr0_el1 & 0x0000FFFFFFFFF000ull;
    uint64_t k1 = (e->ttbr1_el1 & 0x0000FFFFFFFFF000ull) ^ (e->sctlr_el1 & 1);
    jit_tb *tb = jit_cache_find(j, pc);
    if (tb && (tb->key0 != k0 || tb->key1 != k1)) tb = NULL;   /* 映射已切换 */
    if (!tb) {
        /* 映射键漂移（任务切换等）会让旧 TB 无法复用；容量将满时主动整体
         * 失效回收槽位，避免新映射持续占满后所有翻译失败。 */
        if (j->ntbs >= JIT_TB_MAX - 2048) jit_flush(e);
        tb = jit_translate(e, pc);
        if (tb) jit_cache_put(j, tb);
    }
    if (!tb || !tb->host) return NULL;
    j->hits++;
    return tb->host;
}

uint64_t armemu_jit_flushes(const emu64 *e) {
    struct armemu_jit *j = jit_of(e);
    return j ? j->flushes : 0;
}

void armemu_mmu_stats(const emu64 *e, uint64_t *walks, uint64_t *fetch_walks,
                      uint64_t *data_walks, uint64_t *walk_mem,
                      uint64_t *walk_faults, uint64_t *reads, uint64_t *writes) {
    if (walks) *walks = e ? e->n_walk : 0;
    if (fetch_walks) *fetch_walks = e ? e->n_fetch_walk : 0;
    if (data_walks) *data_walks = e ? e->n_data_walk : 0;
    if (walk_mem) *walk_mem = e ? e->n_walk_mem : 0;
    if (walk_faults) *walk_faults = e ? e->n_walk_fault : 0;
    if (reads) *reads = e ? e->n_read : 0;
    if (writes) *writes = e ? e->n_write : 0;
}

void armemu_jit_stats(const emu64 *e, uint64_t *lookups,
                      uint64_t *hits, uint64_t *translations) {
    struct armemu_jit *j = jit_of(e);
    if (lookups) *lookups = j ? j->lookups : 0;
    if (hits) *hits = j ? j->hits : 0;
    if (translations) *translations = j ? j->translations : 0;
}

/* 波7a：本上下文已翻译为 helper 调用的 FP/NEON/CSEL 条数（0=未走 TCG）。 */
uint64_t armemu_jit_wave7a_calls(const emu64 *e) {
    struct armemu_jit *j = jit_of(e);
    return j ? j->wave7a_calls : 0;
}

static int bug_lookup(emu64 *e, uint64_t pc, uint16_t *flags);

/* 波9 DEV-03：guest RAM backing 惰性分配。
 * 后备内存按 PHYS_BASE + DRAM_SIZE + 余量（默认 0x8400_0000，约 2GiB 虚存）
 * 预留地址空间；用 mmap(MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE) 使物理页
 * 按需分配（首次触碰才产生 RSS），既不真正吃掉宿主 2GiB 内存，也不占用
 * swap 承诺额度（容器 overcommit 受限环境可启动）。mmap 失败回落 calloc。 */
static uint8_t *armemu_alloc_mem(size_t size, int *mapped) {
    *mapped = 0;
    if (!size) return NULL;
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p != MAP_FAILED) { *mapped = 1; return (uint8_t *)p; }
    return (uint8_t *)calloc(1, size);
}

emu64 *emu64_new(size_t mem_size) {
    emu64 *e = (emu64 *)calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->memsz = mem_size;
    e->mem = armemu_alloc_mem(mem_size, &e->mem_mmap);
    if (!e->mem) { free(e); return NULL; }
    e->el = 1;
    e->sp[1] = mem_size; /* 栈顶放内存末尾 */
    /* 内核 early 定时器初始化读 CNTFRQ（原为 0 会导致延迟算链异常）。
     * r26：取 54MHz（BCM2711/Cortex-A72 真实平台值）。原 1GHz 使
     * udelay(N µs) 需 N×1000 条指令——PCI quirks/驱动探测的延迟循环
     * 占 50 亿预算的 83%（diag_hist26 实测），54MHz 将其降 ~18 倍；
     * 计数推进仍是 1 tick = 1 条指令。 */
    e->cntfrq_el0 = 54000000ull;

    /* 注册系统寄存器：编码为 clang(--target=aarch64-linux-gnu) 实测基准值。
     * mrs/msr 模式的低 5 位由 Rt 占用；比较时统一清掉后再匹配。 */
#define REG(name, mrs, msr, slot) do {                                    \
    e->sysregs[e->nsysregs++] = (struct sysreg){                           \
        name, (uint32_t)(mrs), (uint32_t)(msr), (slot) };                 \
} while (0)
    REG("sctlr_el1",   0xD5381000u, 0xD5181000u, &e->sctlr_el1);
    REG("tcr_el1",     0xD5382040u, 0xD5182040u, &e->tcr_el1);
    REG("ttbr0_el1",   0xD5382000u, 0xD5182000u, &e->ttbr0_el1);
    REG("ttbr1_el1",   0xD5382020u, 0xD5182020u, &e->ttbr1_el1);
    REG("mair_el1",    0xD538A200u, 0xD518A200u, &e->mair_el1);
    REG("vbar_el1",    0xD538C000u, 0xD518C000u, &e->vbar_el1);
    REG("cntfrq_el0",  0xD53BE000u, 0xD51BE000u, &e->cntfrq_el0);
    /* r28 纠偏：FAR_EL1=S3_0_C6_C0_0=0xD5386000、ESR_EL1=S3_0_C5_C2_0=0xD5385200
     * （r26 注册成 0xD5388600/0xD5388280 → 内核读 ESR 得 0 → EC=0 → el0_undef
     * → init 首指令 SIGILL）。位段：CRn=bits15:12，CRm=bits11:8。 */
    REG("far_el1",     0xD5386000u, 0xD5186000u, &e->far_el1);
    REG("esr_el1",     0xD5385200u, 0xD5185200u, &e->esr_el1);
    /* 波25：PAR_EL1=S3_0_C7_C4_0（同族编码基准 midr=0xD5380000、
     * far=0xD5386000、esr=0xD5385200 推得 mrs pat=0xD5387400）。只读语义：
     * MSR PAR_EL1 架构 RAZ/WI，注册 msr=0 走忽略路径。 */
    REG("par_el1",     0xD5387400u, 0,            &e->par_el1);
    REG("cntpct_el0",  0xD53BE020u, 0,            &e->cntpct_el0);
    REG("cntvct_el0",  0xD53BE040u, 0,            &e->cntvct_el0);
    /* architected timer寄存器族（r20：内核 arch_timer 实测编码对拍——
     * cntp_ctl=0xD53BE220、cntp_cval=0xD53BE240；TVAL 语义未做差值换算前先直存） */
    REG("cntp_tval_el0", 0xD53BE200u, 0xD51BE200u, &e->cntp_cval);
    REG("cntp_ctl_el0",  0xD53BE220u, 0xD51BE220u, &e->cntp_ctl);
    REG("cntp_cval_el0", 0xD53BE240u, 0xD51BE240u, &e->cntp_cval);
    REG("cntv_tval_el0", 0xD53BE300u, 0xD51BE300u, &e->cntv_cval);
    REG("cntv_ctl_el0",  0xD53BE320u, 0xD51BE320u, &e->cntv_ctl);
    REG("cntv_cval_el0", 0xD53BE340u, 0xD51BE340u, &e->cntv_cval);
    REG("cntkctl_el1",   0xD538E100u, 0xD518E100u, &e->cntkctl_el1); /* arch_counter_set_user_access 实测路径 */
    /* r33：SP_EL0 与 EL0 访存的 base_r(31) 必须同一存储（e->sp[0]）——
     * 旧版 sp_el0 独立字段，内核 ERET 回用户前 msr sp_el0 写入的
     * 用户栈对 ldr/str [sp] 不可见（sp[0]=0 → far=0 SIGSEGV），真实
     * busybox init 首次 _start 即被杀（build/diag-r33b.err 实证） */
    REG("sp_el0",      0xD5384100u, 0xD5184100u, &e->sp[0]);
    REG("elr_el1",     0xD5384020u, 0xD5184020u, &e->elr_el[1]);
    REG("spsr_el1",    0xD5384000u, 0xD5184000u, &e->spsr_el[1]);
    /* r27：FP 控制寄存器读写两侧——内核上下文切换进出用户态必写，
     * 旧版只认 MRS 甚至全缺（msr spsr_el1 被忽略 → ERET 用残留 SPSR
     * 落回 EL1 而非 EL0，r26l 实测）。编码 capstone 对拍。 */
    REG("fpcr",        0xD53B4400u, 0xD51B4400u, &e->fpcr);
    REG("fpsr",        0xD53B4420u, 0xD51B4420u, &e->fpsr);
    REG("elr_el2",     0xD53C4020u, 0xD51C4020u, &e->elr_el[2]);
    REG("spsr_el2",    0xD53C4000u, 0xD51C4000u, &e->spsr_el[2]);
    /* 只读标识寄存器（编码为 clang 实测基准；MSR 走非法指令路径） */
    REG("midr_el1",        0xD5380000u, 0, &e->midr);
    REG("mpidr_el1",       0xD53800A0u, 0, &e->mpidr);
    /* REVIDR_EL1（S3_0_C0_C0_6，r16 卡点 cpuinfo.c:422）：0 = 基线实现 */
    REG("revidr_el1",      0xD53800C0u, 0, &e->revidr_el1);
    e->revidr_el1 = 0ull;
    REG("id_aa64pfr0_el1", 0xD5380400u, 0, &e->id_pfr0);
    /* r50 ⑩：暴露 FEAT_RNG（PFR0.RNG bits24-27=1）供内核/glibc 走 RNDR
     * 熵源——模拟器无其他熵源时 crng 不初始化，glibc getrandom 持续
     * -EAGAIN → abort() → brk（init 验收后首个 echo 即死） */
    e->id_pfr0 = 1ull << 24;
    /* r50 ⑩：RNDR/RNDRRS（S3_3_C2_C4_0/1）每次读取返回新随机值 */
    e->rndr_state = 0x9E3779B97F4A7C15ull;
    /* cpuinfo.c:425 读链（r16）：ID_AA64PFR1/ID_AA64ISAR1，0 = 无扩展特性 */
    REG("id_aa64pfr1_el1", 0xD5380420u, 0, &e->id_pfr1);
    REG("id_aa64isar1_el1",0xD5380620u, 0, &e->id_isar1);
    REG("id_aa64isar2_el1",0xD5380640u, 0, &e->id_isar2);
    e->id_pfr1 = 0ull;
    e->id_isar1 = 0ull;
    e->id_isar2 = 0ull;
    REG("id_aa64isar0_el1",0xD5380600u, 0, &e->id_isar0);
    REG("id_aa64mmfr0_el1",0xD5380700u, 0, &e->id_mmfr0);
    REG("ctr_el0",         0xD53B0020u, 0, &e->ctr_el0);
    /* L3.2-B：真实内核 EFI stub 路径所需（编码取自 build/Image 反汇编实测） */
    REG("cntvoff_el2",     0, 0xD51CE060u, &e->cntvoff_el2);
    REG("id_aa64dfr0_el1", 0xD5380500u, 0, &e->id_dfr0);
    REG("pmcr_el0",        0xD53B9C00u, 0xD51B9C00u, &e->pmcr_el0);
    REG("pmbidr_el1",      0xD5389AE0u, 0, &e->pmbidr_el1);
    REG("pmscr_el2",       0, 0xD51C9900u, &e->pmscr_el2);
    /* EFI stub 继续路径：debug/性能/GIC 系统寄存器组（编码取自 build/Image 反汇编） */
    REG("mdcr_el2",        0, 0xD51C1120u, &e->mdcr_el2);
    REG("id_aa64mmfr1_el1",0xD5380720u, 0, &e->id_mmfr1);
    REG("id_aa64mmfr2_el1",0xD5380740u, 0, &e->id_mmfr2);
    REG("lorc_el1",        0, 0xD518A460u, &e->lorc_el1);
    REG("icc_sre_el2",     0xD53CC9A0u, 0xD51CC9A0u, &e->icc_sre_el2);
    REG("ich_hcr_el2",     0, 0xD51CCB00u, &e->ich_hcr_el2);
    REG("hstr_el2",        0, 0xD51C1160u, &e->hstr_el2);
    REG("vpidr_el2",       0xD53C0000u, 0xD51C0000u, &e->vpidr_el2);
    REG("vmpidr_el2",      0xD53C00A0u, 0xD51C00A0u, &e->vmpidr_el2);
    REG("cptr_el2",        0xD53C1140u, 0xD51C1140u, &e->cptr_el2);
    /* 内核 stub → 内核去压路径（编码取自 build/Image 反汇编实测） */
    REG("cpacr_el1",       0xD5381040u, 0xD5181040u, &e->cpacr_el1);
    REG("mdscr_el1",       0xD5300240u, 0xD5100240u, &e->mdscr_el1);
    REG("pmuserenr_el0",   0xD53B9E00u, 0xD51B9E00u, &e->pmuserenr_el0);
    REG("amuserenr_el0",   0xD53BD260u, 0xD51BD260u, &e->amuserenr_el0);
    REG("tpidr_el2",       0xD53CD040u, 0xD51CD040u, &e->tpidr_el2);
    REG("disr_el1",        0xD538C120u, 0xD518C120u, &e->disr_el1);
    /* __primary_switched / CPU 恢复路径（编码取自 build/Image 反汇编实测） */
    REG("tpidr_el1",       0xD538D080u, 0xD518D080u, &e->tpidr_el1);
    REG("tpidr_el0",       0xD53BD040u, 0xD51BD040u, &e->tpidr_el0);
    REG("tpidrro_el0",     0xD53BD060u, 0xD51BD060u, &e->tpidrro_el0);
    /* contextidr_el1：内核 tls_thread_switch 实测编码 msr=0xD518D020（CRn=13,CRm=0,op2=1，
     * r21 前误注册为 CRm=1/op2=0 的 0xD518D100 → MSR 非法指令停机） */
    REG("contextidr_el1",  0xD538D020u, 0xD518D020u, &e->contextidr_el1);
    /* osdlr/oslar：内核 clear_os_lock 实测 msr osdlr_el1,xzr=0xD510139F、
     * oslar_el1,xzr=0xD510109F（CRn=1,CRm=0,op2=4 组；r10 误注册为
     * 0xD5181C20/0xD5181C00 → debug-monitors.c:127 首次命中即非法指令） */
    REG("osdlr_el1",       0xD5301380u, 0xD5101380u, &e->osdlr_el1);
    REG("oslar_el1",       0, 0xD5101080u,           &e->oslar_el1);
    REG("apiakeylo_el1",   0, 0xD5182100u, &e->apiakeylo_el1);
    REG("apiakeyhi_el1",   0, 0xD5182120u, &e->apiakeyhi_el1);
    REG("dczid_el0",       0xD53B00E0u, 0, &e->dczid_el0);
    e->dczid_el0 = 0x04ull;   /* DZP=0，DC ZVA 粒度 64 字节 */
    /* cache 属性组（r16）：CLIDR/CCSIDR/CSSELR。__cpuinfo_store_cpu/
     * read_cpuid_effective_cachetype（cache.h:105）读 CLIDR_EL1，未注册即卡点。
     * 拓扑自洽：L1 分离 I/D（0b101）、L2 统一（0b100）、LoC=1。
     * CTR_EL0 取 Cortex-A72 实测值（原默认 0 与 DCZID/line size 语义不符）。 */
    REG("clidr_el1",       0xD5390020u, 0, &e->clidr_el1);
    REG("ccsidr_el1",      0xD5390000u, 0, &e->ccsidr_el1);
    REG("csselr_el1",      0xD53A0000u, 0xD51A0000u, &e->csselr_el1);
    e->clidr_el1 = 0x01000023ull;   /* L1=011(分离 I+D) | L2=100(统一) | LoC=1 */
    e->ctr_el0 = 0x8444C004ull;     /* Cortex-A72：D/I minLine=64B，PIPT */
    e->csselr_el1 = 0;
    e->ccsidr_el1 = 0x7E01Aull;     /* L1D：64B line，4 路，64 组（32KB） */
    e->midr = 0x410FD080ull;      /* 伪装 Cortex-A72 系列 */
    e->mpidr = 0x80000000ull;     /* 单核，bit31=1 */
    e->id_pfr0 = 0x0000000000001111ull;  /* EL0/EL1/EL2 全 A64，无 EL3 */
    e->id_isar0 = 0x1120ull;   /* 波27：AES=0b10(AESE/PMULL)、SHA1=1、SHA2=1；
                                    * 之前恒 0 导致内核不置 HWCAP_AES/PMULL/SHA1/SHA2，
                                    * libcrypto NEON CE 路径（libcrypto.so 内含 1000 条
                                    * 本族指令）从不执行，自检走标量回退。 */
    e->id_mmfr0 = 0x0000000000000021ull; /* 4K granule + 36 位物理地址 */
    REG("hcr_el2",     0xD53C1100u, 0xD51C1100u, &e->hcr_el2);
    REG("sctlr_el2",   0xD53C1000u, 0xD51C1000u, &e->sctlr_el2);
    REG("vbar_el2",    0xD53CC000u, 0xD51CC000u, &e->vbar_el2);
    REG("vttbr_el2",   0xD53C2100u, 0xD51C2100u, &e->vttbr_el2);
    REG("cnthctl_el2", 0xD53CE100u, 0xD51CE100u, &e->cnthctl_el2);
    REG("currentel",   0xD5384240u, 0,            NULL);
    REG("daif",        0xD53B4220u, 0xD51B4220u, &e->daif);
    /* debug 断点寄存器族（r24）：内核 hw-breakpoint reset（write_wb_reg）清
     * DBGBCR/DBGWVR/DBGWCR 0..15（op0=2,op1=0,CRn=0,CRm=n,op2=5/6/7），
     * 实测停点编码 msr 0xD51000A2（DBGBCR0）、0xD5100F82（DBGBCR15）。
     * 全部注册为可读写 0 = 断点禁用，语义安全。 */
    for (int n = 0; n < 16; n++) {
        e->sysregs[e->nsysregs++] = (struct sysreg){
            "dbgbcr", 0xD53800A0u | ((uint32_t)n << 8),
                      0xD51000A0u | ((uint32_t)n << 8), &e->dbgregs[n * 3] };
        e->sysregs[e->nsysregs++] = (struct sysreg){
            "dbgwvr", 0xD53800C0u | ((uint32_t)n << 8),
                      0xD51000C0u | ((uint32_t)n << 8), &e->dbgregs[48 + n] };
        e->sysregs[e->nsysregs++] = (struct sysreg){
            "dbgbvr", 0xD5380080u | ((uint32_t)n << 8),
                      0xD5100080u | ((uint32_t)n << 8), &e->dbgregs[64 + n] };
        e->sysregs[e->nsysregs++] = (struct sysreg){
            "dbgwcr", 0xD53800E0u | ((uint32_t)n << 8),
                      0xD51000E0u | ((uint32_t)n << 8), &e->dbgregs[n * 3 + 2] };
    }
#undef REG

    /* ID 空间兜底注册（r16）：内核 __cpuinfo_store_cpu 会遍历读整族 ID 寄存器
     * （AArch64 PFR/ISAR/MMFR 与 AArch32 PFR/DFR/MMFR/ISAR 等，均落 CRn=0/op1=0）。
     * 未显式注册的 (CRm,op2) 组合统一注册为只读 0（= 该特性不存在），值域安全。
     * 必须在全部显式 REG 之后执行，避免兜底条目抢先匹配遮蔽真实寄存器。 */
    for (int crm = 0; crm < 8; crm++) {
        for (int op2 = 0; op2 < 8; op2++) {
            uint32_t pat = 0xD5380000u | ((uint32_t)crm << 8) | ((uint32_t)op2 << 5);
            int dup = 0;
            for (int i = 0; i < e->nsysregs; i++)
                if ((e->sysregs[i].mrs_pat & 0xFFFFFFE0u) == pat ||
                    (e->sysregs[i].msr_pat & 0xFFFFFFE0u) == pat) { dup = 1; break; }
            if (!dup)
                e->sysregs[e->nsysregs++] = (struct sysreg){
                    "id_auto", pat, 0, &e->id_space[crm * 8 + op2] };
        }
    }
    return e;
}

static void tlb_flush(emu64 *e);   /* 波36：定义在 TLB 块 */

/* 波36：系统寄存器查找缓存。MRS/MSR 在内核/用户态出现频率高，而原实现
 * 每次线性扫描 ~80 条注册项（两次位比较）；编码到索引与上下文无关，
 * 故用全局直接映射缓存（冲突时回落原线性扫描，语义不变）。 */
#define SYSCACHE_SIZE 1024
static struct { uint32_t pat; int32_t idx; } g_syscache[SYSCACHE_SIZE];
static inline int sysreg_find(emu64 *e, uint32_t pat) {
    uint32_t h = (uint32_t)((pat * 0x9E3779B1u) >> 22);
    if (g_syscache[h].pat == pat) return g_syscache[h].idx;
    int found = -1;
    for (int i = 0; i < e->nsysregs; i++)
        if ((e->sysregs[i].mrs_pat & 0xFFFFFFE0u) == pat ||
            (e->sysregs[i].msr_pat & 0xFFFFFFE0u) == pat) { found = i; break; }
    g_syscache[h].pat = pat;
    g_syscache[h].idx = found;
    return found;
}

void emu64_free(emu64 *e) {
    if (!e) return;
    jit_ctx_free(e->jit);
    free(e->tlb);            /* 波36：TLB */
    free(e->ptbm);           /* 波36：页表页位图 */
    free(e->bug_off);
    free(e->bug_flags);
    if (e->mem_mmap) munmap(e->mem, e->memsz);
    else             free(e->mem);
    free(e);
}

int emu64_load(emu64 *e, const uint8_t *code, size_t len, uint64_t addr) {
    if (!e || !code) { e && (e->last_err = ARMEMU_ERR_BAD_ARG); return -1; }
    if (addr + len > e->memsz) { e->last_err = ARMEMU_ERR_MEM_FAULT; return -1; }
    memcpy(e->mem + addr, code, len);
    jit_flush_if_on(e);      /* 波6：装载代码后旧翻译块不可信 */
    tlb_flush(e);            /* 波36：外部装载可能覆盖页表/代码页 */
    return 0;
}

uint8_t *emu64_mem(emu64 *e) { return e->mem; }
size_t emu64_memsize(const emu64 *e) { return e->memsz; }

uint64_t emu64_reg(const emu64 *e, int i) { return (i >= 0 && i < 31) ? e->x[i] : 0; }
void emu64_set_reg(emu64 *e, int i, uint64_t v) { if (i > 0 && i < 31) e->x[i] = v; }
/* 波49：V 寄存器访问（差分对拍用）。 */
void emu64_get_freg(const emu64 *e, int i, uint64_t out[2]) {
    if (i >= 0 && i < 32) { __builtin_memcpy(out, e->fregs[i], 16); }
    else { out[0] = out[1] = 0; }
}
void emu64_set_freg(emu64 *e, int i, const uint64_t in[2]) {
    if (i >= 0 && i < 32) __builtin_memcpy(e->fregs[i], in, 16);
}
/* 波28 诊断/单测：设置 TLS 基址（stack canary 读取 [tpidr_el0+0x28]）。 */
void emu64_set_tpidr_el0(emu64 *e, uint64_t v) { e->tpidr_el0 = v; }
uint64_t emu64_pc(const emu64 *e) { return e->pc; }
void emu64_set_pc(emu64 *e, uint64_t pc) { e->pc = pc; }
uint64_t emu64_sp(const emu64 *e) { return e->sp[e->el & 3]; }
void emu64_set_sp(emu64 *e, uint64_t sp) { e->sp[e->el & 3] = sp; }
uint32_t emu64_nzcv(const emu64 *e) { return e->nzcv; }
int emu64_last_error(const emu64 *e) { return e->last_err; }
void emu64_on_output(emu64 *e, armemu_output_fn cb, void *user) { e->out_cb = cb; e->out_user = user; }

/* ---------- 内存访问（先 MMIO 后平坦 RAM） ---------- */
/* L3.2 恒等映射直通：内核启动路径会以高地址 VA（0xFFFF8000_08xx_xxxx）访问内存，
 * 此时 MMU 页表仅内核可见。内核链接 VA 基址为 0xFFFF8000_0800_0000，Image 装载在
 * PA=text_offset（平坦模型为 0），故 PA = VA - 0xFFFF8000_0800_0000。
 * 注意不能写成 VA & 0x7FFFFFFF：那会保留 VA 低 32 位里的 0x08000000 位，
 * 使所有内核 VA 访存偏高 128MB（曾致 head.S 的 RELA 重定位写入全部丢失）。 */
static uint64_t mmu_boot_translate(emu64 *e, uint64_t addr);
static void take_sync_abort(emu64 *e, uint64_t va, int is_write, int ec, int fsc);
static void tlb_flush(emu64 *e);   /* 波36：定义在 TLB 块，装载路径提前引用 */

/* L3.2-B 客户机页表遍历（VMSA 简化模型）：SCTLR_EL1.M=1 后内核已启用自身页表，
 * 访问 vmemmap/线性映射等非恒等 VA 区间必须真实遍历 TTBR 指向的页表。
 * 4K granule、4 级（PGD→PUD→PMD→PTE），块描述符按所在级折算输出 PA。 */
#ifdef ARMEMU_MMU_STATS
#define WSTAT(e)  (++(e)->n_walk)
#define WFSTAT(e) (++(e)->n_walk_fault)
#define WMEM(e)   (++(e)->n_walk_mem)
#else
#define WSTAT(e)  ((void)0)
#define WFSTAT(e) ((void)0)
#define WMEM(e)   ((void)0)
#endif

static int pa_read64(emu64 *e, uint64_t pa, uint64_t *out) {
    WMEM(e);
    if (pa + 8 > e->memsz || (pa & 7)) return -1;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
    *out = v;
    return 0;
}

/* 一次翻译的结果。level 为叶子/故障的架构级号（root=L0）；
 * fault=1 翻译错误（含非规范地址/根表缺失/描述符无效），
 * fault=2 预留（权限错误由调用方按 AP 位判定）。 */
struct mmu_walk_info {
    uint64_t pa;
    uint64_t leaf;
    int      level;
    int      use_hi;
    int      canonical;
    int      epd;      /* EPD 命中：无论半区都必须注入中止 */
    int      fault;
};

/* ================= 波36：MMU 翻译缓存（TLB） =================
 * 归因实测（tools/diag_w36_sample，2e8 cycles Android boot）：每条 guest
 * 指令 ~1 次取指遍历 + ~0.3 次数据遍历，每次遍历 ~3 个描述符读取——MMU
 * 逐次全表遍历是长跑第一大开销。本缓存按 4K/2M/1G 页粒度保存 VA→PA 与
 * leaf 属性；命中时跳过全表遍历。正确性依赖三件事：
 *   ① TTBR0/TTBR1/SCTLR/TCR 实际值变化 -> epoch++（调用点见 step MSR）；
 *   ② 任何对「页表页」的物理写 -> epoch++（ptbm 位图，遍历经过即标记）；
 *   ③ 条目带 domain（unpriv/EL0 域）与 epoch，跨域/跨映射不会误命中。
 * 页表页首次被遍历即入位图；其后改写必触发失效（含先标记后被释放复用为
 * 数据页的过度失效，语义安全）。结构为单组 8192×4 路：一次哈希探针即可
 * 覆盖所有粒度（块基址+块内偏移在命中时补回），避免按粒度分 4 组扫描。 */
#define TLB_SETS 8192
#define TLB_WAYS 4
struct tlb_ent {
    uint64_t tag;      /* VA 按粒度掩码后的标签 */
    uint64_t pa_base;  /* 块/页物理基址 */
    uint64_t leaf;     /* 叶描述符（AP/XN 等权限源） */
    uint32_t epoch;
    uint8_t  shift;    /* 12/21/30/39 */
    uint8_t  lvl;      /* 架构级号（权限/FSC 用） */
    uint8_t  dom;      /* 1=unpriv(EL0 域) */
    uint8_t  use_hi;
    uint8_t  used;
};
struct armemu_tlb {
    uint64_t epoch, hits, misses;
    uint32_t rr[TLB_SETS];
    struct tlb_ent ent[TLB_SETS][TLB_WAYS];
};
static int tlb_shift_of_level(int lvl) {
    return lvl == 3 ? 12 : lvl == 2 ? 21 : lvl == 1 ? 30 : 39;
}
static inline uint32_t tlb_index(uint64_t va) {
    return (uint32_t)(((va >> 12) * 0x9E3779B97F4A7C15ull) >> 21) &
           (TLB_SETS - 1);
}
static struct armemu_tlb *tlb_get(emu64 *e) {
    if (!e->tlb) {
        e->tlb = (struct armemu_tlb *)calloc(1, sizeof(struct armemu_tlb));
        if (e->tlb) e->tlb->epoch = 1;
    }
    return e->tlb;
}
/* 全失效：仅递增 epoch，旧条目自然不再匹配；不清理内存。 */
static void tlb_flush(emu64 *e) {
    struct armemu_tlb *t = e ? e->tlb : NULL;
    if (t) t->epoch++;
}
void armemu_tlb_stats(const emu64 *e, uint64_t *hits, uint64_t *misses,
                      uint64_t *epoch, uint32_t *pt_pages) {
    struct armemu_tlb *t = e ? e->tlb : NULL;
    if (hits) *hits = t ? t->hits : 0;
    if (misses) *misses = t ? t->misses : 0;
    if (epoch) *epoch = t ? t->epoch : 0;
    uint32_t n = 0;
    if (e && e->ptbm)
        for (uint32_t i = 0; i < e->ptbm_words; i++)
            n += (uint32_t)__builtin_popcountll(e->ptbm[i]);
    if (pt_pages) *pt_pages = n;
}
static void pt_mark(emu64 *e, uint64_t pa) {
    if (pa >= e->memsz) return;
    if (!e->ptbm) {
        e->ptbm_words = (uint32_t)((e->memsz >> 18) + 1);
        e->ptbm = (uint64_t *)calloc(e->ptbm_words, sizeof(uint64_t));
        if (!e->ptbm) return;
    }
    uint64_t pg = pa >> 12;
    if ((pg >> 6) < e->ptbm_words)
        e->ptbm[pg >> 6] |= 1ull << (pg & 63);
}
static inline int pt_test(const emu64 *e, uint64_t pa) {
    if (!e->ptbm || pa >= e->memsz) return 0;
    uint64_t pg = pa >> 12;
    return ((pg >> 6) < e->ptbm_words) &&
           ((e->ptbm[pg >> 6] >> (pg & 63)) & 1);
}
static int tlb_lookup(emu64 *e, uint64_t va, struct mmu_walk_info *wi) {
    struct armemu_tlb *t = e->tlb;
    if (!t) return -1;
    int dom = e->unpriv_access ? 1 : 0;
    uint32_t idx = tlb_index(va);
    struct tlb_ent *set = t->ent[idx];
    for (int w = 0; w < TLB_WAYS; w++) {
        struct tlb_ent *x = &set[w];
        if (!x->used || x->epoch != t->epoch || x->dom != dom) continue;
        uint64_t mask = (1ull << x->shift) - 1;
        if ((va & ~mask) != x->tag) continue;
        wi->pa = x->pa_base + (va & mask);   /* 块内偏移补回 */
        wi->leaf = x->leaf;
        wi->level = x->lvl;
        wi->use_hi = x->use_hi;
        wi->canonical = 1;
        wi->epd = 0;
        wi->fault = 0;
        t->hits++;
        return 0;
    }
    t->misses++;
    return -1;
}
static void tlb_insert(emu64 *e, uint64_t va, const struct mmu_walk_info *wi) {
    struct armemu_tlb *t = tlb_get(e);
    if (!t) return;
    int shift = tlb_shift_of_level(wi->level);
    uint64_t mask = (1ull << shift) - 1;
    uint32_t idx = tlb_index(va);
    struct tlb_ent *set = t->ent[idx];
    struct tlb_ent *slot = NULL;
    for (int w = 0; w < TLB_WAYS; w++)
        if (!set[w].used || set[w].epoch != t->epoch) { slot = &set[w]; break; }
    if (!slot) {
        uint32_t w = t->rr[idx]++ & (TLB_WAYS - 1);
        slot = &set[w];
    }
    slot->tag = va & ~mask;
    slot->pa_base = wi->pa & ~mask;
    slot->leaf = wi->leaf;
    slot->epoch = t->epoch;
    slot->shift = (uint8_t)shift;
    slot->lvl = (uint8_t)wi->level;
    slot->dom = e->unpriv_access ? 1 : 0;
    slot->use_hi = (uint8_t)wi->use_hi;
    slot->used = 1;
}
/* ---------- TCR_EL1 字段与 DFSC 编码（ARMv8-A VMSA） ----------
 * EPD0/1：对应半区翻译禁用（置 1 时该半区任何访问都翻译错误）。
 * TBI0/1：低/高半区分别忽略顶字节 VA[63:56]（Top Byte Ignore，MTE 依赖），
 *          以 bit55 作符号位规范化后再参与翻译。
 * DFSC：翻译/访问标志/权限错误 = 基址 + 架构级号（自顶向下 L0 起）。 */
#define ARMEMU_TCR_EPD0   (1ull << 7)
#define ARMEMU_TCR_EPD1   (1ull << 23)
#define ARMEMU_TCR_TBI0   (1ull << 37)
#define ARMEMU_TCR_TBI1   (1ull << 38)
#define ARMEMU_FSC_TRANSLATION(l) (0x04 + (l))
#define ARMEMU_FSC_ACCESS_FLAG(l) (0x08 + (l))
#define ARMEMU_FSC_PERMISSION(l)  (0x0C + (l))

/* TBI 选择：TBI0 管 TTBR0（低区），TBI1 管 TTBR1（高区）；启用时忽略顶字节
 * VA[63:56]，以 bit55 作符号位规范化地址。unpriv（LDTR/STTR）按 EL0 域用 TBI0。 */
static int mmu_regime_tbi(const emu64 *e, uint64_t va) {
    if (e->unpriv_access)
        return (int)((e->tcr_el1 >> 37) & 1);
    if ((va >> 55) & 1)
        return (int)((e->tcr_el1 >> 38) & 1);
    return (int)((e->tcr_el1 >> 37) & 1);
}

/* 翻译起始级（自顶向下编号）：4K granule 下级别数按 Linux 口径
 * ARM64_HW_PGTABLE_LEVELS(va)=(va-4)/9：VA_BITS 39→3 级（首级 shift 30）、
 * 48→4 级（shift 39）、30→2 级（shift 21）、16→1 级（shift 12）。
 * 波48 修复：旧实现只按「VA_BITS<=39 → 3 级，否则 4 级」二选一，对
 * VA_BITS<31 会多走一级（用永远为 0 的高位索引去解释根表），把硬件
 * 2 级/1 级页表的叶描述符误当块描述符或下级表，属确定性语义缺陷。
 * 本内核实测 T0SZ=T1SZ=25（VA_BITS=39）不受影响。TCR.TxSZ 未设置时
 * 保持旧 4 级行为。 */
static int mmu_top_level(uint64_t tcr, int use_hi) {
    uint64_t sz = use_hi ? ((tcr >> 16) & 0x3f) : (tcr & 0x3f);
    if (!sz) return 0;
    unsigned va = 64 - (unsigned)sz;
    int levels = (int)((va - 4) / 9);
    if (levels < 1) levels = 1;
    if (levels > 4) levels = 4;
    return 4 - levels;
}

/* 完整 stage1 遍历：低/高半规范判定（受 TBI 影响）、EPD、TTBR、逐级描述符。
 * 返回 0=成功（wi.pa/leaf/level 有效）；-1=fault（wi.fault/level 说明现场）。 */
static int mmu_walk_full(emu64 *e, uint64_t va, struct mmu_walk_info *wi,
                         uint64_t *tbl, int *ntbl, int maxtbl) {
    WSTAT(e);
    memset(wi, 0, sizeof *wi);
    wi->canonical = 1;
    uint64_t v = va;
    int tbi = mmu_regime_tbi(e, va);

    uint64_t t0sz = e->tcr_el1 & 0x3f;
    uint64_t t1sz = (e->tcr_el1 >> 16) & 0x3f;
    int use_hi;
    if (e->unpriv_access) {
        use_hi = 0;                   /* r50 D13：LDTR/STTR 走 EL0 域 */
    } else if (t0sz && t1sz) {
        /* 规范地址判定（在 TBI 规范化后进行）：顶 TxSZ 位全 0→TTBR0、
         * 全 1→TTBR1；否则非规范地址，翻译错误 L0。
         * TBI：先忽略顶字节 VA[63:56]（tag），以 bit55 符号扩展/清零。 */
        if (tbi)
            v = ((va >> 55) & 1) ? (va | 0xFF80000000000000ull)
                                : (va & 0x00FFFFFFFFFFFFFFull);
        int lo_ok = (v >> (64 - t0sz)) == 0;
        int hi_ok = (v >> (64 - t1sz)) == ((1ull << t1sz) - 1);
        if (lo_ok) use_hi = 0;
        else if (hi_ok) use_hi = 1;
        else {                        /* 非规范地址：翻译错误 L0 */
            wi->use_hi = 0;
            wi->canonical = 0;
            wi->fault = 1;
            wi->level = 0;
            WFSTAT(e);
            return -1;
        }
    } else {
        use_hi = (v >> 48) != 0;      /* TCR 未初始化（裸机测试）：旧行为 */
    }
    wi->use_hi = use_hi;

    /* EPD0/EPD1：该半区翻译禁用 → 翻译错误 L0（先于根表存在性判定） */
    if (use_hi ? (e->tcr_el1 & ARMEMU_TCR_EPD1) : (e->tcr_el1 & ARMEMU_TCR_EPD0)) {
        wi->fault = 1;
        wi->epd = 1;
        wi->level = 0;
        WFSTAT(e);
        return -1;
    }

    uint64_t root = use_hi ? e->ttbr1_el1 : e->ttbr0_el1;
    root &= 0xFFFFFFFFF000ull;         /* BADDR：bits[47:12]，4K 粒度 */
    if (!root) { wi->fault = 1; wi->level = 0; WFSTAT(e); return -1; }
    static const int shifts[4] = {39, 30, 21, 12};  /* 自顶向下各级索引移位 */
    int top = (t0sz && t1sz) ? mmu_top_level(e->tcr_el1, use_hi) : 0;
    uint64_t table = root;
    uint64_t leaf = 0;
    for (int lvl = top; lvl < 4; lvl++) {
        /* 波7d：记录访问过的表页 PA（供 JIT 标记 PTE 写入失效范围） */
        if (tbl && ntbl && *ntbl < maxtbl)
            tbl[(*ntbl)++] = table & ~4095ull;
        pt_mark(e, table);          /* 波36：页表页入位图，写命中即失效 TLB */
        uint64_t desc;
        uint64_t idx = (v >> shifts[lvl]) & 0x1FF;
        if (pa_read64(e, table + idx * 8, &desc)) { wi->fault = 1; wi->level = lvl; WFSTAT(e); return -1; }
        if (!(desc & 1)) { wi->fault = 1; wi->level = lvl; WFSTAT(e); return -1; }   /* 无效项 */
        if (lvl == 3 || !(desc & 2)) {     /* 叶子：页描述符或块描述符 */
            /* 块/页输出地址位宽 = 本级 shifts（顶层 39=512GB，…，3 级 12=4K） */
            int block_bits = shifts[lvl];
            uint64_t outmask = ~0ull << block_bits;
            /* PA 仅 bits 47:12（无 FEAT_LPA）；bits 51:48 是属性位（如 DBM），不得计入 PA */
            wi->pa = (desc & outmask & 0x0000FFFFFFFFFFFFull) | (v & ((1ull << block_bits) - 1));
            leaf = desc;
            wi->level = lvl;
            break;
        }
        table = desc & 0x0000FFFFFFFFF000ull;  /* 下级表 PA：bits 47:12 */
    }
    wi->leaf = leaf;
    return 0;
}

/* 兼容旧调用点的薄封装（JIT 取指、诊断工具）。 */
static int mmu_walk_core(emu64 *e, uint64_t va, uint64_t *pa_out,
                         uint64_t *desc_out, uint64_t *tbl, int *ntbl,
                         int maxtbl) {
    struct mmu_walk_info wi;
    if (mmu_walk_full(e, va, &wi, tbl, ntbl, maxtbl) != 0) return -1;
    *pa_out = wi.pa;
    if (desc_out) *desc_out = wi.leaf;
    return 0;
}

static int mmu_walk_leaf(emu64 *e, uint64_t va, uint64_t *pa_out, uint64_t *desc_out) {
    return mmu_walk_core(e, va, pa_out, desc_out, NULL, NULL, 0);
}

static int mmu_walk(emu64 *e, uint64_t va, uint64_t *pa_out) {
    return mmu_walk_leaf(e, va, pa_out, NULL);
}

/* 波36：带 TLB 的遍历。仅 M=1 时适用；命中直接回填 wi（含 leaf/level，
 * 权限检查与 FSC 语义与全表遍历一致），未命中回落全表遍历并插入缓存。 */
static int g_tlb_off;      /* 波47：ARMEMU_TLB_OFF=1 禁用翻译缓存（诊断） */
static int mmu_walk_cached(emu64 *e, uint64_t va, struct mmu_walk_info *wi) {
    if (!(e->sctlr_el1 & 1)) return -1;
    if (!g_tlb_off && tlb_lookup(e, va, wi) == 0) return 0;
    int rc = mmu_walk_full(e, va, wi, NULL, NULL, 0);
    if (rc == 0 && !g_tlb_off) tlb_insert(e, va, wi);
    return rc;
}
static void tlb_diag_cfg(void) {
    static int done;
    if (done) return;
    done = 1;
    g_tlb_off = getenv("ARMEMU_TLB_OFF") != NULL;
    if (g_tlb_off) fprintf(stderr, "[mmu] TLB cache DISABLED (wave47 diag)\n");
}

/* 遍历失败后的旧恒等/线性回落规则（原 mmu_boot_translate 下半段）。 */
static uint64_t mmu_legacy_translate(emu64 *e, uint64_t addr) {
    /* 内核链接 VA 基址 0xFFFF8000_0800_0000 对应 DRAM 基址 0x4000_0000（见 boot.c）。
     * 波11 L4b：ACK/GKI android14-6.1 内核的 TTBR1 线性映射基址是
     * 0xFFFFFFC0_0800_0000（ARM64 默认 48-bit VA 高位段，实测 literal
     * 0xffffffc009afae64 = stext），同样需要回落到 PA。 */
    if (addr >= 0xFFFF800008000000ull && addr < 0xFFFF800008000000ull + e->memsz)
        return addr - 0xFFFF800008000000ull + 0x40000000ull;
    if (addr >= 0xFFFFFFC008000000ull && addr < 0xFFFFFFC008000000ull + e->memsz)
        return addr - 0xFFFFFFC008000000ull + 0x40000000ull;
    if (addr >= 0xFFFF800000000000ull || addr >= 0xFFFFFFC000000000ull)
        addr &= 0x7FFFFFFFull;
    return addr;
}
static uint64_t mmu_boot_translate(emu64 *e, uint64_t addr) {
    if (e->sctlr_el1 & 1) {                /* MMU 已开：优先走客户机页表 */
        struct mmu_walk_info wi;
        if (mmu_walk_cached(e, addr, &wi) == 0) return wi.pa;
        /* 遍历失败：回落旧恒等规则（便于渐进排错），仍失败则按访存越界上报 */
    }
    return mmu_legacy_translate(e, addr);
}
/* 波32：独占监视器地址解析/设置（物理地址语义；遍历失败退回 VA）。 */
static int g_excl_en = -1;               /* ARMEMU_EXCL_MON 门控（默认开） */
static inline int excl_en(void) {
    if (g_excl_en < 0) {
        const char *s = getenv("ARMEMU_EXCL_MON");
        g_excl_en = s ? (atoi(s) != 0) : 1;   /* 默认启用；=0 关闭 */
    }
    return g_excl_en;
}
static inline uint64_t excl_pa(emu64 *e, uint64_t va) {
    if (e->sctlr_el1 & 1) {
        struct mmu_walk_info wi;
        if (mmu_walk_cached(e, va, &wi) == 0)   /* 波36：原子监视器走 TLB */
            return wi.pa;
    }
    return va;
}
static inline void excl_set(emu64 *e, uint64_t va, uint32_t size) {
    if (!excl_en()) return;
    e->excl_addr = excl_pa(e, va);
    e->excl_size = size;
    e->excl_valid = 1;
}

/* AP[2:1]（leaf 描述符 bit7/bit6）权限判定：
 *   AP[1]=0 → EL0/unpriv 不可访问；AP[2]=1 → 该页对所有 EL 只读（写拒绝）。
 * PAN/PSTATE、表描述符 APTable/XNTable 继承本波未建模（见文档风险节）。 */
static int mmu_perm_check(const emu64 *e, const struct mmu_walk_info *wi,
                          int is_write, int *fsc) {
    int el0_style = ((e->el & 3) == 0) || e->unpriv_access;
    uint64_t leaf = wi->leaf;
    int deny = 0;
    if (el0_style) {
        if (!(leaf & (1ull << 6))) deny = 1;              /* AP[1]=0 */
        else if (is_write && (leaf & (1ull << 7))) deny = 1; /* AP[2] RO */
    } else {
        /* EL1+：AP[2]=1 禁止写（含内核自身 RO 映射）；读不受 AP[1] 限制。 */
        if (is_write && (leaf & (1ull << 7))) deny = 1;
    }
    if (deny) *fsc = ARMEMU_FSC_PERMISSION(wi->level);
    return !deny;
}

/* 波25：AT（Address Translate）stage1 翻译。编码：op0=01、L=0、CRn=0111、
 * CRm=1000；op1 选 EL/域、op2 选方向（clang 实测：S1E1R=0xD5087800|Rt、
 * S1E1W=+0x20、S1E0R=+0x40、S1E0W=+0x60；EL2/S12/EL3 变体同理）。
 * 结果写 PAR_EL1：成功 F=0 且 PA[47:12] 有效；失败 F=1 | FST<<1，FST 取
 * 与数据中止注入同口径的 DFSC（translation(level)；非规范/EPD/缺根为 L0）。
 * 内核 is_spurious_el1_translation_fault() 正是靠该结果区分伪故障与真实
 * translation fault——缺失时 PAR 恒 0（F=0）→ 全部误判伪故障 → WARN 后
 * return 重放 → 活锁。 */
static uint64_t rd_r(const emu64 *e, int r);   /* 定义在异常注入区，前向声明 */

static int at_stage1(emu64 *e, uint32_t insn) {
    if (((insn >> 19) & 0x3) != 1 || ((insn >> 21) & 1)) return 0;
    if (((insn >> 12) & 0xF) != 7 || ((insn >> 8) & 0xF) != 8) return 0;
    uint32_t op1 = (insn >> 16) & 7;
    uint32_t op2 = (insn >> 5) & 7;
    int known;
    switch (op1) {
        case 0: known = (op2 <= 3); break;                  /* EL1/EL0 */
        case 4: known = (op2 <= 1) || (op2 >= 4 && op2 <= 7); break; /* EL2+S12 */
        case 6: known = (op2 <= 1); break;                  /* EL3 */
        default: known = 0; break;
    }
    if (!known) return 0;
    uint64_t va = rd_r(e, insn & 31);
    uint64_t par;
    if (!(e->sctlr_el1 & 1)) {
        /* MMU 关：stage1 禁用 → 恒等映射（该内核路径只在 M=1 下触达）。 */
        par = va;
    } else {
        struct mmu_walk_info wi;
        if (mmu_walk_full(e, va, &wi, NULL, NULL, 0) == 0) {
            par = wi.pa & 0x0000FFFFFFFFFFFFull;   /* F=0 */
        } else {
            int fsc = ARMEMU_FSC_TRANSLATION(wi.level);
            if (!wi.canonical || wi.epd) fsc = ARMEMU_FSC_TRANSLATION(0);
            par = 1ull | ((uint64_t)(fsc & 0x3Fu) << 1);
        }
    }
    e->par_el1 = par;
    return 1;
}

/* 中止现场的安全读：只做页表遍历 + 直读 RAM，绝不注入新的数据中止
 * （abort_note 在异常路径上被调用，递归 mem_read 会覆盖 FAR/ESR/
 * exc_injected，破坏当前异常状态）。 */
static int abort_safe_read(emu64 *e, uint64_t va, int bytes, uint64_t *out) {
    if (bytes <= 0 || bytes > 8) return -1;
    uint64_t pa = va;
    if (e->sctlr_el1 & 1) {
        struct mmu_walk_info wi;
        if (mmu_walk_full(e, va, &wi, NULL, NULL, 0) != 0) return -1;
        pa = wi.pa;
    }
    if (pa + (uint64_t)bytes > e->memsz) return -1;
    uint64_t v = 0;
    for (int i = 0; i < bytes; i++) v |= (uint64_t)e->mem[pa + i] << (8 * i);
    *out = v;
    return 0;
}

static int armemu_abort_note_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("ARMEMU_ABORT_NOTE") ? 1 : 0;
    return on;
}

/* 波32：内核态非规范 FAR 数据中止第一现场扩展——除标准 Oops 寄存器外，
 * 补充 tpidr_el1 与「kmem_cache->cpu_slab 槽位 VA + freelist 现值」，
 * 用于把 runG/runB/runD 类 freelist 污染精确落到可监视地址。 */
static void abort_note(emu64 *e, uint64_t va) {
    static int depth = 0;
    if (depth) return;
    if (!(e->el & 3)) return;                 /* 仅内核态 */
    uint64_t top = va >> 48;
    if (top == 0 || top == 0xffffULL) return; /* 规范地址不记 */
    /* 只关心 kmem_cache_alloc / kmem_cache_alloc_bulk 的取指现场：
     * 按本 ACK 内核符号表硬编码函数区间（诊断用，随内核版本失效）。 */
    uint64_t epc = e->elr_el[e->el & 3];
    int in_alloc = (epc >= 0xffffffc00835c5c4ull &&
                    epc <= 0xffffffc00835c8d4ull);
    int in_bulk  = (epc >= 0xffffffc00835e3ccull &&
                    epc <= 0xffffffc00835e6f4ull);
    if (!in_alloc && !in_bulk) return;
    depth = 1;
    /* s 在 alloc 中可能是 x0/x20/x22（x21 被 csel 占用），bulk 中为 x21；
     * 逐个候选尝试读取 s->cpu_slab 偏移并解析槽位。 */
    uint64_t cands[4] = { e->x[0], e->x[20], e->x[21], e->x[22] };
    fprintf(stderr,
            "[abort-note] epc=%llx el=%d far=%llx esr=%llx tpidr=%llx\n",
            (unsigned long long)epc, (int)(e->el & 3),
            (unsigned long long)va, (unsigned long long)e->esr_el1,
            (unsigned long long)e->tpidr_el1);
    for (int i = 0; i < 4; i++) {
        uint64_t s = cands[i];
        if ((s >> 48) != 0xffffULL) continue;
        uint64_t off = 0, fl = 0, c = 0;
        if (abort_safe_read(e, s, 8, &off) != 0) continue;
        c = e->tpidr_el1 + off;
        if (c) abort_safe_read(e, c, 8, &fl);
        fprintf(stderr,
                "[abort-note] cand%d s=%llx off=%llx cpu_slab=%llx freelist=%llx\n",
                i, (unsigned long long)s, (unsigned long long)off,
                (unsigned long long)c, (unsigned long long)fl);
    }
    fprintf(stderr,
            "[abort-note] x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx "
            "x6=%llx x7=%llx x8=%llx x9=%llx x10=%llx x11=%llx x12=%llx "
            "x13=%llx x14=%llx x15=%llx x16=%llx x17=%llx x18=%llx "
            "x19=%llx x20=%llx x22=%llx x23=%llx x24=%llx x25=%llx "
            "x26=%llx x27=%llx x28=%llx x29=%llx x30=%llx\n",
            (unsigned long long)e->x[0], (unsigned long long)e->x[1],
            (unsigned long long)e->x[2], (unsigned long long)e->x[3],
            (unsigned long long)e->x[4], (unsigned long long)e->x[5],
            (unsigned long long)e->x[6], (unsigned long long)e->x[7],
            (unsigned long long)e->x[8], (unsigned long long)e->x[9],
            (unsigned long long)e->x[10], (unsigned long long)e->x[11],
            (unsigned long long)e->x[12], (unsigned long long)e->x[13],
            (unsigned long long)e->x[14], (unsigned long long)e->x[15],
            (unsigned long long)e->x[16], (unsigned long long)e->x[17],
            (unsigned long long)e->x[18], (unsigned long long)e->x[19],
            (unsigned long long)e->x[20], (unsigned long long)e->x[22],
            (unsigned long long)e->x[23], (unsigned long long)e->x[24],
            (unsigned long long)e->x[25], (unsigned long long)e->x[26],
            (unsigned long long)e->x[27], (unsigned long long)e->x[28],
            (unsigned long long)e->x[29], (unsigned long long)e->x[30]);
    depth = 0;
}

/* ---------- 波33：EL0 重复故障点监视器 ----------
 * 用途：抓「同一用户态 PC 在短时间内反复注入同步中止」的崩溃循环现场
 * （Android userspace SIGSEGV 每 ~5s 复发的形态）。按需分页的首末次
 * fault 每个 PC 通常只出现一次；同一 PC 在短间隔内重复命中即高度可疑。
 * 直接映射哈希（8192 桶），记录首现场寄存器/编码，第二次命中打印。
 * 默认关闭：ARMEMU_UFAULT_REPEAT=1；间隔上限 ARMEMU_UFAULT_GAP（默认 5e8
 * 周期≈9s@54.5MHz），命中上限 ARMEMU_UFAULT_MAX（默认 64）。 */
#define ARMEMU_UF_HASH 8192
struct armemu_uf_rec {
    uint64_t pc, far, cyc0, cyc1, insn0, esr0;
    uint64_t x0, x1, x2, x3, x8, x29, x30;
    uint32_t cnt;
};
static struct armemu_uf_rec *g_uf;
static int g_uf_on;
static uint64_t g_uf_gap = 500000000ull;
static long g_uf_max = 64, g_uf_hits;
static int g_uf_log;
static long g_uf_log_max = 200000, g_uf_logg;
static void uf_cfg(void) {
    static int done;
    if (done) return;
    done = 1;
    g_uf_on = getenv("ARMEMU_UFAULT_REPEAT") != NULL;
    g_uf_log = getenv("ARMEMU_UFAULT_LOG") != NULL;
    if (g_uf_log) {
        const char *l = getenv("ARMEMU_UFAULT_MAXLOG");
        if (l) { long v = atol(l); if (v > 0) g_uf_log_max = v; }
        fprintf(stderr, "[ufault] log on max=%ld\n", g_uf_log_max);
    }
    if (!g_uf_on && !g_uf_log) return;
    const char *g = getenv("ARMEMU_UFAULT_GAP");
    if (g) { unsigned long long v = strtoull(g, NULL, 0); if (v) g_uf_gap = v; }
    const char *m = getenv("ARMEMU_UFAULT_MAX");
    if (m) { long v = atol(m); if (v > 0) g_uf_max = v; }
    g_uf = calloc(ARMEMU_UF_HASH, sizeof *g_uf);
    fprintf(stderr, "[ufault] repeat-monitor on gap=%llu max=%ld hash=%d\n",
            (unsigned long long)g_uf_gap, g_uf_max, ARMEMU_UF_HASH);
}
static inline uint32_t uf_hash(uint64_t pc) {
    uint64_t h = pc * 11400714819323198485ull;
    return (uint32_t)((h >> 32) & (ARMEMU_UF_HASH - 1));
}

/* 环形记录：默认关闭，ARMEMU_UFAULT_RING=N 分配 N 条；execve 路径含
 * ARMEMU_UFAULT_DUMP_ON（默认 crash_dump）时打印最近 K 条，把「崩溃转储
 * 时刻前最后一批用户态中止」与具体 crash 对齐，避免全量日志撑爆磁盘。 */
/* ---------- 波33：ELF 装载基址跟踪 ----------
 * 目的：把「崩溃进程的用户态 PC」映射到具体可执行文件。execve 路径含
 * ARMEMU_TRACK_BASE 子串时，记录该次 execve 返回 EL0 的第一条指令 PC，
 * 减去 ELF 入口偏移（ARMEMU_TRACK_ENTRY）即得装载基址；随后落在
 * [base, base+ARMEMU_TRACK_SIZE) 的 abort PC 标记 bh=1，用于从并发
 * 中止流中筛出目标进程自身的指令地址。仅诊断用，默认关闭。 */
#define ARMEMU_BASE_MAX 8
static int g_base_on, g_base_wait;
static char g_base_sub[64];
static uint64_t g_base_entry, g_base_size, g_base_addr[ARMEMU_BASE_MAX];
static int g_base_n;
static void base_cfg(void) {
    const char *s = getenv("ARMEMU_TRACK_BASE");
    if (!s || !*s) return;
    snprintf(g_base_sub, sizeof g_base_sub, "%s", s);
    const char *en = getenv("ARMEMU_TRACK_ENTRY");
    const char *sz = getenv("ARMEMU_TRACK_SIZE");
    g_base_entry = en ? strtoull(en, NULL, 0) : 0;
    g_base_size = sz ? strtoull(sz, NULL, 0) : 0;
    g_base_on = 1;
    fprintf(stderr, "[base] track='%s' entry=%llx size=%llx\n",
            g_base_sub, (unsigned long long)g_base_entry,
            (unsigned long long)g_base_size);
}
static void base_exec(const char *path) {
    if (g_base_on && path && strstr(path, g_base_sub)) g_base_wait = 1;
}
static int base_hit(uint64_t pc) {
    if (!g_base_on) return 0;
    for (int i = 0; i < g_base_n; i++)
        if (pc >= g_base_addr[i] && pc < g_base_addr[i] + g_base_size) return 1;
    return 0;
}
static inline void base_step(emu64 *e) {
    if (!g_base_wait || (e->el & 3)) return;
    g_base_wait = 0;
    uint64_t b = e->pc - g_base_entry;
    if (g_base_n < ARMEMU_BASE_MAX) g_base_addr[g_base_n++] = b;
    fprintf(stderr, "[base] %s base=%llx pc=%llx cyc=%llu\n", g_base_sub,
            (unsigned long long)b, (unsigned long long)e->pc,
            (unsigned long long)e->cycles);
}

struct armemu_uf_ring_rec {
    uint64_t cyc, pc, far, esr, x30, sp, x0, x1, x2, x3;
    uint32_t insn;
    uint8_t  kind;   /* 0=数据中止 1=指令中止 */
    uint8_t  bh;     /* PC 命中被跟踪 ELF 文本区间 */
    int8_t   fsc;    /* ESR DFSC 低 6 位；-1=未知 */
    uint64_t tid;    /* TPIDR_EL1（当前 task_struct，线程归属） */
};
static struct armemu_uf_ring_rec *g_ur;
static uint32_t g_ur_n, g_ur_head, g_ur_cnt;
static long g_ur_dump_k = 32;
/* 时间窗日志：ARMEMU_UFAULT_WIN_LO/HI（cycle）内的 EL0 中止全量打印，
 * 用于在已知崩溃时刻附近做全事件审计。 */
static uint64_t g_ur_lo, g_ur_hi;
static long g_ur_win_max = 200000, g_ur_win_n;
static int g_ur_walk;      /* 波47：中止记录附带页表描述符快照 */
static void ur_cfg(void) {
    static int done;
    if (done) return;
    done = 1;
    const char *n = getenv("ARMEMU_UFAULT_RING");
    if (!n) return;
    long v = atol(n);
    if (v <= 0) return;
    if (v > (1 << 18)) v = 1 << 18;
    g_ur = calloc((size_t)v, sizeof *g_ur);
    if (!g_ur) return;
    g_ur_n = (uint32_t)v;
    const char *k = getenv("ARMEMU_UFAULT_DUMP_K");
    if (k) { long kk = atol(k); if (kk > 0 && kk <= 256) g_ur_dump_k = kk; }
    const char *lo = getenv("ARMEMU_UFAULT_WIN_LO");
    const char *hi = getenv("ARMEMU_UFAULT_WIN_HI");
    if (lo) g_ur_lo = strtoull(lo, NULL, 0);
    if (hi) g_ur_hi = strtoull(hi, NULL, 0);
    const char *wm = getenv("ARMEMU_UFAULT_WIN_MAX");
    if (wm) { long vv = atol(wm); if (vv > 0) g_ur_win_max = vv; }
    /* 波47：中止记录附带页表描述符快照（默认关闭；dump 时按条回读） */
    g_ur_walk = getenv("ARMEMU_UFAULT_WALK") != NULL;
    fprintf(stderr, "[ufault-ring] cap=%u dump_k=%ld win=%llu..%llu wmax=%ld walk=%d\n",
            g_ur_n, g_ur_dump_k, (unsigned long long)g_ur_lo,
            (unsigned long long)g_ur_hi, g_ur_win_max, g_ur_walk);
}
static inline void ur_push(emu64 *e, uint64_t va, uint32_t insn, uint64_t esr,
                           int kind, int fsc) {
    ur_cfg();
    if (!g_ur) return;
    struct armemu_uf_ring_rec *r = &g_ur[g_ur_head];
    r->cyc = e->cycles; r->pc = e->pc; r->far = va; r->esr = esr;
    r->insn = insn; r->x30 = e->x[30]; r->sp = e->sp[e->el & 3];
    r->x0 = e->x[0]; r->x1 = e->x[1]; r->x2 = e->x[2]; r->x3 = e->x[3];
    r->kind = (uint8_t)kind; r->fsc = (int8_t)fsc;
    r->bh = (uint8_t)base_hit(e->pc);
    r->tid = e->tpidr_el1;
    g_ur_head = (g_ur_head + 1) % g_ur_n;
    if (g_ur_cnt < g_ur_n) g_ur_cnt++;
}
/* 波47：故障 VA 的原始页表描述符快照（区分「翻译/权限/非规范」与具体缺哪一级）。 */
static int ur_desc_of(emu64 *e, uint64_t va, uint64_t desc[4], int *n,
                      int *fault, int *lvl) {
    struct mmu_walk_info wi;
    for (int i = 0; i < 4; i++) desc[i] = 0;
    if (mmu_walk_full(e, va, &wi, NULL, NULL, 0) != 0) {
        *fault = 1; *lvl = wi.level; *n = 0;
        return -1;
    }
    uint64_t table = (wi.use_hi ? e->ttbr1_el1 : e->ttbr0_el1) & 0xFFFFFFFFF000ull;
    uint64_t t0sz = e->tcr_el1 & 0x3f, t1sz = (e->tcr_el1 >> 16) & 0x3f;
    int top = (t0sz && t1sz) ? mmu_top_level(e->tcr_el1, wi.use_hi) : 0;
    uint64_t v = va;
    if (mmu_regime_tbi(e, va))
        v = ((va >> 55) & 1) ? (va | 0xFF80000000000000ull)
                             : (va & 0x00FFFFFFFFFFFFFFull);
    static const int shifts[4] = {39, 30, 21, 12};
    int m = 0;
    for (int l = top; l < 4 && m < 4; l++, m++) {
        if (pa_read64(e, table + ((v >> shifts[l]) & 0x1FF) * 8, &desc[m]))
            break;
        if (!(desc[m] & 1)) break;
        if (l == 3 || !(desc[m] & 2)) break;
        table = desc[m] & 0x0000FFFFFFFFF000ull;
    }
    *n = m; *fault = 0; *lvl = wi.level;
    return 0;
}
static emu64 *g_ur_e;      /* 最近一次中止现场（供 dump 时回读页表描述符） */
static void ur_dump(const char *tag) {
    if (!g_ur || !g_ur_cnt) return;
    uint32_t k = (uint32_t)g_ur_dump_k;
    if (k > g_ur_cnt) k = g_ur_cnt;
    uint32_t start = (g_ur_head + g_ur_n - k) % g_ur_n;
    fprintf(stderr, "[ufault-dump] %s cnt=%u k=%u\n", tag, g_ur_cnt, k);
    long walk_n = 0;
    for (uint32_t i = 0; i < k; i++) {
        const struct armemu_uf_ring_rec *r = &g_ur[(start + i) % g_ur_n];
        fprintf(stderr,
                "[urd] cyc=%llu pc=%llx far=%llx esr=%llx insn=%08x "
                "k=%u fsc=%d bh=%u tid=%llx x30=%llx sp=%llx "
                "x0=%llx x1=%llx x2=%llx x3=%llx\n",
                (unsigned long long)r->cyc, (unsigned long long)r->pc,
                (unsigned long long)r->far, (unsigned long long)r->esr,
                r->insn, (unsigned)r->kind, (int)r->fsc, (unsigned)r->bh,
                (unsigned long long)r->tid,
                (unsigned long long)r->x30,
                (unsigned long long)r->sp, (unsigned long long)r->x0,
                (unsigned long long)r->x1, (unsigned long long)r->x2,
                (unsigned long long)r->x3);
        if (g_ur_walk && g_ur_e && walk_n < 64 && r->far) {
            walk_n++;
            uint64_t desc[4]; int n = 0, fault = 0, lvl = 0;
            ur_desc_of(g_ur_e, r->far, desc, &n, &fault, &lvl);
            fprintf(stderr, "[urwalk] far=%llx fault=%d lvl=%d n=%d "
                    "d0=%llx d1=%llx d2=%llx d3=%llx\n",
                    (unsigned long long)r->far, fault, lvl, n,
                    (unsigned long long)desc[0], (unsigned long long)desc[1],
                    (unsigned long long)desc[2], (unsigned long long)desc[3]);
        }
    }
}
static inline void ur_window_log(emu64 *e, uint64_t va, uint32_t insn,
                                 uint64_t esr, int kind, int fsc) {
    (void)esr;
    if (!g_ur || !g_ur_hi || e->cycles < g_ur_lo || e->cycles > g_ur_hi) return;
    if (g_ur_win_n >= g_ur_win_max) return;
    g_ur_win_n++;
    fprintf(stderr,
            "[ufw] cyc=%llu pc=%llx far=%llx insn=%08x k=%u fsc=%d "
            "bh=%u tid=%llx x30=%llx sp=%llx x0=%llx x1=%llx x2=%llx x3=%llx\n",
            (unsigned long long)e->cycles, (unsigned long long)e->pc,
            (unsigned long long)va, insn, (unsigned)kind, fsc,
            (unsigned)base_hit(e->pc), (unsigned long long)e->tpidr_el1,
            (unsigned long long)e->x[30], (unsigned long long)e->sp[e->el & 3],
            (unsigned long long)e->x[0], (unsigned long long)e->x[1],
            (unsigned long long)e->x[2], (unsigned long long)e->x[3]);
}
static void vh_dump(const char *tag);   /* 波47：定义在后，execve 导出复用 */
/* 在 execve 路径命中目标子串时导出环形现场（内核/调用方需在 EL0 SVC 处调用）。 */
static void ur_exec_watch(const char *path) {
    ur_cfg();
    if (!g_ur) return;
    const char *pat = getenv("ARMEMU_UFAULT_DUMP_ON");
    if (!pat) pat = "crash_dump";
    if (path && strstr(path, pat)) {
        ur_dump(path);
        vh_dump(path);      /* 波47：崩溃转储前最后一批寄存器写历史 */
    }
}

/* ---------- 波47：寄存器写历史（值溯源探针，默认关闭） ----------
 * 目的：抓 LinkMethods 野指针的「指令级来源链」——对指定寄存器的每次写入
 * （含 load 目标、运算结果）记录 pc/insn/value，环形保存最近 N 条。
 * 关键设计：**按线程分环**。崩溃线程在故障后即停止执行，若共用全局环，
 * 随后内核/其它线程的大量写会迅速冲刷掉故障前最后几条关键写；按 TPIDR_EL1
 * （current task_struct）分环后，崩溃线程的尾段历史不受他人影响，可在
 * execve(crash_dump) 时精确导出。
 * 门控：ARMEMU_VALHIST_REGS="9,10,11"；ARMEMU_VALHIST_RING=N（每线程，
 *      默认 4096）；可选 ARMEMU_VALHIST_LO/HI 按 cycle 窗口过滤。
 *      execve 命中 ARMEMU_UFAULT_DUMP_ON 时随中止环一起导出全部线程尾段。 */
#define ARMEMU_VH_THREADS 96
struct armemu_vh_rec {
    uint64_t cyc, pc, val;
    uint32_t insn;
    int8_t   reg;
};
struct armemu_vh_thr {
    uint64_t tid;
    uint32_t head, cnt;
    struct armemu_vh_rec *ring;
};
static struct armemu_vh_thr g_vh_thr[ARMEMU_VH_THREADS];
static int g_vh_on, g_vh_nthr, g_vh_last = -1;
static uint8_t g_vh_reg_on[31];
static uint64_t g_vh_lo, g_vh_hi;
static uint32_t g_vh_per_thread;
static long g_vh_dump_k = 512;
static void vh_cfg(void) {
    static int done;
    if (done) return;
    done = 1;
    const char *s = getenv("ARMEMU_VALHIST_REGS");
    if (!s || !*s) return;
    long per = 4096;
    const char *r = getenv("ARMEMU_VALHIST_RING");
    if (r) { long v = atol(r); if (v > 0 && v <= (1 << 16)) per = v; }
    const char *k = getenv("ARMEMU_VALHIST_DUMP_K");
    if (k) { long v = atol(k); if (v > 0 && v <= 4096) g_vh_dump_k = v; }
    const char *lo = getenv("ARMEMU_VALHIST_LO");
    const char *hi = getenv("ARMEMU_VALHIST_HI");
    if (lo) g_vh_lo = strtoull(lo, NULL, 0);
    if (hi) g_vh_hi = strtoull(hi, NULL, 0);
    const char *p = s;
    while (*p) {
        char *end;
        long v = strtol(p, &end, 10);
        if (end == p) break;
        if (v >= 0 && v <= 30) g_vh_reg_on[v] = 1;
        p = (*end == ',') ? end + 1 : end;
    }
    g_vh_per_thread = (uint32_t)per;
    g_vh_on = 1;
    fprintf(stderr, "[valhist] regs='%s' per_thread=%u win=%llu..%llu k=%ld\n",
            s, g_vh_per_thread, (unsigned long long)g_vh_lo,
            (unsigned long long)g_vh_hi, g_vh_dump_k);
}
static struct armemu_vh_thr *vh_slot(const emu64 *e) {
    /* ART 用 TPIDR_EL0 作 Thread*（libart 热路径 mrs x?, tpidr_el0），它才是
     * 真正 per-thread 身份；TPIDR_EL1/TPIDRRO_EL0 实测在本模型里不随线程切换。 */
    uint64_t tid = e->tpidr_el0 ? e->tpidr_el0 :
                   (e->tpidrro_el0 ? e->tpidrro_el0 : e->tpidr_el1);
    if (g_vh_last >= 0 && g_vh_last < g_vh_nthr &&
        g_vh_thr[g_vh_last].tid == tid && g_vh_thr[g_vh_last].ring)
        return &g_vh_thr[g_vh_last];
    for (int i = 0; i < g_vh_nthr; i++)
        if (g_vh_thr[i].tid == tid && g_vh_thr[i].ring) {
            g_vh_last = i;
            return &g_vh_thr[i];
        }
    if (g_vh_nthr >= ARMEMU_VH_THREADS) return NULL;
    int i = g_vh_nthr++;
    g_vh_thr[i].tid = tid;
    g_vh_thr[i].head = g_vh_thr[i].cnt = 0;
    g_vh_thr[i].ring = calloc(g_vh_per_thread, sizeof(struct armemu_vh_rec));
    if (!g_vh_thr[i].ring) { g_vh_nthr--; return NULL; }
    g_vh_last = i;
    return &g_vh_thr[i];
}
static inline void vh_push(const emu64 *e, int r, uint64_t v) {
    if (!g_vh_on) return;
    if (r < 0 || r > 30 || !g_vh_reg_on[r]) return;
    if (g_vh_hi && (e->cycles < g_vh_lo || e->cycles > g_vh_hi)) return;
    struct armemu_vh_thr *t = vh_slot(e);
    if (!t || !t->ring) return;
    struct armemu_vh_rec *x = &t->ring[t->head];
    x->cyc = e->cycles; x->pc = e->pc; x->val = v;
    x->insn = e->cur_insn; x->reg = (int8_t)r;
    t->head = (t->head + 1) % g_vh_per_thread;
    if (t->cnt < g_vh_per_thread) t->cnt++;
}
static void vh_dump(const char *tag) {
    if (!g_vh_on) return;
    fprintf(stderr, "[valhist-dump] %s threads=%d k=%ld\n", tag, g_vh_nthr,
            g_vh_dump_k);
    for (int i = 0; i < g_vh_nthr; i++) {
        struct armemu_vh_thr *t = &g_vh_thr[i];
        if (!t->ring || !t->cnt) continue;
        uint32_t k = (uint32_t)g_vh_dump_k;
        if (k > t->cnt) k = t->cnt;
        uint32_t start = (t->head + g_vh_per_thread - k) % g_vh_per_thread;
        fprintf(stderr, "[vhd-t] tid=%llx cnt=%u k=%u\n",
                (unsigned long long)t->tid, t->cnt, k);
        for (uint32_t j = 0; j < k; j++) {
            const struct armemu_vh_rec *x = &t->ring[(start + j) % g_vh_per_thread];
            fprintf(stderr,
                    "[vhd] cyc=%llu pc=%llx insn=%08x reg=%d val=%llx\n",
                    (unsigned long long)x->cyc, (unsigned long long)x->pc,
                    x->insn, (int)x->reg, (unsigned long long)x->val);
        }
    }
}
/* ---------- 波47：按 FAR 值触发「全寄存器 + 相关内存」第一现场转储 ----------
 * 已知野指针 FAR（如 0xdfaf3e70）时，命中即打印全部寄存器与若干寄存器指向的
 * 内存（各 0x80 字节），用于判断该值是「被写坏」还是「本来如此但缺解压缩」。
 * 门控：ARMEMU_UFAULT_DUMP_FAR=0xdfaf3e70[,v2...]；默认关闭。 */
static uint64_t g_ufd_fars[4];
static int g_ufd_n;
static long g_ufd_max = 8, g_ufd_cnt;
/* 波49：ARMEMU_UFAULT_DUMP_VA="0xVA:字数[,..]"，在 FAR 命中时按 VA 转储
 * （含叶描述符），用于抓取 class->methods_ 数组/类对象本体。 */
static uint64_t g_ufd_xva[8];
static int g_ufd_xnq[8], g_ufd_xn;
static void ufd_cfg(void) {
    static int done;
    if (done) return;
    done = 1;
    const char *s = getenv("ARMEMU_UFAULT_DUMP_FAR");
    if (!s || !*s) return;
    const char *mx = getenv("ARMEMU_UFAULT_DUMP_MAX");
    if (mx) { long v = atol(mx); if (v > 0) g_ufd_max = v; }
    const char *p = s;
    while (*p && g_ufd_n < 4) {
        char *end;
        unsigned long long v = strtoull(p, &end, 0);
        if (end == p) break;
        g_ufd_fars[g_ufd_n++] = v;
        p = (*end == ',') ? end + 1 : end;
    }
    const char *xv = getenv("ARMEMU_UFAULT_DUMP_VA");
    if (xv) {
        const char *q = xv;
        while (*q && g_ufd_xn < 8) {
            char *end;
            unsigned long long a = strtoull(q, &end, 0);
            int n = 16;
            if (end == q) break;
            if (*end == ':') {
                char *e2;
                long v = strtol(end + 1, &e2, 0);
                if (v > 0 && v <= 256) n = (int)v;
                end = (*e2 == ',') ? e2 + 1 : e2;
            } else if (*end == ',') {
                end++;
            }
            g_ufd_xva[g_ufd_xn] = a;
            g_ufd_xnq[g_ufd_xn] = n;
            g_ufd_xn++;
            q = end;
        }
    }
    fprintf(stderr, "[ufd] nfar=%d max=%ld nva=%d\n", g_ufd_n, g_ufd_max,
            g_ufd_xn);
}
static void ufd_mem_n(emu64 *e, uint64_t va, int nq) {
    for (int i = 0; i < nq; i++) {
        struct mmu_walk_info wi;
        if (mmu_walk_full(e, va + (uint64_t)i * 8, &wi, NULL, NULL, 0) != 0) {
            fprintf(stderr, "[ufd-x] va=%llx walk-fail@%d\n",
                    (unsigned long long)(va + (uint64_t)i * 8), i);
            return;
        }
        uint64_t q;
        if (pa_read64(e, wi.pa, &q)) {
            fprintf(stderr, "[ufd-x] va=%llx pa-fail@%d\n",
                    (unsigned long long)(va + (uint64_t)i * 8), i);
            return;
        }
        fprintf(stderr,
                "[ufd-x] va=%llx i=%d pa=%llx leaf=%llx q=%llx\n",
                (unsigned long long)(va + (uint64_t)i * 8), i,
                (unsigned long long)wi.pa, (unsigned long long)wi.leaf,
                (unsigned long long)q);
    }
}
static void ufd_mem(emu64 *e, uint64_t va) {
    for (int i = 0; i < 16; i++) {
        struct mmu_walk_info wi;
        if (mmu_walk_full(e, va + i * 8, &wi, NULL, NULL, 0) != 0) {
            fprintf(stderr, "[ufd-mem] va=%llx walk-fail@%d\n",
                    (unsigned long long)va, i);
            return;
        }
        uint64_t q;
        if (pa_read64(e, wi.pa, &q)) {
            fprintf(stderr, "[ufd-mem] va=%llx pa-fail@%d\n",
                    (unsigned long long)va, i);
            return;
        }
        fprintf(stderr, "[ufd-mem] va=%llx i=%d pa=%llx q=%llx\n",
                (unsigned long long)(va + i * 8), i,
                (unsigned long long)wi.pa, (unsigned long long)q);
    }
}
static void ufd_dump(emu64 *e, uint64_t va, uint32_t insn) {
    if (g_ufd_cnt >= g_ufd_max) return;
    g_ufd_cnt++;
    fprintf(stderr,
            "[ufd] cyc=%llu pc=%llx far=%llx insn=%08x el=%d "
            "x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx x6=%llx x7=%llx "
            "x8=%llx x9=%llx x10=%llx x11=%llx x12=%llx x13=%llx x14=%llx "
            "x15=%llx x16=%llx x17=%llx x18=%llx x19=%llx x20=%llx x21=%llx "
            "x22=%llx x23=%llx x24=%llx x25=%llx x26=%llx x27=%llx x28=%llx "
            "x29=%llx x30=%llx sp=%llx\n",
            (unsigned long long)e->cycles, (unsigned long long)e->pc,
            (unsigned long long)va, insn, (int)(e->el & 3),
            (unsigned long long)e->x[0], (unsigned long long)e->x[1],
            (unsigned long long)e->x[2], (unsigned long long)e->x[3],
            (unsigned long long)e->x[4], (unsigned long long)e->x[5],
            (unsigned long long)e->x[6], (unsigned long long)e->x[7],
            (unsigned long long)e->x[8], (unsigned long long)e->x[9],
            (unsigned long long)e->x[10], (unsigned long long)e->x[11],
            (unsigned long long)e->x[12], (unsigned long long)e->x[13],
            (unsigned long long)e->x[14], (unsigned long long)e->x[15],
            (unsigned long long)e->x[16], (unsigned long long)e->x[17],
            (unsigned long long)e->x[18], (unsigned long long)e->x[19],
            (unsigned long long)e->x[20], (unsigned long long)e->x[21],
            (unsigned long long)e->x[22], (unsigned long long)e->x[23],
            (unsigned long long)e->x[24], (unsigned long long)e->x[25],
            (unsigned long long)e->x[26], (unsigned long long)e->x[27],
            (unsigned long long)e->x[28], (unsigned long long)e->x[29],
            (unsigned long long)e->x[30],
            (unsigned long long)e->sp[e->el & 3]);
    /* 先看 FAR 附近，再看 x22/x19/x14/x9（LinkMethods 数据链上的基址）。 */
    ufd_mem(e, va & ~7ull);
    static const int regs[] = {22, 19, 14, 11, 9};
    for (size_t i = 0; i < sizeof regs / sizeof regs[0]; i++) {
        uint64_t a = e->x[regs[i]];
        if (a >= 0x10000ull && a < 0x0000800000000000ull)
            ufd_mem(e, a & ~7ull);
    }
    for (int i = 0; i < g_ufd_xn; i++)
        ufd_mem_n(e, g_ufd_xva[i] & ~7ull, g_ufd_xnq[i]);
}

static void ufault_note(emu64 *e, uint64_t va, uint32_t insn, uint64_t esr,
                       int kind, int fsc) {
    uf_cfg();
    ufd_cfg();
    if ((e->el & 3) != 0) return;               /* 仅 EL0 用户态 */
    if (g_ufd_n) {
        for (int i = 0; i < g_ufd_n; i++)
            if (va == g_ufd_fars[i]) { ufd_dump(e, va, insn); break; }
    }
    g_ur_e = e;                                 /* 波47：供 dump 回读页表描述符 */
    ur_push(e, va, insn, esr, kind, fsc);
    ur_window_log(e, va, insn, esr, kind, fsc);
    if (g_uf_log && g_uf_logg < g_uf_log_max) {
        g_uf_logg++;
        fprintf(stderr,
                "[uf %ld] cyc=%llu pc=%llx far=%llx esr=%llx insn=%08x "
                "x30=%llx sp=%llx x0=%llx x1=%llx x2=%llx x3=%llx\n",
                g_uf_logg, (unsigned long long)e->cycles,
                (unsigned long long)e->pc, (unsigned long long)va,
                (unsigned long long)esr, insn,
                (unsigned long long)e->x[30],
                (unsigned long long)e->sp[e->el & 3],
                (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                (unsigned long long)e->x[2], (unsigned long long)e->x[3]);
    }
    if (!g_uf_on || !g_uf) return;
    uint32_t h = uf_hash(e->pc);
    struct armemu_uf_rec *r = &g_uf[h];
    if (r->cnt == 0) {
        r->pc = e->pc; r->far = va; r->cyc0 = r->cyc1 = e->cycles;
        r->insn0 = insn; r->esr0 = esr;
        r->x0 = e->x[0]; r->x1 = e->x[1]; r->x2 = e->x[2]; r->x3 = e->x[3];
        r->x8 = e->x[8]; r->x29 = e->x[29]; r->x30 = e->x[30];
        r->cnt = 1;
        return;
    }
    if (r->pc != e->pc) {                       /* 桶冲突：新 PC 覆盖 */
        r->pc = e->pc; r->far = va; r->cyc0 = r->cyc1 = e->cycles;
        r->insn0 = insn; r->esr0 = esr;
        r->x0 = e->x[0]; r->x1 = e->x[1]; r->x2 = e->x[2]; r->x3 = e->x[3];
        r->x8 = e->x[8]; r->x29 = e->x[29]; r->x30 = e->x[30];
        r->cnt = 1;
        return;
    }
    uint64_t gap = e->cycles - r->cyc1;
    r->cyc1 = e->cycles;
    r->cnt++;
    if (gap > g_uf_gap) { r->cyc0 = e->cycles; return; }   /* 间隔过长视为首轮 */
    if (g_uf_hits >= g_uf_max) return;
    g_uf_hits++;
    fprintf(stderr,
            "[ufault-repeat %ld] pc=%llx far=%llx gap=%llu cnt=%u "
            "insn=%08x esr=%llx\n",
            g_uf_hits, (unsigned long long)e->pc, (unsigned long long)va,
            (unsigned long long)gap, r->cnt, insn,
            (unsigned long long)esr);
    fprintf(stderr,
            "[ufault-regs %ld] cyc=%llu first_cyc=%llu x0=%llx x1=%llx x2=%llx "
            "x3=%llx x8=%llx x29=%llx x30=%llx\n",
            g_uf_hits, (unsigned long long)e->cycles,
            (unsigned long long)r->cyc0, (unsigned long long)e->x[0],
            (unsigned long long)e->x[1], (unsigned long long)e->x[2],
            (unsigned long long)e->x[3], (unsigned long long)e->x[8],
            (unsigned long long)e->x[29], (unsigned long long)e->x[30]);
}

/* ---------- 波47：按值监视存储（抓「谁写出了坏指针」的指令） ----------
 * 与波32 区间 watchpoint 互补：不预设地址区间，只按写入值匹配（可多值、掩码）。
 * 用途：已知野指针值（如 pid134 稳定复现的 0xdfaf3e30）时，直接抓写出者。
 * 门控：ARMEMU_STOREW_VAL=0xdfaf3e30[,v2...]；ARMEMU_STOREW_MASK（默认低 32 位）；
 *      ARMEMU_STOREW_MAX（默认 4096）。默认关闭，热路径仅一次判断。 */
static int g_sw_on, g_sw_nvals, g_sw_regs, g_sw_va_on, g_sw_pc_on, g_sw_pa_on;
static int g_sw_cyc_on; static uint64_t g_sw_cyc_lo, g_sw_cyc_hi;
static uint64_t g_sw_vals[4];
static uint64_t g_sw_mask = 0xFFFFFFFFull;
static uint64_t g_sw_va_lo, g_sw_va_hi, g_sw_pc_lo, g_sw_pc_hi;
static uint64_t g_sw_pa_lo, g_sw_pa_hi;
static long g_sw_max = 4096, g_sw_n;
static int g_sw_pt_n, g_sw_pt_regs[8];
static void sw_cfg(void) {
    static int done;
    if (done) return;
    done = 1;
    const char *s = getenv("ARMEMU_STOREW_VAL");
    const char *m = getenv("ARMEMU_STOREW_MASK");
    if (m) g_sw_mask = strtoull(m, NULL, 0);
    const char *mx = getenv("ARMEMU_STOREW_MAX");
    if (mx) { long v = atol(mx); if (v > 0) g_sw_max = v; }
    g_sw_regs = getenv("ARMEMU_STOREW_REGS") != NULL;
    if (s && *s) {
        const char *p = s;
        while (*p && g_sw_nvals < 4) {
            char *end;
            long long v = strtoll(p, &end, 0);
            if (end == p) break;
            g_sw_vals[g_sw_nvals++] = (uint64_t)v;
            p = (*end == ',') ? end + 1 : end;
        }
    }
    const char *vlo = getenv("ARMEMU_STOREW_VA_LO");
    const char *vhi = getenv("ARMEMU_STOREW_VA_HI");
    if (vlo && vhi) {
        g_sw_va_lo = strtoull(vlo, NULL, 0);
        g_sw_va_hi = strtoull(vhi, NULL, 0);
        g_sw_va_on = 1;
    }
    const char *plo = getenv("ARMEMU_STOREW_PC_LO");
    const char *phi = getenv("ARMEMU_STOREW_PC_HI");
    if (plo && phi) {
        g_sw_pc_lo = strtoull(plo, NULL, 0);
        g_sw_pc_hi = strtoull(phi, NULL, 0);
        g_sw_pc_on = 1;
    }
    /* 波49：按翻译后 PA 区间监视存储（与 VA 无关，抓「该物理页被谁写」）。 */
    const char *pal = getenv("ARMEMU_STOREW_PA_LO");
    const char *pah = getenv("ARMEMU_STOREW_PA_HI");
    if (pal && pah) {
        g_sw_pa_lo = strtoull(pal, NULL, 0);
        g_sw_pa_hi = strtoull(pah, NULL, 0);
        g_sw_pa_on = 1;
    }
    /* 波49：周期窗过滤（长跑限容，只看关心的preload窗口）。 */
    const char *cl = getenv("ARMEMU_STOREW_CYC_LO");
    const char *ch = getenv("ARMEMU_STOREW_CYC_HI");
    if (cl && ch) {
        g_sw_cyc_lo = strtoull(cl, NULL, 0);
        g_sw_cyc_hi = strtoull(ch, NULL, 0);
        g_sw_cyc_on = 1;
    }
    const char *pt = getenv("ARMEMU_STOREW_PT_REGS");
    if (pt) {
        const char *q = pt;
        while (*q && g_sw_pt_n < 8) {
            char *end;
            long r = strtol(q, &end, 0);
            if (end == q) break;
            g_sw_pt_regs[g_sw_pt_n++] = (int)r;
            q = (*end == ',') ? end + 1 : end;
        }
    }
    if (!g_sw_nvals && !g_sw_va_on && !g_sw_pc_on && !g_sw_pa_on &&
        !g_sw_pt_n) return;
    g_sw_on = 1;
    fprintf(stderr, "[storewatch] nvals=%d mask=%llx max=%ld\n", g_sw_nvals,
            (unsigned long long)g_sw_mask, g_sw_max);
}
static inline void sw_note(emu64 *e, uint64_t va, uint64_t pa, int bytes,
                           uint64_t val) {
    if (!g_sw_on) return;
    if (g_sw_cyc_on &&
        (e->cycles < g_sw_cyc_lo || e->cycles > g_sw_cyc_hi)) return;
    int hit = 0;
    if (g_sw_va_on && va >= g_sw_va_lo && va <= g_sw_va_hi) hit = 1;
    if (!hit && g_sw_pa_on && pa >= g_sw_pa_lo && pa <= g_sw_pa_hi) hit = 1;
    if (!hit && g_sw_pc_on && e->pc >= g_sw_pc_lo && e->pc <= g_sw_pc_hi) hit = 1;
    for (int i = 0; !hit && i < g_sw_nvals; i++)
        if ((val & g_sw_mask) == (g_sw_vals[i] & g_sw_mask)) hit = 1;
    for (int i = 0; i < 1; i++) {
        if (!hit) break;
        if (g_sw_n >= g_sw_max) return;
        g_sw_n++;
        fprintf(stderr,
                "[stw] cyc=%llu pc=%llx insn=%08x va=%llx pa=%llx sz=%d "
                "val=%llx tid=%llx\n",
                (unsigned long long)e->cycles, (unsigned long long)e->pc,
                e->cur_insn, (unsigned long long)va, (unsigned long long)pa,
                bytes, (unsigned long long)val,
                (unsigned long long)(e->tpidrro_el0 ? e->tpidrro_el0
                                                    : e->tpidr_el1));
        if (g_sw_regs) {
            fprintf(stderr,
                    "[stw-r] x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx "
                    "x6=%llx x7=%llx x8=%llx x9=%llx x10=%llx x11=%llx "
                    "x12=%llx x13=%llx x14=%llx x15=%llx x16=%llx x17=%llx "
                    "x18=%llx x19=%llx x20=%llx x21=%llx x22=%llx x23=%llx "
                    "x24=%llx x25=%llx x26=%llx x27=%llx x28=%llx x29=%llx "
                    "x30=%llx sp=%llx\n",
                    (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                    (unsigned long long)e->x[2], (unsigned long long)e->x[3],
                    (unsigned long long)e->x[4], (unsigned long long)e->x[5],
                    (unsigned long long)e->x[6], (unsigned long long)e->x[7],
                    (unsigned long long)e->x[8], (unsigned long long)e->x[9],
                    (unsigned long long)e->x[10], (unsigned long long)e->x[11],
                    (unsigned long long)e->x[12], (unsigned long long)e->x[13],
                    (unsigned long long)e->x[14], (unsigned long long)e->x[15],
                    (unsigned long long)e->x[16], (unsigned long long)e->x[17],
                    (unsigned long long)e->x[18], (unsigned long long)e->x[19],
                    (unsigned long long)e->x[20], (unsigned long long)e->x[21],
                    (unsigned long long)e->x[22], (unsigned long long)e->x[23],
                    (unsigned long long)e->x[24], (unsigned long long)e->x[25],
                    (unsigned long long)e->x[26], (unsigned long long)e->x[27],
                    (unsigned long long)e->x[28], (unsigned long long)e->x[29],
                    (unsigned long long)e->x[30],
                    (unsigned long long)e->sp[e->el & 3]);
        }
        for (int i = 0; i < g_sw_pt_n; i++) {
            int r = g_sw_pt_regs[i];
            if (r < 0 || r > 30) continue;
            struct mmu_walk_info wi;
            uint64_t pa = 0;
            if (mmu_walk_full(e, e->x[r], &wi, NULL, NULL, 0) == 0)
                pa = wi.pa;
            fprintf(stderr, "[stw-pt] x%d=%llx pa=%llx\n",
                    r, (unsigned long long)e->x[r],
                    (unsigned long long)pa);
        }
        return;
    }
}

/* 数据中止按来源 EL 选 EC：来自 EL0=0x24，同 EL（EL1→EL1）=0x25。 */
static void take_sync_data_abort(emu64 *e, uint64_t va, int is_write, int fsc) {
    int ec = ((e->el & 3) == 0) ? 0x24 : 0x25;
    take_sync_abort(e, va, is_write, ec, fsc);
    if (armemu_abort_note_on()) abort_note(e, va);
}

static int mem_read(emu64 *e, uint64_t addr, int bytes, uint64_t *out) {
    /* 波20：非对齐访问跨 4K 页边界时必须逐页拆分翻译（AArch64 允许非对齐
     * 访问，硬件在页边界处自动拆分）。旧实现只按基址翻译一次后线性读
     * e->mem[addr+i]，当 VMA 相邻页在物理上不连续（文件映射的 page
     * cache 页不保证物理相邻）时会读到邻页字节——Android linker 读
     * init .dynstr 中的符号名 "...17Get..."（G 恰在页尾）被读成
     * "...17G\xe0\x03..."，符号解析失败。diag_w20_sym 实测取证。 */
    if ((e->sctlr_el1 & 1) && bytes > 0 &&
        (addr & 0xfffull) + bytes > 0x1000) {
        uint64_t v = 0;
        int done = 0;
        while (done < bytes) {
            int chunk = 0x1000 - (int)((addr + done) & 0xfffull);
            if (chunk > bytes - done) chunk = bytes - done;
            uint64_t part = 0;
            int rc = mem_read(e, addr + done, chunk, &part);
            if (rc != 0) return rc;
            if (done < 8) v |= part << (8 * done);   /* 调用方约定 bytes<=8 */
            done += chunk;
        }
        *out = v;
        return 0;
    }
    uint64_t va = addr;
    int walked = 0;
#ifdef ARMEMU_MMU_STATS
    e->n_read++;
#endif
    if (e->sctlr_el1 & 1) {
        struct mmu_walk_info wi;
#ifdef ARMEMU_MMU_STATS
        e->n_data_walk++;
#endif
        if (mmu_walk_cached(e, addr, &wi) == 0) {
            walked = 1;
            addr = wi.pa;
            int fsc;
            if (!mmu_perm_check(e, &wi, 0, &fsc)) {
                take_sync_data_abort(e, va, 0, fsc);   /* 权限错误 */
                return -2;   /* “已注入”标记：emu64_run 从异常向量续跑 */
            }
        } else if ((e->el & 3) != 0 && wi.use_hi && wi.canonical && !wi.epd) {
            /* EL1+ 高半内核 VA：保留既有线性映射回落（Debian/Android 内核路径）。
             * EL0 及低半/非规范/EPD 命中绝不允许 PA=VA——必须注入中止。 */
            addr = mmu_boot_translate(e, addr);
        } else {
            /* EL1 访问用户 VA：TTBR0 遍历失败必须注入同 EL 数据中止，
             * 由内核 do_page_fault + extable fixup（clear_user 等）处理。 */
            take_sync_data_abort(e, va, 0, ARMEMU_FSC_TRANSLATION(wi.level));
            return -2;
        }
    } else {
        addr = mmu_boot_translate(e, addr);
    }
    if (e->mem_hook)
        e->mem_hook(e->mem_hook_user, va, addr, bytes, 0, 0, walked);
    /* 波36：地址越过所有已注册 MMIO 时跳过逐区域扫描，直接走 RAM 快路径。 */
    if (addr >= e->mmio_end_max) goto ram_rd;
    for (int i = 0; i < e->nregions; i++) {
        const struct armemu_mmio_region_impl *r = &e->regions[i];
        if (addr >= r->start && addr + bytes <= r->end) {
            if (!r->rd) { e->last_err = ARMEMU_ERR_MEM_FAULT; return -1; }
            return r->rd(addr - r->start, bytes, out, r->user) ? -1 : 0;
        }
    }
ram_rd:
    if (addr + bytes > e->memsz) { e->last_err = ARMEMU_ERR_MEM_FAULT; e->fault_addr = addr; return -1; }
    if (bytes == 8) { uint64_t v; __builtin_memcpy(&v, e->mem + addr, 8); *out = v; return 0; }
    if (bytes == 4) { uint32_t v; __builtin_memcpy(&v, e->mem + addr, 4); *out = v; return 0; }
    if (bytes == 2) { uint16_t v; __builtin_memcpy(&v, e->mem + addr, 2); *out = v; return 0; }
    if (bytes == 1) { *out = e->mem[addr]; return 0; }
    uint64_t v = 0;
    for (int i = 0; i < bytes; i++) v |= (uint64_t)e->mem[addr + i] << (8 * i);
    *out = v;
    return 0;
}
static int mem_write(emu64 *e, uint64_t addr, int bytes, uint64_t val) {
    /* 波20：与 mem_read 对称的跨页拆分；写侧必须逐页校验权限/地址并落盘，
     * 否则跨页 store 会绕过第二页的 AP[2]/缺页检查（只校验基址页）。 */
    if ((e->sctlr_el1 & 1) && bytes > 0 &&
        (addr & 0xfffull) + bytes > 0x1000) {
        int done = 0;
        while (done < bytes) {
            int chunk = 0x1000 - (int)((addr + done) & 0xfffull);
            if (chunk > bytes - done) chunk = bytes - done;
            uint64_t part = (done < 8) ? (val >> (8 * done)) : 0;
            int rc = mem_write(e, addr + done, chunk, part);
            if (rc != 0) return rc;
            done += chunk;
        }
        return 0;
    }
    /* r41 限容探针：盯内核线性区间 0xffffc172xxxx 值的全部写入者
     * （定位 execve 后 pt_regs->sp 被写成 0xffffc172f090 的上游源头） */
    if (armemu_diag_on() && (e->el & 3) == 1 &&
        val >= 0xffffc1720000ull && val < 0xffffc1730000ull) {
        static int n_lin = 0;
        if (n_lin < 48)
            fprintf(stderr, "[lin-w %d] pc=%llx addr=%llx val=%llx\n",
                    n_lin, (unsigned long long)e->pc,
                    (unsigned long long)addr, (unsigned long long)val);
        n_lin++;
    }
    /* r41c 限容探针：全程盯 bprm->p（地址 0xffff000002772818）的写入序列，
     * 定位 execve 栈指针从用户 VA 变内核线性地址的确切位置 */
    if (armemu_diag_on() && addr == 0xffff000002772818ull) {
        static int n_bprm = 0;
        if (n_bprm < 64)
            fprintf(stderr, "[bprm->p %d] pc=%llx val=%llx\n",
                    n_bprm, (unsigned long long)e->pc,
                    (unsigned long long)val);
        n_bprm++;
    }
    /* r41b 限容探针：精确盯 0xffffc172f090 值的写入者（pt_regs->sp 污染源） */
    if (armemu_diag_on() && val == 0xffffc172f090ull) {
        static int n_f090 = 0;
        if (n_f090 < 8)
            fprintf(stderr, "[F090-w %d] pc=%llx el=%d addr=%llx\n",
                    n_f090, (unsigned long long)e->pc, e->el & 3,
                    (unsigned long long)addr);
        n_f090++;
    }
    /* r41 限容探针：盯写入地址落在 0xffffc1720000..0xffffc1730000 的写
     * （直接观测 pt_regs 区域被谁改写；仅 EL1，避开 EL0 重试循环） */
    if (armemu_diag_on() && (e->el & 3) == 1 &&
        addr >= 0xffffc1720000ull && addr < 0xffffc1730000ull) {
        static int n_lina = 0;
        if (n_lina < 64)
            fprintf(stderr, "[lin-tgt %d] pc=%llx addr=%llx val=%llx\n",
                    n_lina, (unsigned long long)e->pc,
                    (unsigned long long)addr, (unsigned long long)val);
        n_lina++;
    }

    uint64_t va = addr;
    int walked = 0;
#ifdef ARMEMU_MMU_STATS
    e->n_write++;
#endif
    if (e->sctlr_el1 & 1) {
        struct mmu_walk_info wi;
#ifdef ARMEMU_MMU_STATS
        e->n_data_walk++;
#endif
        if (mmu_walk_cached(e, addr, &wi) == 0) {
            walked = 1;
            addr = wi.pa;
            int fsc;
            if (!mmu_perm_check(e, &wi, 1, &fsc)) {
                take_sync_data_abort(e, va, 1, fsc);   /* AP[1]/AP[2] 拒绝 */
                return -2;
            }
        } else if ((e->el & 3) != 0 && wi.use_hi && wi.canonical && !wi.epd) {
            /* EL1+ 高半内核 VA 保留线性映射回落；EL0/低半/非规范/EPD 命中不得 PA=VA */
            addr = mmu_boot_translate(e, addr);
        } else {
            take_sync_data_abort(e, va, 1, ARMEMU_FSC_TRANSLATION(wi.level));
            return -2;
        }
    } else {
        addr = mmu_boot_translate(e, addr);
    }
    sw_note(e, va, addr, bytes, val);   /* 波47：按值抓写出者，默认关闭 */
    /* 波36：写命中页表页（PTE 变更）-> TLB 整体失效；与 JIT pbits 各自独立。 */
    if (pt_test(e, addr)) tlb_flush(e);
    if (e->mem_hook)
        e->mem_hook(e->mem_hook_user, va, addr, bytes, val, 1, walked);
    /* r42 限容探针：描述符污染形态捕捉——8 字节 store 写出 bit0=1 且
     * bits45/46（0x600000000000）或 bit55（0x80000000000000）置位的值
     * （合法 PA≤0x43ffffff，这些位不可能出现在正确描述符里） */
    if (armemu_diag_on() && bytes == 8 && (val & 1) && (val & 0x600000000000ull)) {
        static int n_poll = 0;
        if (n_poll < 24)
            fprintf(stderr, "[desc-poll45 %d] pc=%llx el=%d addr=%llx val=%llx\n",
                    n_poll, (unsigned long long)e->pc, e->el & 3,
                    (unsigned long long)addr, (unsigned long long)val);
        n_poll++;
    }
    if (armemu_diag_on() && bytes == 8 && (val & 1) && (val & 0x80000000000000ull)) {
        static int n_poll = 0;
        if (n_poll < 24)
            fprintf(stderr, "[desc-poll55 %d] pc=%llx el=%d addr=%llx val=%llx\n",
                    n_poll, (unsigned long long)e->pc, e->el & 3,
                    (unsigned long long)addr, (unsigned long long)val);
        n_poll++;
    }
    /* r42b 限容探针：盯 5f04f8 的 L2/L3 PT 页（PA 0x42fc5000-0x42fc6fff）
     * 的一切写入（任意尺寸）——污染描述符 0x600000420dbfc3 的写入者抓捕 */
    if (armemu_diag_on() && ((addr >= 0x42fc54f0ull && addr < 0x42fc5500ull) ||
         val == 0x600000420dbfc3ull) && val != 0) {
        static int n_ptw = 0;
        if (n_ptw < 96)
            fprintf(stderr, "[pt-w %d] pc=%llx el=%d addr=%llx sz=%d val=%llx\n",
                    n_ptw, (unsigned long long)e->pc, e->el & 3,
                    (unsigned long long)addr, bytes, (unsigned long long)val);
        n_ptw++;
    }
    if (addr >= e->mmio_end_max) goto ram_wr;
    for (int i = 0; i < e->nregions; i++) {
        const struct armemu_mmio_region_impl *r = &e->regions[i];
        if (addr >= r->start && addr + bytes <= r->end) {
            if (!r->wr) { e->last_err = ARMEMU_ERR_MEM_FAULT; return -1; }
            return r->wr(addr - r->start, bytes, val, r->user) ? -1 : 0;
        }
    }
ram_wr:
    /* 波25 写点探针：只打印命中 ARMEMU_WATCH_VA 且值可疑（非内核高半
     * 指针形态）的 guest 写，定位元数据污染者；正常 0xffff________ 指针
     * 静默。 */
    if (armemu_diag_on() && va == armemu_watch_va()) {
        static int n_watch = 0;
        if (val && ((val >> 48) != 0xffffULL) && n_watch < 200) {
            fprintf(stderr, "[w-va %d] pc=%llx el=%d bytes=%d val=%llx\n",
                    n_watch, (unsigned long long)e->pc, e->el & 3, bytes,
                    (unsigned long long)val);
            n_watch++;
        }
    }
    /* 波32：区间 watchpoint——必须在翻译后与真正落盘前记录，va=guest 视角
     * 访问地址、pa=模拟器实际写入物理页；两者并列用于分辨指令语义错与
     * 地址翻译/落页错。 */
    armemu_watch_try(e, va, addr, bytes, val);
    /* 波32：独占监视器——对被监视物理地址的任何存储都会清除它。 */
    if (excl_en() && e->excl_valid &&
        addr < e->excl_addr + e->excl_size &&
        e->excl_addr < addr + (uint64_t)bytes)
        e->excl_valid = 0;
    if (addr + bytes > e->memsz) { e->last_err = ARMEMU_ERR_MEM_FAULT; e->fault_addr = addr; return -1; }
    if (bytes == 8) { __builtin_memcpy(e->mem + addr, &val, 8); goto wr_done; }
    if (bytes == 4) { uint32_t v = (uint32_t)val; __builtin_memcpy(e->mem + addr, &v, 4); goto wr_done; }
    if (bytes == 2) { uint16_t v = (uint16_t)val; __builtin_memcpy(e->mem + addr, &v, 2); goto wr_done; }
    if (bytes == 1) { e->mem[addr] = (uint8_t)val; goto wr_done; }
    for (int i = 0; i < bytes; i++) e->mem[addr + i] = (uint8_t)(val >> (8 * i));
wr_done:
    /* 波6 SMC：写命中已翻译物理页 -> 整体失效（含跳板/槽位复位）
     * 波7d：写命中页表页（翻译时收集）同样整体失效——PTE 变更必须
     * 使所有依赖该映射的翻译块作废，否则会执行旧字节/旧目标。 */
    if (e->jit) {
        struct armemu_jit *j = jit_of(e);
        if (j && j->ready && addr < e->memsz) {
            uint64_t pg = addr >> 12;
            int pb_hit = ((pg >> 6) < j->pbits_words &&
                          ((j->pbits[pg >> 6] >> (pg & 63)) & 1));
            if (pb_hit || jit_pt_test(j, addr))
                jit_flush_if_on(e);   /* 波7d：置脏合并 */
        }
    }
    return 0;
}

/* 通用寄存器读写：Rn/Rd 为 31 时，读返回 0，写丢弃（零寄存器语义） */
ARMEMU_INLINE uint64_t rd_r(const emu64 *e, int r) { return (r == 31) ? 0 : e->x[r]; }
ARMEMU_INLINE void rd_w(emu64 *e, int r, uint64_t v) {
    if (r != 31) e->x[r] = v;
    vh_push(e, r, v);      /* 波47：值溯源探针，默认关闭 */
}
/* 访存基址寄存器：31 = 当前 EL 的 SP（非零寄存器） */
ARMEMU_INLINE uint64_t base_r(const emu64 *e, int r) { return (r == 31) ? e->sp[e->el & 3] : e->x[r]; }
ARMEMU_INLINE void base_w(emu64 *e, int r, uint64_t v) {
    if (r == 31) e->sp[e->el & 3] = v; else e->x[r] = v;
    vh_push(e, r, v);      /* 波47：值溯源探针，默认关闭 */
}

ARMEMU_INLINE void set_flags(emu64 *e, uint64_t res, int carry, int overflow, int is64) {
    uint32_t f = 0;
    uint64_t sign = is64 ? (1ull << 63) : (1ull << 31);
    if (res & sign) f |= 8;         /* N */
    if ((is64 ? res : (res & 0xFFFFFFFFu)) == 0) f |= 4; /* Z */
    if (carry) f |= 2;              /* C */
    if (overflow) f |= 1;           /* V */
    e->nzcv = f;
}

ARMEMU_INLINE int cond_ok(uint32_t nzcv, uint32_t cond) {
    int n = (nzcv >> 3) & 1, z = (nzcv >> 2) & 1, c = (nzcv >> 1) & 1, v = nzcv & 1;
    switch (cond) {
        case 0:  return z == 1;            /* EQ */
        case 1:  return z == 0;            /* NE */
        case 2:  return c == 1;            /* CS/HS */
        case 3:  return c == 0;            /* CC/LO */
        case 4:  return n == 1;            /* MI */
        case 5:  return n == 0;            /* PL */
        case 6:  return v == 1;            /* VS */
        case 7:  return v == 0;            /* VC */
        case 8:  return c == 1 && z == 0;  /* HI */
        case 9:  return c == 0 || z == 1;  /* LS */
        case 10: return n == v;            /* GE */
        case 11: return n != v;            /* LT */
        case 12: return z == 0 && n == v;  /* GT */
        case 13: return z == 1 || n != v;  /* LE */
        case 14: return 1;                 /* AL */
        default: return 1;                 /* 1111：Unicorn/QEMU arm_test_cc 映射为
                                            * ALWAYS（波41 差分；架构 NV 保留） */
    }
}

/* ---------- 移位 ---------- */
ARMEMU_INLINE uint64_t do_shift(uint64_t v, int type, int amt, int is64) {
    uint64_t mask = is64 ? ~0ull : 0xFFFFFFFFull;
    v &= mask;
    switch (type) {
        case 0: v = v << amt; break;                        /* LSL */
        case 1: v = v >> amt; break;                        /* LSR */
        case 2:                                    /* ASR：32 位须按 bit31 符号扩展 */
            if (is64) v = (uint64_t)(((int64_t)v) >> amt);
            else      v = (uint64_t)((int64_t)(int32_t)v >> amt);
            break;
        case 3:                                          /* ROR */
            amt &= (is64 ? 63 : 31);
            v = (v >> amt) | (v << ((is64 ? 64 : 32) - amt));
            break;
    }
    return v & mask;
}

/* ---------- 半主机 ---------- */
static void semihost(emu64 *e) {
    uint32_t op = (uint32_t)e->x[0];
    uint64_t arg = e->x[1];
    switch (op) {
        case 0x03: { /* SYS_WRITEC：写一个字符 */
            uint64_t c = 0;
            if (mem_read(e, e->x[1], 1, &c) == 0) {
                char s[2] = {(char)c, 0};
                if (e->out_cb) e->out_cb(s, e->out_user);
            }
            break;
        }
        case 0x04: { /* SYS_WRITE0：以 NUL 结尾字符串 */
            char buf[256];
            size_t n = 0;
            uint64_t c;
            while (n < sizeof(buf) - 1 && mem_read(e, arg + n, 1, &c) == 0 && c) {
                buf[n++] = (char)c;
            }
            buf[n] = 0;
            if (e->out_cb) e->out_cb(buf, e->out_user);
            break;
        }
        case 0x18: /* SYS_EXIT */
            e->halted = 1;
            e->pc = 0; /* 兼容旧约定：停机时 pc � 0 */
            break;
        default:
            break;
    }
}

/* ---------- 单步执行 ---------- */

/* r41 探针：msr sp_el0 写入环形缓冲（最近 4 次），ERET 回 EL0 时回放 */
static uint64_t r41_pc[4], r41_val[4];
static int r41_n;

/* r26：EL0 同步异常注入（用户页按需分页）——内核缺页处理映射页面后 ERET 回来。
 * EC：0x20=来自低 EL 的指令中止，0x24=来自低 EL 的数据中止；DFSC/FSC=0x05
 * （level 0 翻译错误）；FAR_EL1=故障 VA。 */
/* SPSR.M[3:0] 架构编码：EL0t=0b0000、EL1h=0b0101、EL2h=0b1010。此前存裸 EL
 * 号（EL1 存 1），ERET 按 M[3:2] 解码把 EL1 误判成 EL0——timer_irq 差分暴露
 * （IRQ ERET 后内核态代码一直在 EL0 跑，靠旧 semihost 无视 EL 掩盖）。 */
static uint8_t spsr_m_of(int el);

/* L4A-02：同步异常统一入口。ec=ESR.EC、il=IL(bit25)、iss=ESR.ISS[24:0]、
 * elr=返回地址（SVC 用 next；undef/abort/debug 用 faulting pc）。
 * vec_off：VBAR 偏移——0x400=来自更低 EL（el0_sync_64），0x200=当前 EL
 * （EL1h/el1_sync，SPSel=1）。入口屏蔽 D/A/I/F。 */
static void take_sync_exception_vec(emu64 *e, int ec, uint32_t iss,
                                    uint64_t elr, int il, int vec_off) {
    int cur = e->el & 3;
    e->excl_valid = 0;              /* 波32：异常入口清除本地独占监视器 */
    uint64_t spsr = ((uint64_t)(e->nzcv & 0xF) << 28)
                  | ((uint64_t)((e->daif & 0xF)) << 6)
                  | (uint64_t)spsr_m_of(cur);
    e->elr_el[1] = elr;
    e->spsr_el[1] = spsr;
    e->esr_el1 = ((uint64_t)ec << 26)
               | (il ? (1ull << 25) : 0)
               | ((uint64_t)iss & 0x1FFFFFFu);
    e->el = 1;
    uint64_t vbar = (cur >= 2) ? e->vbar_el2 : e->vbar_el1;
    e->pc = vbar + vec_off;
    e->daif |= 0xF;
}
static void take_sync_exception(emu64 *e, int ec, uint32_t iss,
                                uint64_t elr, int il) {
    take_sync_exception_vec(e, ec, iss, elr, il, 0x400);
}

/* L4A-02：异步 SError 骨架。目标固定 EL1；cur=0 → VBAR+0x580
 * （低 EL AArch64 的 Error 入口），cur>=1 → VBAR+0x380（当前 EL、
 * 假定 SPSel=1）。异步异常 IL 为 RES0，置 0；ELR_EL1=被打断指令地址。 */
static void take_async_serror(emu64 *e, uint32_t iss) {
    int cur = e->el & 3;
    e->excl_valid = 0;              /* 波32：异常入口清除独占监视器 */
    uint64_t spsr = ((uint64_t)(e->nzcv & 0xF) << 28)
                  | ((uint64_t)((e->daif & 0xF)) << 6)
                  | (uint64_t)spsr_m_of(cur);
    e->elr_el[1] = e->pc;
    e->spsr_el[1] = spsr;
    e->esr_el1 = ((uint64_t)ARMEMU_EC_SERROR << 26)
               | ((uint64_t)iss & 0x1FFFFFFu);
    e->el = 1;
    e->pc = e->vbar_el1 + (cur == 0 ? 0x580 : 0x380);
    e->daif |= 0xF;
}

/* L4A-02：调试异常最小骨架。硬件断点/单步的实际匹配不在本波范围，这里
 * 只验证 EC/向量/现场可注入可读。kind 决定 EC 基址（LOW/CUR 按来源 EL）。 */
static void take_debug_exception(emu64 *e, int kind, uint32_t iss) {
    int cur = e->el & 3;
    int base_ec;
    switch (kind) {
        case ARMEMU_DBG_BREAKPOINT: base_ec = ARMEMU_EC_BREAKPT_LOW; break;
        case ARMEMU_DBG_SOFTSTEP:   base_ec = ARMEMU_EC_SOFTSTP_LOW; break;
        case ARMEMU_DBG_WATCHPOINT: base_ec = ARMEMU_EC_WATCHPT_LOW; break;
        default:                    base_ec = ARMEMU_EC_BREAKPT_LOW; break;
    }
    /* LOW 与 CUR 编码相邻：LOW=base，CUR=base+1 */
    take_sync_exception(e, base_ec + (cur == 0 ? 0 : 1), iss, e->pc, 0);
    if (cur != 0)
        e->pc = e->vbar_el1 + 0x200;   /* 当前 EL、SPSel=1 的同步入口 */
}

static void take_sync_abort(emu64 *e, uint64_t va, int is_write, int ec, int fsc) {
    int cur = e->el & 3;
    /* r39 限容诊断：注入的中止现场（pc/far/现场寄存器摘要）。按需分页属正常
     * 路径只留前 16 条；权限等异常留前 64 条。波18 起同时覆盖 EL1（EL1→EL0
     * 用户 VA 数据中止是本波主路径）。 */
    if (armemu_diag_on()) {
        int translation_fsc = (fsc >= 0x04 && fsc <= 0x07);
        static int n_t = 0, n_o = 0;
        if ((translation_fsc && n_t < 16) || (!translation_fsc && n_o < 64)) {
            if (translation_fsc) n_t++; else n_o++;
            fprintf(stderr, "[abort el%d w=%d fsc=%x] far=%llx pc=%llx x30=%llx "
                            "x0=%llx x1=%llx x2=%llx x8=%llx\n",
                    cur, is_write, fsc, (unsigned long long)va,
                    (unsigned long long)e->pc, (unsigned long long)e->x[30],
                    (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                    (unsigned long long)e->x[2], (unsigned long long)e->x[8]);
        }
    }
    /* r41 根因修复：数据中止必须编码 WnR（ESR bit6，ISS[6]，ESR_ELx_WnR）。
     * 此前恒为 0 → 内核把所有写中止当读故障 → do_anonymous_page 走零页路径
     * 映射只读页 → 用户写重试权限中止无法收敛（busybox __libc_start_main）。
     * L4A-02：IL 用架构位 bit25；ISS = DFSC(6b) | WnR(bit6)。
     * 波18：向量按来源 EL 选择——来自 EL0 用 +0x400（el0_sync_64），同 EL
     * （EL1→EL1）用 +0x200（el1_sync）。上次 EC=0x25 失败正是因为恒用
     * +0x400：EC=0x25 在 el0_sync 无分支 → arm64_notify_die/Oops。 */
    uint32_t iss = (uint32_t)(fsc & 0x3Fu) | (is_write ? (1u << 6) : 0);
    e->far_el1 = va;
    if (cur == 0) ufault_note(e, va, e->cur_insn, e->esr_el1,
                              ec == 0x20 || ec == 0x21, fsc);
    take_sync_exception_vec(e, ec, iss, e->pc, 1, cur == 0 ? 0x400 : 0x200);
    e->exc_injected = 1;           /* emu64_run 据此从异常向量续跑 */
}

/* ---- 线程化解码缓存（波5 JIT-01）----
 * 分派类号是 insn 的纯函数（有序链条件只读 insn），故直接以 insn 为键。
 * 直接映射、单条目比较；命中即 computed-goto 直达分支标签。
 * SMC（同一 PC 指令字被改写）会使 key 失配自动回落原链，无需显式失效。 */
#define ARMEMU_DC_BITS 14
#define ARMEMU_DC_SIZE (1u << ARMEMU_DC_BITS)
static struct { uint32_t key; int32_t cls_plus1; } armemu_dc[ARMEMU_DC_SIZE];

ARMEMU_INLINE int dc_get(uint32_t insn) {
    uint32_t i = ((insn * 2654435761u) >> (32 - ARMEMU_DC_BITS)) & (ARMEMU_DC_SIZE - 1);
    if (armemu_dc[i].key == insn && armemu_dc[i].cls_plus1)
        return armemu_dc[i].cls_plus1 - 1;
    return -1;
}
static inline uint32_t f32_bits(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }
static inline uint64_t f64_bits(double d) { uint64_t v; memcpy(&v, &d, 8); return v; }

ARMEMU_INLINE void dc_put(uint32_t insn, int cls) {
    uint32_t i = ((insn * 2654435761u) >> (32 - ARMEMU_DC_BITS)) & (ARMEMU_DC_SIZE - 1);
    armemu_dc[i].key = insn;
    armemu_dc[i].cls_plus1 = cls + 1;
}

/* ================= 波7a：标量 FP / 关键 NEON 共享语义层 =================
 * 目标：为 TCG 提供「与解释器逐位一致」的标量 FP 与关键 NEON 实现。
 * 所有操作集中在本文件的静态函数中，两条路径共用同一份语义：
 *   1) 解释器在 step() 分派前经 wave7a_exec() 早期接管；
 *   2) JIT 翻译时对同类编码发射 helper call（mov rdi,rbx; mov esi,insn;
 *      mov edx,next; call wave7a_exec），正确性优先，不牺牲语义换性能。
 * FPSR 位遵循 ARMv8-A：IOC=bit0 DZC=bit1 OFC=bit2 UFC=bit3 IXC=bit4 IDC=bit7。
 * 宿主 x86 SSE 异常经 fetestexcept 映射；ARM 默认 NaN、SNaN quieting 与
 * NaN 传播优先级在 C 层显式处理（x86 不定 QNaN 与 ARM 默认 NaN 不同）。
 */

#define ARMEMU_FPSR_IOC 0x01u
#define ARMEMU_FPSR_DZC 0x02u
#define ARMEMU_FPSR_OFC 0x04u
#define ARMEMU_FPSR_UFC 0x08u
#define ARMEMU_FPSR_IXC 0x10u
#define ARMEMU_FPSR_IDC 0x80u
#define ARMEMU_FPSR_QC  0x08000000u   /* 波26：饱和进位位（UQSUB 等） */

#define ARMEMU_FP32_DEFAULT_NAN 0x7FC00000u
#define ARMEMU_FP64_DEFAULT_NAN 0x7FF8000000000000ull
#define ARMEMU_FPCR_FTZ 0x01000000u

ARMEMU_INLINE int fp_ftz(const emu64 *e) {
    return (e->fpcr & ARMEMU_FPCR_FTZ) != 0;
}

ARMEMU_INLINE float fp_u32_f32(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
ARMEMU_INLINE uint32_t fp_f32_u32(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }
ARMEMU_INLINE double fp_u64_f64(uint64_t v) { double d; memcpy(&d, &v, 8); return d; }
ARMEMU_INLINE uint64_t fp_f64_u64(double d) { uint64_t v; memcpy(&v, &d, 8); return v; }

ARMEMU_INLINE int fp32_is_nan(uint32_t v) {
    return ((v >> 23) & 0xFFu) == 0xFFu && (v & 0x7FFFFFu) != 0;
}
ARMEMU_INLINE int fp32_is_snan(uint32_t v) {
    return ((v >> 23) & 0xFFu) == 0xFFu && (v & 0x7FFFFFu) != 0 &&
           !(v & 0x00400000u);
}
ARMEMU_INLINE uint32_t fp32_quiet(uint32_t v) { return v | 0x00400000u; }
ARMEMU_INLINE int fp32_is_denorm(uint32_t v) {
    return ((v >> 23) & 0xFFu) == 0 && (v & 0x7FFFFFu) != 0;
}
ARMEMU_INLINE int fp64_is_nan(uint64_t v) {
    return (v & 0x7FF0000000000000ull) == 0x7FF0000000000000ull &&
           (v & 0x000FFFFFFFFFFFFFull) != 0;
}
ARMEMU_INLINE int fp64_is_snan(uint64_t v) {
    return fp64_is_nan(v) && !(v & 0x0008000000000000ull);
}
ARMEMU_INLINE uint64_t fp64_quiet(uint64_t v) {
    return v | 0x0008000000000000ull;
}
ARMEMU_INLINE int fp64_is_denorm(uint64_t v) {
    return (v & 0x7FF0000000000000ull) == 0 &&
           (v & 0x000FFFFFFFFFFFFFull) != 0;
}

/* 宿主 SSE 异常 → ARM FPSR（调用方负责先 feclearexcept 再取） */
ARMEMU_INLINE uint32_t fp_host_flags(void) {
    uint32_t r = 0;
    int ex = fetestexcept(FE_ALL_EXCEPT);
    if (ex & FE_INVALID)   r |= ARMEMU_FPSR_IOC;
    if (ex & FE_DIVBYZERO) r |= ARMEMU_FPSR_DZC;
    if (ex & FE_OVERFLOW)  r |= ARMEMU_FPSR_OFC;
    if (ex & FE_UNDERFLOW) r |= ARMEMU_FPSR_UFC;
    if (ex & FE_INEXACT)   r |= ARMEMU_FPSR_IXC;
    return r;
}

/* ARM NaN 传播：任一 SNaN 取 quiet 后的该操作数；否则首个 NaN（Rn）
 * 优先（Unicorn/QEMU float*_add/mul 逐组合实测，波41）。 */
ARMEMU_INLINE uint32_t fp32_nan_result(uint32_t a, uint32_t b) {
    if (fp32_is_snan(a)) return fp32_quiet(a);
    if (fp32_is_snan(b)) return fp32_quiet(b);
    if (fp32_is_nan(a))  return a;
    return b;
}
ARMEMU_INLINE uint64_t fp64_nan_result(uint64_t a, uint64_t b) {
    if (fp64_is_snan(a)) return fp64_quiet(a);
    if (fp64_is_snan(b)) return fp64_quiet(b);
    if (fp64_is_nan(a))  return a;
    return b;
}

enum { FPM_ADD = 0, FPM_SUB, FPM_MUL, FPM_DIV, FPM_SQRT };

/* 原始二元/一元 FP：NaN 与无效操作按 ARMv8-A 语义，结果经宿主 SSE。 */
static uint32_t fp_raw32(int op, uint32_t ab, uint32_t bb, int ftz, uint32_t *fl) {
    uint32_t a = ab, b = bb;
    *fl = 0;
    int an = fp32_is_nan(a), bn = fp32_is_nan(b);
    if (op == FPM_SQRT) {
        if (an) { if (fp32_is_snan(a)) *fl |= ARMEMU_FPSR_IOC; return fp32_quiet(a); }
    } else if (an || bn) {
        if (fp32_is_snan(a) || fp32_is_snan(b)) *fl |= ARMEMU_FPSR_IOC;
        return fp32_nan_result(a, b);
    }
    if (ftz && (fp32_is_denorm(a) || (op != FPM_SQRT && fp32_is_denorm(b)))) {
        *fl |= ARMEMU_FPSR_IDC;             /* FZ=1：输入 denormal 冲刷为符号零 */
        if (fp32_is_denorm(a)) a &= 0x80000000u;
        if (op != FPM_SQRT && fp32_is_denorm(b)) b &= 0x80000000u;
    }
    feclearexcept(FE_ALL_EXCEPT);
    volatile float va = fp_u32_f32(a), vb = fp_u32_f32(b), vr = 0.0f;
    switch (op) {
    case FPM_ADD: vr = va + vb; break;
    case FPM_SUB: vr = va - vb; break;
    case FPM_MUL: vr = va * vb; break;
    case FPM_DIV: vr = va / vb; break;
    default:      vr = sqrtf(va); break;       /* SQRT 源是 Rn，不是 Rm */
    }
    *fl |= fp_host_flags();
    if (*fl & ARMEMU_FPSR_IOC)
        return ARMEMU_FP32_DEFAULT_NAN;      /* inf-inf / 0*inf / 0/0 等 */
    if (ftz && fp32_is_denorm(fp_f32_u32(vr))) {   /* FZ=1：结果冲刷 */
        *fl |= ARMEMU_FPSR_IDC;
        vr = vr < 0.0f ? -0.0f : 0.0f;
    }
    return fp_f32_u32(vr);
}
static uint64_t fp_raw64(int op, uint64_t ab, uint64_t bb, int ftz, uint32_t *fl) {
    uint64_t a = ab, b = bb;
    *fl = 0;
    int an = fp64_is_nan(a), bn = fp64_is_nan(b);
    if (op == FPM_SQRT) {
        if (an) { if (fp64_is_snan(a)) *fl |= ARMEMU_FPSR_IOC; return fp64_quiet(a); }
    } else if (an || bn) {
        if (fp64_is_snan(a) || fp64_is_snan(b)) *fl |= ARMEMU_FPSR_IOC;
        return fp64_nan_result(a, b);
    }
    if (ftz && (fp64_is_denorm(a) || (op != FPM_SQRT && fp64_is_denorm(b)))) {
        *fl |= ARMEMU_FPSR_IDC;
        if (fp64_is_denorm(a)) a &= 0x8000000000000000ull;
        if (op != FPM_SQRT && fp64_is_denorm(b)) b &= 0x8000000000000000ull;
    }
    feclearexcept(FE_ALL_EXCEPT);
    volatile double va = fp_u64_f64(a), vb = fp_u64_f64(b), vr = 0.0;
    switch (op) {
    case FPM_ADD: vr = va + vb; break;
    case FPM_SUB: vr = va - vb; break;
    case FPM_MUL: vr = va * vb; break;
    case FPM_DIV: vr = va / vb; break;
    default:      vr = sqrt(va); break;
    }
    *fl |= fp_host_flags();
    if (*fl & ARMEMU_FPSR_IOC)
        return ARMEMU_FP64_DEFAULT_NAN;
    if (ftz && fp64_is_denorm(fp_f64_u64(vr))) {
        *fl |= ARMEMU_FPSR_IDC;
        vr = vr < 0.0 ? -0.0 : 0.0;
    }
    return fp_f64_u64(vr);
}

/* FP max/min 二元归约（pairwise/across）。number_op=0：FMAX/FMIN，
 * 任一操作数为 NaN 即返回首个 NaN 的 quiet 位型；number_op=1：FMAXNM/
 * FMINNM，忽略 NaN（全 NaN 才回默认 NaN）。SNaN 置 IOC（Unicorn 实证）。
 * 符号零：max 取 +0 优先、min 取 -0 优先。 */
ARMEMU_INLINE uint32_t fp_maxmin32(uint32_t a, uint32_t b, int is_min,
                                   int number_op, uint32_t *fl) {
    int an = fp32_is_nan(a), bn = fp32_is_nan(b);
    if (an || bn) {
        int asn = fp32_is_snan(a), bsn = fp32_is_snan(b);
        if (asn || bsn) {                       /* SNaN：传播 quiet 位型 */
            *fl |= ARMEMU_FPSR_IOC;
            return fp32_quiet(asn ? a : b);
        }
        if (number_op) {
            if (an && bn) return fp32_quiet(a);
            return an ? b : a;
        }
        return fp32_quiet(an ? a : b);
    }
    if ((a & 0x7FFFFFFFu) == 0 && (b & 0x7FFFFFFFu) == 0)
        return is_min ? (a | b) : (a & b);
    float fa = fp_u32_f32(a), fb = fp_u32_f32(b);
    int take_b = is_min ? (fb < fa) : (fb > fa);
    return take_b ? b : a;
}
ARMEMU_INLINE uint64_t fp_maxmin64(uint64_t a, uint64_t b, int is_min,
                                   int number_op, uint32_t *fl) {
    int an = fp64_is_nan(a), bn = fp64_is_nan(b);
    if (an || bn) {
        int asn = fp64_is_snan(a), bsn = fp64_is_snan(b);
        if (asn || bsn) {
            *fl |= ARMEMU_FPSR_IOC;
            return fp64_quiet(asn ? a : b);
        }
        if (number_op) {
            if (an && bn) return fp64_quiet(a);
            return an ? b : a;
        }
        return fp64_quiet(an ? a : b);
    }
    if ((a & 0x7FFFFFFFFFFFFFFFull) == 0 && (b & 0x7FFFFFFFFFFFFFFFull) == 0)
        return is_min ? (a | b) : (a & b);
    double da = fp_u64_f64(a), db = fp_u64_f64(b);
    int take_b = is_min ? (db < da) : (db > da);
    return take_b ? b : a;
}

ARMEMU_INLINE uint32_t fp_fma_nan32(uint32_t a, uint32_t b, uint32_t c,
                                   uint32_t *fl);
ARMEMU_INLINE uint64_t fp_fma_nan64(uint64_t a, uint64_t b, uint64_t c,
                                   uint32_t *fl);

/* 融合乘加（FMADD/FMSUB/FNMADD/FNMSUB）：NaN 输入取首个 NaN 的 quiet 位型
 * o1/o0 为编码位：00=FMADD 01=FMSUB 10=FNMADD 11=FNMSUB。 */
ARMEMU_INLINE uint32_t fp_fma32(uint32_t ab, uint32_t bb, uint32_t cb,
                                int o1, int o0, int ftz, uint32_t *fl) {
    uint32_t a = ab, b = bb, c = cb;
    *fl = 0;
    /* Unicorn 逐项先取反再选 NaN：o1 取反 c，o0!=o1 取反 a。
     * 取反 NaN 会翻转符号位，直接影响选中的 NaN 位型（实测）。 */
    if (o1) c ^= 0x80000000u;
    if (o0 != o1) a ^= 0x80000000u;
    int an = fp32_is_nan(a), bn = fp32_is_nan(b), cn = fp32_is_nan(c);
    if (an || bn || cn)
        return fp_fma_nan32(a, b, c, fl);
    if (ftz && (fp32_is_denorm(a) || fp32_is_denorm(b) || fp32_is_denorm(c))) {
        *fl |= ARMEMU_FPSR_IDC;
        if (fp32_is_denorm(a)) a &= 0x80000000u;
        if (fp32_is_denorm(b)) b &= 0x80000000u;
        if (fp32_is_denorm(c)) c &= 0x80000000u;
    }
    feclearexcept(FE_ALL_EXCEPT);
    volatile float va = fp_u32_f32(a), vb = fp_u32_f32(b), vc = fp_u32_f32(c);
    volatile float vr = fmaf(va, vb, vc);
    *fl |= fp_host_flags();
    if (*fl & ARMEMU_FPSR_IOC) return ARMEMU_FP32_DEFAULT_NAN;
    uint32_t r = fp_f32_u32(vr);
    if (ftz && fp32_is_denorm(r)) { *fl |= ARMEMU_FPSR_IDC; r &= 0x80000000u; }
    return r;
}
ARMEMU_INLINE uint64_t fp_fma64(uint64_t ab, uint64_t bb, uint64_t cb,
                                int o1, int o0, int ftz, uint32_t *fl) {
    uint64_t a = ab, b = bb, c = cb;
    *fl = 0;
    if (o1) c ^= 0x8000000000000000ull;
    if (o0 != o1) a ^= 0x8000000000000000ull;
    int an = fp64_is_nan(a), bn = fp64_is_nan(b), cn = fp64_is_nan(c);
    if (an || bn || cn)
        return fp_fma_nan64(a, b, c, fl);
    if (ftz && (fp64_is_denorm(a) || fp64_is_denorm(b) || fp64_is_denorm(c))) {
        *fl |= ARMEMU_FPSR_IDC;
        if (fp64_is_denorm(a)) a &= 0x8000000000000000ull;
        if (fp64_is_denorm(b)) b &= 0x8000000000000000ull;
        if (fp64_is_denorm(c)) c &= 0x8000000000000000ull;
    }
    feclearexcept(FE_ALL_EXCEPT);
    volatile double va = fp_u64_f64(a), vb = fp_u64_f64(b), vc = fp_u64_f64(c);
    volatile double vr = fma(va, vb, vc);
    *fl |= fp_host_flags();
    if (*fl & ARMEMU_FPSR_IOC) return ARMEMU_FP64_DEFAULT_NAN;
    uint64_t r = fp_f64_u64(vr);
    if (ftz && fp64_is_denorm(r)) { *fl |= ARMEMU_FPSR_IDC; r &= 0x8000000000000000ull; }
    return r;
}

/* FMA NaN 选择：按 ARM pickNaNMulAdd 顺序 c(sNaN)→a(sNaN)→b(sNaN)→
 * c(qNaN)→a(qNaN)→b；(inf,zero,qNaN) 组合返回默认 NaN。
 * 与 Unicorn/QEMU float muladd 逐组合实测对齐（波41）。 */
ARMEMU_INLINE uint32_t fp_fma_nan32(uint32_t a, uint32_t b, uint32_t c,
                                   uint32_t *fl) {
    int ain = fp32_is_nan(a), bin = fp32_is_nan(b), cin = fp32_is_nan(c);
    int asn = fp32_is_snan(a), bsn = fp32_is_snan(b), csn = fp32_is_snan(c);
    if (asn || bsn || csn) *fl |= ARMEMU_FPSR_IOC;
    int ainf = ((a >> 23) & 0xFFu) == 0xFFu && (a & 0x7FFFFFu) == 0;
    int binf = ((b >> 23) & 0xFFu) == 0xFFu && (b & 0x7FFFFFu) == 0;
    int azer = (a & 0x7FFFFFFFu) == 0, bzer = (b & 0x7FFFFFFFu) == 0;
    if ((ainf && bzer) || (azer && binf)) {
        if (cin && !csn) { *fl |= ARMEMU_FPSR_IOC;
                           return ARMEMU_FP32_DEFAULT_NAN; }
    }
    if (csn) return fp32_quiet(c);
    if (asn) return fp32_quiet(a);
    if (bsn) return fp32_quiet(b);
    if (cin) return c;
    if (ain) return a;
    return b;
}
ARMEMU_INLINE uint64_t fp_fma_nan64(uint64_t a, uint64_t b, uint64_t c,
                                   uint32_t *fl) {
    int ain = fp64_is_nan(a), bin = fp64_is_nan(b), cin = fp64_is_nan(c);
    int asn = fp64_is_snan(a), bsn = fp64_is_snan(b), csn = fp64_is_snan(c);
    if (asn || bsn || csn) *fl |= ARMEMU_FPSR_IOC;
    int ainf = (a & 0x7FF0000000000000ull) == 0x7FF0000000000000ull &&
               (a & 0x000FFFFFFFFFFFFFull) == 0;
    int binf = (b & 0x7FF0000000000000ull) == 0x7FF0000000000000ull &&
               (b & 0x000FFFFFFFFFFFFFull) == 0;
    int azer = (a & 0x7FFFFFFFFFFFFFFFull) == 0;
    int bzer = (b & 0x7FFFFFFFFFFFFFFFull) == 0;
    if ((ainf && bzer) || (azer && binf)) {
        if (cin && !csn) { *fl |= ARMEMU_FPSR_IOC;
                           return ARMEMU_FP64_DEFAULT_NAN; }
    }
    if (csn) return fp64_quiet(c);
    if (asn) return fp64_quiet(a);
    if (bsn) return fp64_quiet(b);
    if (cin) return c;
    if (ain) return a;
    return b;
}

/* FCVT* 整数转换的舍入模式（ARM FCVTZS/PS/MS/AS 及其无符号变体）：
 * mode 0=Z(截断) 1=P(+inf) 2=M(-inf) 3=A(最近，ties away)。
 * 饱和/IOC/IXC 语义与原 FCVTZS/ZU 实现一致，仅「舍入到整数值」一步不同。 */
static uint64_t fp_fcvtr(int mode, int dest_wide, int unsign, double v,
                         uint32_t *fl) {
    uint64_t sat_pos = dest_wide ? 0x7FFFFFFFFFFFFFFFull : 0x7FFFFFFFu;
    uint64_t sat_neg = dest_wide ? 0x8000000000000000ull : 0x80000000ull;
    uint64_t sat_u   = dest_wide ? ~0ull : 0xFFFFFFFFull;
    double shi = dest_wide ? 9223372036854775808.0 : 2147483648.0;
    double uhi = dest_wide ? 18446744073709551616.0 : 4294967296.0;
    *fl = 0;
    if (isnan(v)) { *fl |= ARMEMU_FPSR_IOC; return 0; }
    if (isinf(v)) {
        *fl |= ARMEMU_FPSR_IOC;
        if (!unsign && v < 0) return sat_neg;
        if (unsign) return v > 0 ? sat_u : 0;
        return sat_pos;
    }
    double tv;
    switch (mode) {
        case 1:  tv = ceil(v);  break;                       /* P */
        case 2:  tv = floor(v); break;                       /* M */
        case 3: {                                            /* A：ties away */
            double ad = v < 0 ? -v : v;
            double t = floor(ad + 0.5);
            tv = v < 0 ? -t : t;
            break;
        }
        default: tv = trunc(v); break;                       /* Z */
    }
    int inexact = (tv != v);        /* 越界/无效时不叠加 IXC（Unicorn 实证） */
    if (unsign) {
        if (tv < 0.0) { *fl |= ARMEMU_FPSR_IOC; return 0; }
        if (tv >= uhi) { *fl |= ARMEMU_FPSR_IOC; return sat_u; }
        if (inexact) *fl |= ARMEMU_FPSR_IXC;
        return (uint64_t)tv;
    }
    if (tv < -shi) { *fl |= ARMEMU_FPSR_IOC; return sat_neg; }
    if (tv >= shi) { *fl |= ARMEMU_FPSR_IOC; return sat_pos; }
    if (inexact) *fl |= ARMEMU_FPSR_IXC;
    return (uint64_t)(int64_t)tv;
}

/* FRINT：mode 0=N 1=P 2=M 3=Z 4=A 5=X 6=I。N/X/I 跟随 FPCR.RMODE。 */
ARMEMU_INLINE int fp_guest_round_mode(const emu64 *e) {
    switch ((unsigned)((e->fpcr >> 23) & 3)) {
    case 1: return FE_UPWARD;
    case 2: return FE_DOWNWARD;
    case 3: return FE_TOWARDZERO;
    default: return FE_TONEAREST;
    }
}
static uint32_t fp_frint32(int mode, uint32_t b, int ftz, uint32_t *fl) {
    *fl = 0;
    if (fp32_is_nan(b)) {
        if (fp32_is_snan(b)) { *fl |= ARMEMU_FPSR_IOC; return fp32_quiet(b); }
        return b;
    }
    if (ftz && fp32_is_denorm(b)) {
        *fl |= ARMEMU_FPSR_IDC;
        b &= 0x80000000u;
    }
    feclearexcept(FE_ALL_EXCEPT);
    int saved = fegetround();
    volatile float vb = fp_u32_f32(b), vr = 0.0f;
    if (mode == 4) {                            /* ties away（手动公式，不报 IXC） */
        double d = (double)vb, ad = d < 0 ? -d : d;
        double t = floor(ad + 0.5);
        double r = d < 0 ? -t : t;
        vr = (float)r;
        return fp_f32_u32(vr);
    }
    /* N/X/I 用外层已设的 guest RMODE；P/M/Z 显式覆盖宿主舍入 */
    switch (mode) {
    case 1: fesetround(FE_UPWARD);      vr = nearbyintf(vb); fesetround(saved); break;
    case 2: fesetround(FE_DOWNWARD);    vr = nearbyintf(vb); fesetround(saved); break;
    case 3: fesetround(FE_TOWARDZERO);  vr = nearbyintf(vb); fesetround(saved); break;
    default: vr = nearbyintf(vb); break;
    }
    uint32_t hf = fp_host_flags();
    if (mode == 5) {                            /* FRINTX：不精确时置 IXC */
        *fl |= hf;
        if ((double)vr != (double)vb) *fl |= ARMEMU_FPSR_IXC;
    } else {                                    /* N/P/M/Z/I/A 不报 IXC */
        *fl |= hf & ~ARMEMU_FPSR_IXC;
    }
    return fp_f32_u32(vr);
}

/* ---- 标量 FP 解码 ---- */
typedef enum {
    FPF_NONE = 0, FPF_FMOVI, FPF_FMOVR, FPF_FADD, FPF_FSUB, FPF_FMUL,
    FPF_FNMUL,           /* 波53：乘积取负（libm hypot 命中
                         * fnmul d3,d5,d5=0x1E6588A3 落 EL0 SIGILL）*/
    FPF_FDIV, FPF_FABS, FPF_FNEG, FPF_FSQRT, FPF_FCMPT, FPF_FCCMPT,
    FPF_FCVT_SD, FPF_FCVT_DS, FPF_SCVTF, FPF_UCVTF, FPF_FCVTZS,
    FPF_FCVTZU, FPF_FCVTPS, FPF_FCVTPU, FPF_FCVTMS, FPF_FCVTMU,
    FPF_FCVTAS, FPF_FCVTAU, FPF_FRINT,
    FPF_FCSEL, FPF_UCVTF_R, FPF_SCVTF_R, FPF_FMAX, FPF_FMIN, FPF_FMA,
    FPF_FMAXNM, FPF_FMINNM,     /* 波52：标量 NaN-忽略型 max/min（system_server
                                  * libhwui SkTypeface_FreeType::MakeFromStream
                                  * 命中 0x1E217800=fminnm s0,s0,s1 落 EL0 SIGILL）*/
    FPF_FCVTZS_FX, FPF_FCVTZU_FX, /* 波52：定点浮点→整数（libart SignalCatcher
                                    * DumpPerformanceInfo 命中 0x9E59D800=
                                    * fcvtzu x0,d0,#10 落 EL0 SIGILL）*/
    FPF_FCVTZS_R, FPF_FCVTZU_R   /* 波37：FCVTZS/ZU 目的为 SIMD&FP 寄存器 */
} fpf_t;

typedef struct {
    fpf_t f;
    uint32_t sf, type, rm, rn, rd, op, cond;
    uint32_t e, zero;             /* FCMP：bit4=FCMPE，bit3=与 #0 比较 */
} fpdec;

static int fp_scalar_decode(uint32_t w, fpdec *d) {
    /* 波26：0x7E 顶字节只接纳「FP 寄存器内整数→FP」标量形式
     * （UCVTF <Sd>,<Sn>，init 实测 0x7e21d821/0x7e61d961）；其余 0x7E 词
     * （向量组）交回原分派链。 */
    if ((w & 0x7F000000u) != 0x1E000000u &&
        (w & 0xFF000000u) != 0x7E000000u &&
        (w & 0xFF000000u) != 0x5E000000u &&
        (w & 0xFF800000u) != 0x1F000000u) return -1;
    memset(d, 0, sizeof(*d));
    d->sf = (w >> 31) & 1;
    d->type = fld(w, 23, 22);
    d->rm = fld(w, 20, 16);
    d->rn = fld(w, 9, 5);
    d->rd = w & 31;
    d->op = fld(w, 15, 10);

    if ((w & 0x7F201FE0u) == 0x1E201000u) {          /* FMOV imm */
        d->f = FPF_FMOVI;
        return 0;
    }
    if ((w & 0x7F20FC00u) == 0x1E202800u) { d->f = FPF_FADD; return 0; }
    if ((w & 0x7F20FC00u) == 0x1E203800u) { d->f = FPF_FSUB; return 0; }
    if ((w & 0x7F20FC00u) == 0x1E200800u) { d->f = FPF_FMUL; return 0; }
    /* 波53：FNMUL（标量三操作数，bits15:10=101000；clang 基准：
     * fnmul d3,d5,d5=0x1E6588A3、fnmul s0,s1,s2=0x1E218820）。与 FMUL
     * 同掩码仅差 bit15。语义＝乘积位型整体翻转符号位（含 NaN/默认 NaN，
     * Unicorn 实证 build/w53/oracle_fnmul.log）。 */
    if ((w & 0x7F20FC00u) == 0x1E208800u) { d->f = FPF_FNMUL; return 0; }
    if ((w & 0x7F20FC00u) == 0x1E201800u) { d->f = FPF_FDIV; return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E204000u) { d->f = FPF_FMOVR; return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E20C000u) { d->f = FPF_FABS;  return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E21C000u) { d->f = FPF_FSQRT; return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E214000u) { d->f = FPF_FNEG;  return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E224000u) { d->f = FPF_FCVT_SD; return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E22C000u) { d->f = FPF_FCVT_DS; return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E220000u) { d->f = FPF_SCVTF;  return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E230000u) { d->f = FPF_UCVTF;  return 0; }
    /* 波26：UCVTF（标量，源为 FP 寄存器 lane 的无符号整数位型）。
     * 编码 sf 0 0 11110 type 0 0 0 0 0 1 Rn 01 1101 Rd
     * clang 基准：ucvtf s1,s1=0x7e21d821、ucvtf d1,d2=0x7e61d841。 */
    if ((w & 0xFF3FFC00u) == 0x7E21D800u && d->type < 2) {
        d->f = FPF_UCVTF_R; return 0;
    }
    /* 波34：SCVTF（标量，源为 FP 寄存器 lane 的有符号整数位型）。
     * 与 UCVTF_R 同编码空间，仅 bit30 区分符号（有符号=0/无符号=1）。
     * clang 基准：scvtf s1,s1=0x5e21d821、scvtf d1,d2=0x5e61d841。
     * Android netd 启动 libnetdutils 计时路径实测命中 0x5e61d821
     * （fcvtzs d1,d0 后接 scvtf d1,d1），原未实现 → EL0 undef → SIGILL。 */
    if ((w & 0xFF3FFC00u) == 0x5E21D800u && d->type < 2) {
        d->f = FPF_SCVTF_R; return 0;
    }
    /* 波37：FCVTZS/FCVTZU（标量，目的为 SIMD&FP 寄存器 lane）。
     * 编码 sf=U 1 11110 1 size 1 00001 Rn 000001 Rd；size(bit22)=0 S/1 D。
     * clang 基准：fcvtzs s1,s0=0x5EA1B801、fcvtzu s1,s0=0x7EA1B801、
     * fcvtzs d1,d0=0x5EE1B801、fcvtzu d1,d0=0x7EE1B801。
     * 现场：Android 服务命中 0x5EA1B801 落 EL0 undef（build/w37 长跑）。
     * 掩码 0x7FBFFC00 固定 bits31(U)/bits23:21/opcode/Rn/Rt 之外的位。 */
    if ((w & 0x7FBFFC00u) == 0x5EA1B800u) { d->f = FPF_FCVTZS_R; return 0; }
    if ((w & 0x7FBFFC00u) == 0x7EA1B800u) { d->f = FPF_FCVTZU_R; return 0; }
    /* 波34：标量 FMADD/FMSUB/FNMADD/FNMSUB（3 源乘加）。
     * 编码 sf 0 0 11111 type 0 o1 Rm o0 Ra Rn Rd；o1=bit21、o0=bit15。
     * clang 基准：fmadd d0,d3,d2,d1=0x1f420460、fmsub=…8460、
     * fnmadd=0x1f620460、fnmsub=0x1f628460；surfaceflinger 实测命中
     * fmadd d0,d3,d0,d2=0x1f400860（pc=7ea4a57610），原未实现 → SIGILL。 */
    if ((w & 0xFF800000u) == 0x1F000000u && ((w >> 23) & 1) == 0 &&
        ((w >> 22) & 3) < 2) {
        d->f = FPF_FMA;
        return 0;
    }
    /* 波26：FCSEL（FP 条件选择）。sf 0 0 11110 type 0 0 Rm cond 11 Rn Rd
     * （bits11:10=11；FCCMP/FCCMPE 为 01，互不重叠）。
     * clang 基准：fcsel s0,s2,s3,eq=0x1e230c40、d0,d2,d3,lt=0x1e63bc40。 */
    if ((w & 0xFF200C00u) == 0x1E200C00u && d->type < 2) {
        d->f = FPF_FCSEL;
        d->cond = fld(w, 15, 12);
        return 0;
    }
    /* 波26：FMAX/FMIN（标量 2 源）。sf 0 0 11110 type 0 0 Rm 0 1000 01 Rn Rd，
     * FMAX/FMIN 差 bits14:12（0x4800/0x5800）。NaN 传播/零符号见 fp_scalar_one。
     * clang 基准：fmax s1,s2,s3=0x1e234841、fmin d1,d2,d3=0x1e635841。 */
    if ((w & 0xFF20FC00u) == 0x1E204800u && d->type < 2) {
        d->f = FPF_FMAX; return 0;
    }
    if ((w & 0xFF20FC00u) == 0x1E205800u && d->type < 2) {
        d->f = FPF_FMIN; return 0;
    }
    /* 波52：FMAXNM/FMINNM（标量 2 源，bits14:12=110/111）。clang 基准：
     * fmaxnm s0,s0,s1=0x1E216800、fminnm s0,s0,s1=0x1E217800；d 置 bit22。
     * 与 FMAX/FMIN 同掩码不冲突（0x4800/0x5800/0x6800/0x7800）。 */
    if ((w & 0xFF20FC00u) == 0x1E206800u && d->type < 2) {
        d->f = FPF_FMAXNM; return 0;
    }
    if ((w & 0xFF20FC00u) == 0x1E207800u && d->type < 2) {
        d->f = FPF_FMINNM; return 0;
    }
    /* 波52：FCVTZS/FCVTZU（标量，定点小数位）。编码 sf 0 0 11110 type 1 1 0 U
     * scale Rn 1111 1 Rd；scale(bits15:10)=64-fbits。clang 基准：
     * fcvtzs w0,s0,#10=0x1E18D800、fcvtzu x0,d0,#10=0x9E59D800。
     * libart SignalCatcher DumpPerformanceInfo 实测命中后者原 SIGILL。 */
    if ((w & 0x7FBE0000u) == 0x1E180000u && d->type < 2) {
        d->f = ((w >> 16) & 1) ? FPF_FCVTZU_FX : FPF_FCVTZS_FX;
        return 0;
    }
    if ((w & 0x7F3FFC00u) == 0x1E380000u) { d->f = FPF_FCVTZS; return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E390000u) { d->f = FPF_FCVTZU; return 0; }
    /* FCVTPS/FCVTPU/FCVTMS/FCVTMU/FCVTAS/FCVTAU：编码经 clang 对拍
     * （单精度 x,s = 0x9E28/29/30/31/24/25 0000；双精度置 bit22）。 */
    if ((w & 0x7F3FFC00u) == 0x1E280000u) { d->f = FPF_FCVTPS; return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E290000u) { d->f = FPF_FCVTPU; return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E300000u) { d->f = FPF_FCVTMS; return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E310000u) { d->f = FPF_FCVTMU; return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E240000u) { d->f = FPF_FCVTAS; return 0; }
    if ((w & 0x7F3FFC00u) == 0x1E250000u) { d->f = FPF_FCVTAU; return 0; }
    {
        static const uint32_t rc[7] = {0x1E244000u, 0x1E24C000u, 0x1E254000u,
            0x1E25C000u, 0x1E264000u, 0x1E274000u, 0x1E27C000u};
        for (int i = 0; i < 7; i++)
            if ((w & 0x7F3FFC00u) == rc[i]) { d->f = FPF_FRINT; return 0; }
    }
    if ((w & 0x7FE0FC00u) == (0x1E202000u | ((uint32_t)d->type << 22))) {
        /* FCMP/FCMPE：Rm[20:16] 可变；Rd bit4=E、bit3=#0、低 3 位=0。
         * 掩码保留 bit21（base 0x1E202000 已含），仅清 Rm[20:16]。 */
        if ((d->rd & 0x7u) != 0) return -1;
        d->f = FPF_FCMPT;
        d->e = (d->rd >> 4) & 1;
        d->zero = (d->rd >> 3) & 1;
        return 0;
    }
    if ((w & 0x7F000C00u) == 0x1E000400u) {          /* FCCMP/FCCMPE */
        d->f = FPF_FCCMPT;
        d->cond = fld(w, 15, 12);
        return 0;
    }
    return -1;
}

/* 单条标量 FP 语义执行（假定宿主舍入模式已设为 guest RMODE）。 */
static int fp_scalar_one(emu64 *e, uint32_t w) {
    fpdec d;
    if (fp_scalar_decode(w, &d) != 0) return -2;
    uint32_t fl = 0;
    int wide = (d.type == 1);                 /* type=1 → Double 目的/源宽 */
    uint32_t r32 = 0;
    uint64_t r64 = 0;

    switch (d.f) {
    case FPF_FMOVI: {
        uint32_t imm8 = fld(w, 20, 13);
        int sign = (imm8 >> 7) & 1;
        int expf = (imm8 >> 4) & 7;
        int frac = imm8 & 0xF;
        double val = (1.0 + frac / 16.0) *
                     (double)(1ull << ((expf + 4) & 7)) / 8.0;   /* 2^(((exp+4)&7)-3) */
        val = sign ? -val : val;
        if (wide) { memset(e->fregs[d.rd], 0, 16); memcpy(e->fregs[d.rd], &(uint64_t){fp_f64_u64(val)}, 8); }
        else      { memset(e->fregs[d.rd], 0, 16); uint32_t v = fp_f32_u32((float)val); memcpy(e->fregs[d.rd], &v, 4); }
        return 0;
    }
    case FPF_FMOVR:
        /* 先快照源再清目的，避免 rd==rn 就地形式被清零（波41）。 */
        if (wide) {
            uint64_t r; memcpy(&r, e->fregs[d.rn], 8);
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r, 8);
        } else {
            uint32_t r; memcpy(&r, e->fregs[d.rn], 4);
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r, 4);
        }
        return 0;
    case FPF_FADD: case FPF_FSUB: case FPF_FMUL: case FPF_FNMUL:
    case FPF_FDIV: case FPF_FSQRT: {
        int op = d.f == FPF_FADD ? FPM_ADD : d.f == FPF_FSUB ? FPM_SUB :
                 d.f == FPF_FMUL ? FPM_MUL : d.f == FPF_FNMUL ? FPM_MUL :
                 d.f == FPF_FDIV ? FPM_DIV : FPM_SQRT;
        if (wide) {
            uint64_t a = 0, b = 0;
            memcpy(&a, e->fregs[d.rn], 8);
            if (op != FPM_SQRT) memcpy(&b, e->fregs[d.rm], 8);
            r64 = fp_raw64(op, a, b, fp_ftz(e), &fl);
            if (d.f == FPF_FNMUL) r64 ^= 0x8000000000000000ull;
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r64, 8);
        } else {
            uint32_t a = 0, b = 0;
            memcpy(&a, e->fregs[d.rn], 4);
            if (op != FPM_SQRT) memcpy(&b, e->fregs[d.rm], 4);
            r32 = fp_raw32(op, a, b, fp_ftz(e), &fl);
            if (d.f == FPF_FNMUL) r32 ^= 0x80000000u;
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r32, 4);
        }
        e->fpsr |= fl;
        return 0;
    }
    case FPF_FABS: case FPF_FNEG: {
        /* 与 Unicorn 金标准一致：纯符号位操作，SNaN 不 quiet、不置 IOC。 */
        if (wide) {
            uint64_t b; memcpy(&b, e->fregs[d.rn], 8);
            if (d.f == FPF_FABS) b &= 0x7FFFFFFFFFFFFFFFull;
            else                 b ^= 0x8000000000000000ull;
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &b, 8);
        } else {
            uint32_t b; memcpy(&b, e->fregs[d.rn], 4);
            if (d.f == FPF_FABS) b &= 0x7FFFFFFFu;
            else                 b ^= 0x80000000u;
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &b, 4);
        }
        return 0;
    }
    case FPF_FCVT_SD: {                           /* Sd = Dn */
        uint64_t b; memcpy(&b, e->fregs[d.rn], 8);
        int ftz = fp_ftz(e);
        if (ftz && fp64_is_denorm(b)) { fl |= ARMEMU_FPSR_IDC; b &= 0x8000000000000000ull; }
        if (fp64_is_snan(b)) { fl |= ARMEMU_FPSR_IOC; b = fp64_quiet(b); }
        feclearexcept(FE_ALL_EXCEPT);
        volatile double vd = fp_u64_f64(b);
        volatile float vr = (float)vd;
        fl |= fp_host_flags();
        r32 = fp_f32_u32(vr);
        if (ftz && fp32_is_denorm(r32)) { fl |= ARMEMU_FPSR_IDC; r32 &= 0x80000000u; }
        memset(e->fregs[d.rd], 0, 16);
        memcpy(e->fregs[d.rd], &r32, 4);
        e->fpsr |= fl;
        return 0;
    }
    case FPF_FCVT_DS: {                           /* Dd = Sn */
        uint32_t b; memcpy(&b, e->fregs[d.rn], 4);
        int ftz = fp_ftz(e);
        if (ftz && fp32_is_denorm(b)) { fl |= ARMEMU_FPSR_IDC; b &= 0x80000000u; }
        if (fp32_is_snan(b)) { fl |= ARMEMU_FPSR_IOC; b = fp32_quiet(b); }
        uint64_t r = fp_f64_u64((double)fp_u32_f32(b));
        memset(e->fregs[d.rd], 0, 16);
        memcpy(e->fregs[d.rd], &r, 8);
        e->fpsr |= fl;
        return 0;
    }
    case FPF_SCVTF: case FPF_UCVTF: {
        int unsign = (d.f == FPF_UCVTF);
        uint64_t src = rd_r(e, d.rn);
        int is64 = d.sf != 0;
        /* long double（x87 64 位尾数）可精确表示全部 int64/uint64，
         * 再一次性转到目的 FP 宽；IXC 用回比精确判定，避免宿主对
         * 负 int64 生成的多指令序列触发伪 INEXACT。 */
        long double lv = is64
            ? (unsign ? (long double)(uint64_t)src : (long double)(int64_t)src)
            : (unsign ? (long double)(uint32_t)src : (long double)(int32_t)src);
        if (wide) {
            volatile double vr = (double)lv;
            fl = ((long double)vr != lv) ? ARMEMU_FPSR_IXC : 0;
            uint64_t r = fp_f64_u64(vr);
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r, 8);
        } else {
            volatile float vr = (float)lv;
            fl = ((long double)vr != lv) ? ARMEMU_FPSR_IXC : 0;
            uint32_t r = fp_f32_u32(vr);
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r, 4);
        }
        e->fpsr |= fl;
        return 0;
    }
    case FPF_FCVTZS: case FPF_FCVTZU:
    case FPF_FCVTPS: case FPF_FCVTPU: case FPF_FCVTMS: case FPF_FCVTMU:
    case FPF_FCVTAS: case FPF_FCVTAU: {
        int unsign = (d.f == FPF_FCVTZU || d.f == FPF_FCVTPU ||
                      d.f == FPF_FCVTMU || d.f == FPF_FCVTAU);
        int mode = (d.f == FPF_FCVTPS || d.f == FPF_FCVTPU) ? 1 :
                   (d.f == FPF_FCVTMS || d.f == FPF_FCVTMU) ? 2 :
                   (d.f == FPF_FCVTAS || d.f == FPF_FCVTAU) ? 3 : 0;
        int ftz = fp_ftz(e);
        uint64_t res;
        if (wide) {
            uint64_t b; memcpy(&b, e->fregs[d.rn], 8);
            if (ftz && fp64_is_denorm(b)) { fl |= ARMEMU_FPSR_IDC; b &= 0x8000000000000000ull; }
            res = fp_fcvtr(mode, d.sf != 0, unsign, fp_u64_f64(b), &fl);
        } else {
            uint32_t b; memcpy(&b, e->fregs[d.rn], 4);
            if (ftz && fp32_is_denorm(b)) { fl |= ARMEMU_FPSR_IDC; b &= 0x80000000u; }
            res = fp_fcvtr(mode, d.sf != 0, unsign, (double)fp_u32_f32(b), &fl);
        }
        e->fpsr |= fl;
        if (d.sf) rd_w(e, d.rd, res);
        else      rd_w(e, d.rd, res & 0xFFFFFFFFu);
        return 0;
    }
    case FPF_FCVTZS_R: case FPF_FCVTZU_R: {
        /* 目的为 SIMD&FP 寄存器：结果整数的位型写入 lane（S=低 32b /
         * D=低 64b），128b 寄存器其余位清零；mode=0 向零舍入。 */
        int unsign = (d.f == FPF_FCVTZU_R);
        int wd = (w >> 22) & 1;
        int ftz = fp_ftz(e);
        uint64_t res;
        if (wd) {
            uint64_t b; memcpy(&b, e->fregs[d.rn], 8);
            if (ftz && fp64_is_denorm(b)) { fl |= ARMEMU_FPSR_IDC; b &= 0x8000000000000000ull; }
            res = fp_fcvtr(0, wd, unsign, fp_u64_f64(b), &fl);
        } else {
            uint32_t b; memcpy(&b, e->fregs[d.rn], 4);
            if (ftz && fp32_is_denorm(b)) { fl |= ARMEMU_FPSR_IDC; b &= 0x80000000u; }
            res = fp_fcvtr(0, wd, unsign, (double)fp_u32_f32(b), &fl);
        }
        e->fpsr |= fl;
        memset(e->fregs[d.rd], 0, 16);
        if (wd) memcpy(e->fregs[d.rd], &res, 8);
        else    memcpy(e->fregs[d.rd], &res, 4);
        return 0;
    }
    case FPF_FCVTZS_FX: case FPF_FCVTZU_FX: {
        /* 波52：定点转换 result = fpcvtz(v * 2^fbits)，scale=64-fbits。
         * 舍入/饱和/NaN 语义复用 fp_fcvtr（Unicorn oracle 见
         * build/w52/oracle_fcvtfx.log）。 */
        int unsign = (d.f == FPF_FCVTZU_FX);
        double sc = ldexp(1.0, 64 - (int)d.op);
        int ftz = fp_ftz(e);
        uint64_t res;
        if (wide) {
            uint64_t b; memcpy(&b, e->fregs[d.rn], 8);
            if (ftz && fp64_is_denorm(b)) { fl |= ARMEMU_FPSR_IDC; b &= 0x8000000000000000ull; }
            res = fp_fcvtr(0, d.sf != 0, unsign, fp_u64_f64(b) * sc, &fl);
        } else {
            uint32_t b; memcpy(&b, e->fregs[d.rn], 4);
            if (ftz && fp32_is_denorm(b)) { fl |= ARMEMU_FPSR_IDC; b &= 0x80000000u; }
            res = fp_fcvtr(0, d.sf != 0, unsign, (double)fp_u32_f32(b) * sc, &fl);
        }
        e->fpsr |= fl;
        if (d.sf) rd_w(e, d.rd, res);
        else      rd_w(e, d.rd, res & 0xFFFFFFFFu);
        return 0;
    }
    case FPF_FRINT: {
        int mode;
        switch (d.rm) {
        case 4: mode = (d.op == 0x10) ? 0 : 1; break;   /* N / P */
        case 5: mode = (d.op == 0x10) ? 2 : 3; break;   /* M / Z */
        case 6: mode = 4; break;                        /* A */
        default: mode = (d.op == 0x10) ? 5 : 6; break;  /* X / I */
        }
        if (wide) {
            uint64_t b; memcpy(&b, e->fregs[d.rn], 8);
            /* double 版复用 float 版会丢精度，这里直接内联 double 分支 */
            fl = 0;
            if (fp64_is_nan(b)) {
                if (fp64_is_snan(b)) { fl |= ARMEMU_FPSR_IOC; b = fp64_quiet(b); }
            } else {
                int ftz = fp_ftz(e);
                if (ftz && fp64_is_denorm(b)) { fl |= ARMEMU_FPSR_IDC; b &= 0x8000000000000000ull; }
                feclearexcept(FE_ALL_EXCEPT);
                int saved = fegetround();
                volatile double vd = fp_u64_f64(b), vr = 0.0;
                if (mode == 4) {
                    double dd = vd < 0 ? -vd : vd;
                    double tt = floor(dd + 0.5);
                    double rr = vd < 0 ? -tt : tt;
                    vr = rr;
                } else {
                    switch (mode) {
                    case 1: fesetround(FE_UPWARD);     vr = nearbyint(vd); fesetround(saved); break;
                    case 2: fesetround(FE_DOWNWARD);   vr = nearbyint(vd); fesetround(saved); break;
                    case 3: fesetround(FE_TOWARDZERO); vr = nearbyint(vd); fesetround(saved); break;
                    default: vr = nearbyint(vd); break;
                    }
                }
                uint32_t hf = fp_host_flags();
                if (mode == 5) {
                    fl |= hf;
                    if (vr != vd) fl |= ARMEMU_FPSR_IXC;
                } else {
                    fl |= hf & ~ARMEMU_FPSR_IXC;
                }
                b = fp_f64_u64(vr);
            }
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &b, 8);
        } else {
            uint32_t b; memcpy(&b, e->fregs[d.rn], 4);
            uint32_t r = fp_frint32(mode, b, fp_ftz(e), &fl);
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r, 4);
        }
        e->fpsr |= fl;
        return 0;
    }
    case FPF_FCMPT: {
        uint32_t nzb = 0;
        int use_zero = d.zero != 0;
        int fcpe = d.e != 0;
        if (wide) {
            uint64_t a, b = 0;
            memcpy(&a, e->fregs[d.rn], 8);
            if (!use_zero) memcpy(&b, e->fregs[d.rm], 8);
            if (fp64_is_nan(a) || fp64_is_nan(b)) {
                if (fp64_is_snan(a) || fp64_is_snan(b) || fcpe)
                    e->fpsr |= ARMEMU_FPSR_IOC;
                nzb = 3;
            } else {
                double da = fp_u64_f64(a), db = fp_u64_f64(b);
                nzb = (da > db) ? 2 : (da < db) ? 8 : 6;
            }
        } else {
            uint32_t a, b = 0;
            memcpy(&a, e->fregs[d.rn], 4);
            if (!use_zero) memcpy(&b, e->fregs[d.rm], 4);
            if (fp32_is_nan(a) || fp32_is_nan(b)) {
                if (fp32_is_snan(a) || fp32_is_snan(b) || fcpe)
                    e->fpsr |= ARMEMU_FPSR_IOC;
                nzb = 3;
            } else {
                double da = (double)fp_u32_f32(a), db = (double)fp_u32_f32(b);
                nzb = (da > db) ? 2 : (da < db) ? 8 : 6;
            }
        }
        e->nzcv = nzb;
        return 0;
    }
    case FPF_FCCMPT: {
        /* FCCMP/FCCMPE：cond 假写 imm5；真则按比较结果写 NZCV。
         * imm5=Rd[3:0]，bit4 区分 FCCMPE（best-effort，差分排除）。 */
        uint32_t a, b; uint32_t nib = 0; uint32_t flc = 0;
        if (wide) {
            uint64_t ua, ub;
            memcpy(&ua, e->fregs[d.rn], 8);
            memcpy(&ub, e->fregs[d.rm], 8);
            if (fp64_is_nan(ua) || fp64_is_nan(ub)) {
                if (fp64_is_snan(ua) || fp64_is_snan(ub) || (w >> 4 & 1))
                    flc |= ARMEMU_FPSR_IOC;
                nib = 3;
            } else {
                double da = fp_u64_f64(ua), db = fp_u64_f64(ub);
                nib = (da > db) ? 2 : (da < db) ? 8 : 6;
            }
        } else {
            memcpy(&a, e->fregs[d.rn], 4);
            memcpy(&b, e->fregs[d.rm], 4);
            if (fp32_is_nan(a) || fp32_is_nan(b)) {
                if (fp32_is_snan(a) || fp32_is_snan(b) || (w >> 4 & 1))
                    flc |= ARMEMU_FPSR_IOC;
                nib = 3;
            } else {
                double da = (double)fp_u32_f32(a), db = (double)fp_u32_f32(b);
                nib = (da > db) ? 2 : (da < db) ? 8 : 6;
            }
        }
        if (cond_ok(e->nzcv, d.cond)) {
            e->fpsr |= flc;                /* 条件不成立时跳过比较与标志
                                            * （Unicorn FCCMP 实测） */
            e->nzcv = nib;
        } else {
            e->nzcv = d.rd & 0xFu;
        }
        return 0;
    }
    case FPF_FCSEL: {
        /* FP 条件选择：cond 真取 Rn，否则取 Rm；按 sf/type 宽度复制，
         * 目的寄存器上半清零（与 Unicorn 对拍）。 */
        if (wide) {
            uint64_t a = 0, b = 0, r;
            memcpy(&a, e->fregs[d.rn], 8);
            memcpy(&b, e->fregs[d.rm], 8);
            r = cond_ok(e->nzcv, d.cond) ? a : b;
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r, 8);
        } else {
            uint32_t a = 0, b = 0, r;
            memcpy(&a, e->fregs[d.rn], 4);
            memcpy(&b, e->fregs[d.rm], 4);
            r = cond_ok(e->nzcv, d.cond) ? a : b;
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r, 4);
        }
        return 0;
    }
    case FPF_UCVTF_R: {
        /* UCVTF（标量）：源 lane 位型按无符号整数解释，转 FP。
         * long double 精确表示 32/64 位整数，再一次性舍入到目的宽。 */
        if (wide) {
            uint64_t b;
            memcpy(&b, e->fregs[d.rn], 8);
            long double lv = (long double)(uint64_t)b;
            volatile double vr = (double)lv;
            fl = ((long double)vr != lv) ? ARMEMU_FPSR_IXC : 0;
            uint64_t r = fp_f64_u64(vr);
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r, 8);
        } else {
            uint32_t b;
            memcpy(&b, e->fregs[d.rn], 4);
            long double lv = (long double)(uint32_t)b;
            volatile float vr = (float)lv;
            fl = ((long double)vr != lv) ? ARMEMU_FPSR_IXC : 0;
            uint32_t r = fp_f32_u32(vr);
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r, 4);
        }
        e->fpsr |= fl;
        return 0;
    }
    case FPF_SCVTF_R: {
        /* SCVTF（标量，FP 寄存器源）：与 UCVTF_R 同构，按有符号解释。 */
        if (wide) {
            uint64_t b;
            memcpy(&b, e->fregs[d.rn], 8);
            long double lv = (long double)(int64_t)b;
            volatile double vr = (double)lv;
            fl = ((long double)vr != lv) ? ARMEMU_FPSR_IXC : 0;
            uint64_t r = fp_f64_u64(vr);
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r, 8);
        } else {
            uint32_t b;
            memcpy(&b, e->fregs[d.rn], 4);
            long double lv = (long double)(int32_t)b;
            volatile float vr = (float)lv;
            fl = ((long double)vr != lv) ? ARMEMU_FPSR_IXC : 0;
            uint32_t r = fp_f32_u32(vr);
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r, 4);
        }
        e->fpsr |= fl;
        return 0;
    }
    case FPF_FMA: {
        /* 标量融合乘加：fp_fma32/64 提供 NaN/SNaN/IOC、宿主异常→FPSR、
         * 单次舍入与 FTZ（旧实现用 long double 比较 IXC，漏报且不置位）。 */
        int o1 = (int)fld(w, 21, 21), o0 = (int)fld(w, 15, 15);
        uint32_t ra = fld(w, 14, 10);
        int ftz = fp_ftz(e);
        fl = 0;
        if (wide) {
            uint64_t ub, vb, cb, rr;
            memcpy(&ub, e->fregs[d.rn], 8);
            memcpy(&vb, e->fregs[d.rm], 8);
            memcpy(&cb, e->fregs[ra], 8);
            rr = fp_fma64(ub, vb, cb, o1, o0, ftz, &fl);
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &rr, 8);
        } else {
            uint32_t ub, vb, cb, rr;
            memcpy(&ub, e->fregs[d.rn], 4);
            memcpy(&vb, e->fregs[d.rm], 4);
            memcpy(&cb, e->fregs[ra], 4);
            rr = fp_fma32(ub, vb, cb, o1, o0, ftz, &fl);
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &rr, 4);
        }
        e->fpsr |= fl;
        return 0;
    }
    case FPF_FMAX: case FPF_FMIN:
    case FPF_FMAXNM: case FPF_FMINNM: {
        int mx = (d.f == FPF_FMAX || d.f == FPF_FMAXNM);
        int nm = (d.f == FPF_FMAXNM || d.f == FPF_FMINNM);
        int ftz = fp_ftz(e);
        if (wide) {
            uint64_t a = 0, b = 0, r;
            memcpy(&a, e->fregs[d.rn], 8);
            memcpy(&b, e->fregs[d.rm], 8);
            int an = fp64_is_nan(a), bn = fp64_is_nan(b);
            if (an || bn) {
                /* 波52：NM 变体忽略 quiet NaN（返回另一操作数）；sNaN 仍传播
                 * （quiet 化并置 IOC）。Unicorn 2.1.4 oracle 逐组合实测，
                 * 见 build/w52/oracle_fminnm.log。 */
                if (nm) {
                    if (fp64_is_snan(a)) { fl |= ARMEMU_FPSR_IOC; r = fp64_quiet(a); }
                    else if (fp64_is_snan(b)) { fl |= ARMEMU_FPSR_IOC; r = fp64_quiet(b); }
                    else if (an && bn) r = a;         /* 双 quiet NaN：取 Rn */
                    else if (an) r = b;               /* 单 quiet NaN：取另一操作数 */
                    else r = a;
                } else {
                    if (fp64_is_snan(a) || fp64_is_snan(b)) fl |= ARMEMU_FPSR_IOC;
                    r = fp64_nan_result(a, b);
                }
            } else {
                if (ftz && (fp64_is_denorm(a) || fp64_is_denorm(b))) {
                    fl |= ARMEMU_FPSR_IDC;
                    if (fp64_is_denorm(a)) a &= 0x8000000000000000ull;
                    if (fp64_is_denorm(b)) b &= 0x8000000000000000ull;
                }
                double da = fp_u64_f64(a), db = fp_u64_f64(b);
                int pick_a = mx ? (da > db) : (da < db);
                int pick_b = mx ? (db > da) : (db < da);
                if (pick_a)       r = a;
                else if (pick_b)  r = b;
                else if (da == 0.0 && db == 0.0) {
                    int na = (a >> 63) & 1, nb = (b >> 63) & 1;
                    int neg = mx ? (na && nb) : (na || nb);
                    r = neg ? 0x8000000000000000ull : 0x0000000000000000ull;
                }
                else              r = a;
            }
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r, 8);
        } else {
            uint32_t a = 0, b = 0, r;
            memcpy(&a, e->fregs[d.rn], 4);
            memcpy(&b, e->fregs[d.rm], 4);
            int an = fp32_is_nan(a), bn = fp32_is_nan(b);
            if (an || bn) {
                /* 波52：同上（NM 语义，Unicorn oracle 实证）。 */
                if (nm) {
                    if (fp32_is_snan(a)) { fl |= ARMEMU_FPSR_IOC; r = fp32_quiet(a); }
                    else if (fp32_is_snan(b)) { fl |= ARMEMU_FPSR_IOC; r = fp32_quiet(b); }
                    else if (an && bn) r = a;
                    else if (an) r = b;
                    else r = a;
                } else {
                    if (fp32_is_snan(a) || fp32_is_snan(b)) fl |= ARMEMU_FPSR_IOC;
                    r = fp32_nan_result(a, b);
                }
            } else {
                if (ftz && (fp32_is_denorm(a) || fp32_is_denorm(b))) {
                    fl |= ARMEMU_FPSR_IDC;
                    if (fp32_is_denorm(a)) a &= 0x80000000u;
                    if (fp32_is_denorm(b)) b &= 0x80000000u;
                }
                float fa = fp_u32_f32(a), fb = fp_u32_f32(b);
                int pick_a = mx ? (fa > fb) : (fa < fb);
                int pick_b = mx ? (fb > fa) : (fb < fa);
                if (pick_a)       r = a;
                else if (pick_b)  r = b;
                else if (fa == 0.0f && fb == 0.0f) {
                    int na = (a >> 31) & 1, nb = (b >> 31) & 1;
                    int neg = mx ? (na && nb) : (na || nb);
                    r = neg ? 0x80000000u : 0x00000000u;
                }
                else              r = a;
            }
            memset(e->fregs[d.rd], 0, 16);
            memcpy(e->fregs[d.rd], &r, 4);
        }
        e->fpsr |= fl;
        return 0;
    }
    default:
        return -2;
    }
}

/* 解释器/JIT 共用的标量 FP 入口：成功置 PC=next；失败 -1（保留现场）；未认领 -2。 */
static int fp_scalar_exec(emu64 *e, uint32_t w, uint64_t next) {
    fpdec d;
    if (fp_scalar_decode(w, &d) != 0) return -2;
    int saved = fegetround();
    int gm = fp_guest_round_mode(e);
    if (gm != FE_TONEAREST) fesetround(gm);
    int rc = fp_scalar_one(e, w);
    fesetround(saved);
    if (rc == -2) return -2;
    if (rc != 0) return -1;
    e->pc = next;
    return 0;
}

/* ---- 波7a NEON / CSEL：与既有解释器同语义，JIT 亦复用 ---- */
typedef enum {
    NF_NONE = 0, NF_DUP, NF_MOVI, NF_LD1_ST1, NF_LD1S, NF_IVEC, NF_FVEC, NF_CSEL,
    NF_LONGSHL,                        /* SSHLL/SSHLL2/USHLL/USHLL2（波19） */
    NF_LDR,                            /* LD1R/LD2R/LD3R/LD4R（波19） */
    NF_SHLL,                           /* 波37：SHLL/SHLL2（无符号长移位别名） */
    NF_INSE,                           /* INS/MOV(element)（波20） */
    NF_PMULL,                          /* PMULL/PMULL2（波21：多项式乘，加密簇） */
    NF_WIDEN,                          /* UADDW/UADDW2（波26：无符号加宽加） */
    NF_CMHI,                           /* CMHI（波26：向量无符号大于比较） */
    NF_UQSUB,                          /* UQSUB（波26：无符号饱和减） */
    NF_CMTST,                          /* CMTST（波26：按位与非零测试） */
    NF_VNEG,                           /* NEG（波26：向量整数取负） */
    NF_LD234,                          /* LD2/LD3/LD4/ST2/ST3/ST4（波26：多结构交错） */
    NF_AES,                            /* AESE/AESD/AESMC/AESIMC（波27：AES 加密簇） */
    NF_SHA1,                           /* SHA1C/P/M/H/SU0/SU1（波27） */
    NF_SHA256,                         /* SHA256H/H2/SU0/SU1（波27） */
    NF_MOVG,                          /* MOV/FMOV(general)：向量 lane↔GPR（波27 推进必需） */
    NF_SHLS,                          /* SHL（标量 Dd,Dn,#imm）（波27 推进必需） */
    NF_CMGT,                          /* CMGT/CMGE（波31：有符号向量比较，寄存器版） */
    NF_FELM,                          /* 波42：按元素 FP 乘/乘加（FMUL/FMULX/FMLA/FMLS） */
    NF_ABS,                           /* 波42：ABS/SQABS/SQNEG（向量整数绝对值/饱和） */
    NF_PWFP                           /* 波42：pairwise FP 三操作数（FADDP/MAXP/MINP/MAXNMP/MINNMP） */
} nf_t;

typedef struct {
    nf_t f;
    uint32_t kind;          /* IVEC: 0=add 1=sub 2=mul；FVEC: 0=fadd 1=fsub
                             * 2=fmul 3=fabs 4=fneg 5=fcmeq 6=fcmgt 7=fcmge
                             * FELM: 0=FMUL 1=FMULX 2=FMLA 3=FMLS
                             * ABS: 0=ABS 1=SQABS 2=SQNEG
                             * PWFP: 0=FADDP 1=FMAXP 2=FMINP
                             *       3=FMAXNMP 4=FMINNMP */
    int imm0;               /* 比较类：操作数 #0；FELM：非 0 = 标量形式 */
    uint32_t cond;          /* CSEL 条件 */
} ndec;

static int neon_decode(uint32_t w, ndec *d) {
    memset(d, 0, sizeof(*d));
    /* DUP（scalar / element），沿用既有解释器门 */
    if ((((w >> 21) & 0x7FF) == 0x270 || ((w >> 21) & 0x7FF) == 0x070) &&
        ((w >> 26) & 1) == 1) {
        uint32_t opc = (w >> 10) & 0x3F;
        if (opc == 3 || opc == 1) { d->f = NF_DUP; return 0; }
        return -1;
    }
    /* MOVI/MVNI/ORR/BIC 立即数，沿用既有解释器门；cmode=0xF 是
     * FMOV（向量立即数），不在此覆盖范围，交回原分派。 */
    /* 波17：补 top-byte 0x2F（标量 MOVI Dd / cmode=0xE，init 实测
     * movi d0,#0xffffffff = 0x2F00E5E0；clang 基准 tests/movi_scalar_w17.S）。
     * Q=0 的 8B 形式编码同为 0x2F…（movi v0.8b/#0 = 0x2F00E400）。 */
    /* 波21：增加 size=bits23:22==0 约束。原门缺该位，把 USHR/SSHR/SHL 等
     * 「立即数移位」族（size≠0，如 ushr v0.2d,v1.2d,#63=0x6F410420）误吞为
     * MOVI，neon_movi_one 产出垃圾 → BoringSSL gcm_init_neon 的 Htable 错、
     * AES-GCM KAT tag 不匹配（实测 tag 前 32B 密文正确、仅 tag 错）。
     * MOVI 向量/标量立即数编码的 bits23:22 恒为 00。 */
    if ((((w >> 24) & 0xFF) == 0x0F || ((w >> 24) & 0xFF) == 0x2F ||
         ((w >> 24) & 0xFF) == 0x4F || ((w >> 24) & 0xFF) == 0x6F) &&
        ((w >> 22) & 3) == 0 &&
        ((w >> 10) & 1) == 1 && ((w >> 19) & 7) == 0 &&
        ((w >> 12) & 0xF) != 0xF) {
        d->f = NF_MOVI;
        return 0;
    }
    /* 波19：SSHLL/SSHLL2/USHLL/USHLL2（long shift left；init 实测
     * ushll v1.8h,v1.8b,#0=0x2F08A421）。编码 0 Q U 01111 00 immh:immb
     * 010001 Rn Rd：Q=b30（“2” 后缀，取 Vn 高 64 位）、U=b29（1=无符号/
     * 0=有符号）、immh=bits[22:19]（非 0；为 0 时本编码空间归 MOVI/MVNI，
     * 已被上一扇门消费）。必须置于 MOVI 门之后，避免 immh=0 被误吞。
     * 目的排列 .8H/.4S/.2D 占满 128 位；Q 只选源半区，不存在高位清零语义。 */
    if ((w & 0x9FC0FC00u) == 0x0F00A400u && ((w >> 19) & 0xF) != 0) {
        d->f = NF_LONGSHL;
        return 0;
    }
    /* 波37：SHLL/SHLL2（ARM ARM 中 SHLL 为 USHLL 的别名，零扩展后左移
     * esize）。clang 基准：shll v0.8h,v1.8b,#8=0x2E213820、
     * shll2=0x6E213820；.4s<-.4h=0x2E613820；.2d<-.2s=0x2EA13820。
     * 现场：zygote 执行 `shll v0.8h,v1.8b,#8`=0x2E213820 落 EL0 undef
     * → SIGILL（build/w37/long-j0-w37h.err:244）。 */
    if ((w & 0xBF3FFC00u) == 0x2E213800u && ((w >> 22) & 3) != 3) {
        d->f = NF_SHLL;
        return 0;
    }
    /* 波19：LD1R/LD2R/LD3R/LD4R（load one structural element and replicate；
     * init 实测 ld1r {v3.4s},[x9],#4=0x4DDFC923）。编码 0 Q 0 01101
     * wb 1 nstruct(2) Rm/31 size 11 0 Rn Rt：nstruct=1+bit21+2*bit13，
     * bit23=写回（1=后变址），bits20:16=Rm（全 1 = 立即数后变址，增量
     * nstruct*esz；否则 X[m]），size=bits11:10。Q=b30 定 8B/16B 数据宽度。
     * 无对应 ST1R 指令。 */
    if ((w & 0xBF40D000u) == 0x0D40C000u) {
        d->f = NF_LDR;
        return 0;
    }
    /* 波20：INS/MOV(element)——拷贝单个向量 lane 并保留其余 lane。
     * linker 过后 init 实测 `mov v4.d[0],v3.d[1]`=0x6E084464 落 EL0
     * undef → SIGILL。clang 全索引编码基准拟合：Q 必须为 1；
     * k=ctz(Rm) 定元素字节宽 sz=1<<k；dest=Rm>>(k+1)；src=insn>>(11+k)。 */
    if ((w & 0xBFE08400u) == 0x2E000400u) {
        d->f = NF_INSE;
        return 0;
    }
    /* LD1/ST1 多结构（无写回 / 后变址写回）。波20：原掩码 0xBFBF0C00 把
     * bits11:10（size=.8b/.16b/.4h/.8h/.2s/.4s/.1d/.2d）固定为 0，只有
     * Q=1 size=0 的满宽形式被认领；init 实测 `ld1 {v18.2d,v19.2d,v20.2d,
     * v21.2d},[x10]`=0x4C402D52（size=3）落 EL0 undef → SIGILL。结构宽度
     * 恒等于寄存器宽（Q=0 8B / Q=1 16B），neon_ldst1_one 按 per 读取不变。 */
    if ((w & 0xBFBF0000u) == 0x0C000000u ||
        (w & 0xBF800000u) == 0x0C800000u) {
        /* 波26：opcode nib 区分 LD1（7/A/6/2，按寄存器整存）与
         * LD2/LD3/LD4/ST2/ST3/ST4（8/4/0，lane 交错多结构）。 */
        uint32_t nib = fld(w, 15, 12);
        d->f = (nib == 0 || nib == 4 || nib == 8) ? NF_LD234 : NF_LD1_ST1;
        return 0;
    }
    /* LD1/ST1 单结构 lane 形式：0 Q 0 0 1 1 0 1 ...；Q/bit21/bit13/size/
     * index/Rm/Rt 均为变量位。波18：init 实测 `ld1 {v0.s}[0],[x9]`
     * =0x0D408120 曾落 EL0 undef → SIGILL kill-init。 */
    if ((w & 0xBF9F0000u) == 0x0D000000u) {
        d->f = NF_LD1S;
        return 0;
    }
    /* 整数向量 ADD/SUB/MUL */
    if ((w & 0xBF20FC00u) == 0x0E208400u) { d->f = NF_IVEC; d->kind = 0; return 0; }
    if ((w & 0xBF20FC00u) == 0x2E208400u) { d->f = NF_IVEC; d->kind = 1; return 0; }
    if ((w & 0xBF20FC00u) == 0x0E209C00u) { d->f = NF_IVEC; d->kind = 2; return 0; }
    /* 波19：MLA/MLS（vector，init 实测 mla v2.4s,v3.4s,v5.4s=0x4EA59462）。
     * U=b29：0=MLA（累加）、1=MLS（累减）；size=b23:22（仅 B/H/S，无 .2d）。 */
    if ((w & 0x9F20FC00u) == 0x0E209400u) {
        d->f = NF_IVEC;
        d->kind = ((w >> 29) & 1) ? 4 : 3;
        return 0;
    }
    /* 波21：PMULL/PMULL2（vector）。两族编码（GNU as/capstone/QEMU 基准）：
     *  A) size=00：.8H <-.8B，按**字节 lane** 多项式乘（等价 ARMv7 VMULL.P8）：
     *     Vd.h[k] = poly8(Vn.b[k], Vm.b[k])；Q=1(PMULL2) 取源高 8 字节。
     *     PMULL =0x0E20E000 / PMULL2=0x4E20E000（mask 0xFFE0FC00）。
     *  B) size=11：.1Q <-.1D，64×64 进位无关乘（long）：Vd = clmul64(源低/
     *     高 64 位)。PMULL =0x0EE0E000 / PMULL2=0x4EE0E000。
     * 波20 停点 `pmull v16.8h,v16.8b,v3.8b`=0x0E23E210 属 A 族（libnetd_
     * resolv ring ghash-neon 用）；B 族由 libcrypto/BoringSSL ghashv8 使用。
     * 原实现曾把 A 族误作 B 族 64×64 长乘，导致 GHASH/KAT 失败，已纠正。
     * 实证：qemu-aarch64-static 8.2.2 + GNU as 编码（build/w21-pmull-qemu.txt）。 */
    if ((w & 0xFFE0FC00u) == 0x0E20E000u ||
        (w & 0xFFE0FC00u) == 0x4E20E000u) {
        d->f = NF_PMULL;
        d->kind = (w >> 30) & 1;           /* 0=低 8 字节，1=高 8 字节 */
        return 0;
    }
    if ((w & 0xFFE0FC00u) == 0x0EE0E000u ||
        (w & 0xFFE0FC00u) == 0x4EE0E000u) {
        d->f = NF_PMULL;
        d->kind = 2 + ((w >> 30) & 1);     /* 2=低 64 位长乘，3=高 64 位长乘 */
        return 0;
    }
    /* 波27：ARMv8 加密扩展。掩码由 clang -march=armv8-a+crypto 寄存器全组合
     * 扫描拟合（build/w27/enc*.S、sweep）：AESE/AESD/AESMC/AESIMC 与
     * SHA1H/SHA1SU1/SHA256SU0 固定 bits[20:16]=0（无 Rm 域）；其余三操作数
     * 形式固定 bits[23:22]=size=00、bits[21]=0。语义基准 QEMU crypto_helper.c
     * （AESE=SR(SB(Vd^Vn))、AESD=ISR(ISB(Vd^Vn))、AESMC=MC、AESIMC=IMC；
     * SHA1C/P/M 会回写 Vn.S[0]），并经 FIPS-197/FIPS-180 组合 KAT 复核。 */
    if ((w & 0xFFFFFC00u) == 0x4E284800u) { d->f = NF_AES;   d->kind = 0; return 0; }
    if ((w & 0xFFFFFC00u) == 0x4E285800u) { d->f = NF_AES;   d->kind = 1; return 0; }
    if ((w & 0xFFFFFC00u) == 0x4E286800u) { d->f = NF_AES;   d->kind = 2; return 0; }
    if ((w & 0xFFFFFC00u) == 0x4E287800u) { d->f = NF_AES;   d->kind = 3; return 0; }
    if ((w & 0xFFE0FC00u) == 0x5E000000u) { d->f = NF_SHA1;  d->kind = 0; return 0; } /* SHA1C */
    if ((w & 0xFFE0FC00u) == 0x5E001000u) { d->f = NF_SHA1;  d->kind = 1; return 0; } /* SHA1P */
    if ((w & 0xFFE0FC00u) == 0x5E002000u) { d->f = NF_SHA1;  d->kind = 2; return 0; } /* SHA1M */
    if ((w & 0xFFE0FC00u) == 0x5E003000u) { d->f = NF_SHA1;  d->kind = 3; return 0; } /* SHA1SU0 */
    if ((w & 0xFFFFFC00u) == 0x5E280800u) { d->f = NF_SHA1;  d->kind = 4; return 0; } /* SHA1H */
    if ((w & 0xFFFFFC00u) == 0x5E281800u) { d->f = NF_SHA1;  d->kind = 5; return 0; } /* SHA1SU1 */
    if ((w & 0xFFE0FC00u) == 0x5E004000u) { d->f = NF_SHA256; d->kind = 0; return 0; } /* SHA256H */
    if ((w & 0xFFE0FC00u) == 0x5E005000u) { d->f = NF_SHA256; d->kind = 1; return 0; } /* SHA256H2 */
    if ((w & 0xFFFFFC00u) == 0x5E282800u) { d->f = NF_SHA256; d->kind = 2; return 0; } /* SHA256SU0 */
    if ((w & 0xFFE0FC00u) == 0x5E006000u) { d->f = NF_SHA256; d->kind = 3; return 0; } /* SHA256SU1 */
    /* 波27 推进：MOV/FMOV（general）向量 lane ↔ GPR。clade 编码与 INS 同空间
     * （U=0），D lane 为独立基字；由 clang 基准 + capstone 扫描拟合。
     *  toV（W/X→V lane）：mask 0xFFE0FC00 val 0x4E001C00；
     *  toG（V lane→W/X）：val 0x0E003C00；D lane：0x9EAF0000/0x9EAE0000
     *  （bits[20:16]=1111/1110，无 lane0 编码，lane0 走标量别名）。 */
    if ((w & 0xFFE0FC00u) == 0x4E001C00u) { d->f = NF_MOVG; d->kind = 0; return 0; }
    if ((w & 0xFFE0FC00u) == 0x0E003C00u) { d->f = NF_MOVG; d->kind = 1; return 0; }
    if ((w & 0xFFFFFC00u) == 0x9EAF0000u) { d->f = NF_MOVG; d->kind = 2; return 0; }
    if ((w & 0xFFFFFC00u) == 0x9EAE0000u) { d->f = NF_MOVG; d->kind = 3; return 0; }
    /* MOV（to scalar）：b/h/s/d 标量 FP 寄存器 ← 向量 lane；编码与 INS 同
     * imm5 方案，仅写 Vd 低 sz 字节（其余保持）。capstone 扫描拟合。 */
    if ((w & 0xFFE0FC00u) == 0x5E000400u) { d->f = NF_MOVG; d->kind = 4; return 0; }
    /* SHL <Dd>, <Dn>, #shift：标量 64 位左移（与向量 SHL 同 immh:immb
     * 方案，仅低 64 位参与/写入）。clang/capstone 基准。 */
    if ((w & 0xFF80FC00u) == 0x5F005400u) { d->f = NF_SHLS; return 0; }
    /* 波26：AdvSIMD widening/比较族（init.text 静态扫描实测编码）。
     * 共同编码空间 0 Q U 01110 size 10 Rm opc(6) Rn Rd；opc 区分：
     *   UADDW/UADDW2 = 000100（U=1，Q=高半源）；CMHI = 001101；
     *   UQSUB = 001011；CMTST = 100011（U=0）；NEG = 101110（U=1）。
     * clang 基准：uaddw v0.2d,v1.2d,v2.2s=0x2ea21020、
     * cmhi v0.4s,v1.4s,v2.4s=0x6ea23420、uqsub=0x6ea22c20、
     * cmtst=0x4ea28c20、neg v0.2d,v1.2d=0x6ee0b820。 */
    if ((w & 0xBF20FC00u) == 0x2E201000u) { d->f = NF_WIDEN; return 0; }
    if ((w & 0xBF20FC00u) == 0x2E203400u) { d->f = NF_CMHI;  return 0; }
    /* 波31：CMGT/CMGE 寄存器版（有符号）。clang 基准：
     *   cmgt v0.2d,v0.2d,v3.2d=0x4EE33400；cmge v0.16b,v1.16b,v2.16b=0x4E223C20。
     * Android 实测未实现 → EL0 undef 注入 SIGILL（build/w31/runD.err）。 */
    if ((w & 0xBF20FC00u) == 0x0E203400u) { d->f = NF_CMGT; d->kind = 0; return 0; }
    if ((w & 0xBF20FC00u) == 0x0E203C00u) { d->f = NF_CMGT; d->kind = 1; return 0; }
    if ((w & 0xBF20FC00u) == 0x2E202C00u) { d->f = NF_UQSUB; return 0; }
    if ((w & 0xBF20FC00u) == 0x0E208C00u) { d->f = NF_CMTST; return 0; }
    if ((w & 0xBF20FC00u) == 0x2E20B800u) { d->f = NF_VNEG;  return 0; }
    /* FP 向量（3-same 与 2-reg-misc #0） */
    if ((w & 0xBFA0FC00u) == 0x0E20D400u) { d->f = NF_FVEC; d->kind = 0; return 0; }
    if ((w & 0xBFA0FC00u) == 0x0EA0D400u) { d->f = NF_FVEC; d->kind = 1; return 0; }
    if ((w & 0xBFA0FC00u) == 0x2E20DC00u) { d->f = NF_FVEC; d->kind = 2; return 0; }
    if ((w & 0xBFB0FC00u) == 0x0EA0F800u) { d->f = NF_FVEC; d->kind = 3; return 0; }
    if ((w & 0xBFB0FC00u) == 0x2EA0F800u) { d->f = NF_FVEC; d->kind = 4; return 0; }
    if ((w & 0xBFA0FC00u) == 0x0E20E400u) { d->f = NF_FVEC; d->kind = 5; return 0; }
    if ((w & 0xBFA0FC00u) == 0x2EA0E400u) { d->f = NF_FVEC; d->kind = 6; return 0; }
    if ((w & 0xBFA0FC00u) == 0x2E20E400u) { d->f = NF_FVEC; d->kind = 7; return 0; }
    if ((w & 0xBFB0FC00u) == 0x0EA0D800u) { d->f = NF_FVEC; d->kind = 5; d->imm0 = 1; return 0; }
    if ((w & 0xBFB0FC00u) == 0x0EA0C800u) { d->f = NF_FVEC; d->kind = 6; d->imm0 = 1; return 0; }
    if ((w & 0xBFB0FC00u) == 0x2EA0C800u) { d->f = NF_FVEC; d->kind = 7; d->imm0 = 1; return 0; }
    /* 波42：AdvSIMD 按元素 FP 乘/乘加（FMUL/FMULX/FMLA/FMLS，标量+向量）。
     * 编码 0 Q U 0 1111 size L M Vm opcode H 0 Rn Rd（Q=bit30、U=bit29、
     * size=bits23:22、opcode=bits15:12、H=bit11；bits14:13 与 bit10 固定 0）。
     * 顶字节：向量 0x0F/0x2F/0x4F/0x6F，标量 0x5F/0x7F。
     * 现场：zygote preloadClasses 命中 fmul v1.2s,v5.2s,v1.s[0]
     * =0x0F8190A1 落 EL0 undef → SIGILL（build/w40/long-j0-w40.tee L2710）。
     * size 01 未分配；H（size=00）本轮不认领（无 FP16 算术模型），交回原
     * 分派保持显式非法，列结构性缺口。 */
    {
        uint32_t top = w >> 24;
        uint32_t op = (w >> 12) & 0xF;
        uint32_t u = (w >> 29) & 1;
        int is_vec = (top == 0x0F || top == 0x2F ||
                      top == 0x4F || top == 0x6F);
        int is_sca = (top == 0x5F || top == 0x7F);
        if ((is_vec || is_sca) && ((w >> 10) & 1) == 0 &&
            ((w >> 22) & 3) != 1 &&
            ((w >> 22) & 3) != 0 &&      /* H/FP16：本轮显式非法（见上） */
            (op == 9 || ((op == 1 || op == 5) && u == 0))) {
            d->f = NF_FELM;
            d->kind = op == 9 ? (u ? 1 : 0) : (op == 1 ? 2 : 3);
            d->imm0 = is_sca;
            return 0;
        }
    }
    /* 波42：ABS/SQABS/SQNEG（向量整数绝对值 / 饱和绝对值 / 饱和取负）。
     * clang 基准：abs v0.4s,v1.4s=0x4EA0B820、sqabs=0x4EA07820、
     * sqneg=0x6EA07820；编码 0 Q U 01110 size 1 op(1011/0111) 1 Rn Rd，
     * bit21=1。普通 NEG 已由既有 NF_VNEG 处理，不在此重复。 */
    /* 掩码收紧到 bits23:20（含固定 bit21=1、bit20=0）与 bits15:10，
     * 避免把 ADDV（0x0E31B800，同 U=0/op=101110 空间）误吞为 ABS。 */
    {
        uint32_t pat = w & 0xBFF0FC00u;
        uint32_t sz = (w >> 22) & 3;
        if (pat == (0x0E20B800u | (sz << 22))) {
            d->f = NF_ABS; d->kind = 0; return 0;
        }
        if (pat == (0x0E207800u | (sz << 22))) {
            d->f = NF_ABS; d->kind = 1; return 0;
        }
        if (pat == (0x2E207800u | (sz << 22))) {
            d->f = NF_ABS; d->kind = 2; return 0;
        }
    }
    /* 波42：pairwise FP 三操作数（FADDP/FMAXP/FMINP/FMAXNMP/FMINNMP）。
     * clang 基准：faddp .4s=0x6E22D420、.2d=0x6E62D420；fmaxp=…F420、
     * fminp=…F420+bit23、fmaxnmp=…C420、fminnmp=…C420+bit23。
     * 布局 0 Q U=1 0 1110 fmn size 1 op(D/F/C) 1 Rm(5) Rn Rd；
     * 目的低半=Vn 相邻对结果、高半=Vm 相邻对结果。 */
    {
        static const uint32_t pwb[5] = {
            0x2E20D400u, 0x2E20F400u, 0x2EA0F400u,
            0x2E20C400u, 0x2EA0C400u
        };
        uint32_t q = (w >> 30) & 1, fsz = (w >> 22) & 1;
        uint32_t rm = (w >> 16) & 0x1F, rn = (w >> 5) & 31, rd = w & 31;
        for (int k = 0; k < 5; k++) {
            if (w == (pwb[k] | (q << 30) | (fsz << 22) |
                      (rm << 16) | (rn << 5) | rd)) {
                d->f = NF_PWFP; d->kind = (uint32_t)k; return 0;
            }
        }
    }
    /* CSEL/CSINC/CSINV/CSNEG（含别名） */
    if ((w & 0x1FE00000u) == 0x1A800000u) {
        d->f = NF_CSEL;
        d->cond = fld(w, 15, 12);
        return 0;
    }
    return -1;
}

static int neon_dup_one(emu64 *e, uint32_t insn) {
    uint32_t opc = (insn >> 10) & 0x3F;
    int q = (insn >> 30) & 1;
    uint32_t imm5 = (insn >> 16) & 0x1F;
    uint32_t rn = fld(insn, 9, 5), rd = insn & 31;
    int p = -1;
    for (int i = 0; i < 5; i++)
        if (imm5 & (1u << i)) { p = i; break; }
    if (p < 0) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    int esize = 1 << (p + 3);
    int idx = imm5 >> (p + 1);
    int bytes = q ? 16 : 8;
    int nlane = bytes * 8 / esize;
    uint8_t tmp[8] = {0};
    if (opc == 3) {
        uint64_t v = rd_r(e, rn);
        memcpy(tmp, &v, esize / 8);
    } else {
        memcpy(tmp, e->fregs[rn] + idx * (esize / 8), esize / 8);
    }
    memset(e->fregs[rd], 0, 16);
    for (int i = 0; i < nlane; i++)
        memcpy(e->fregs[rd] + i * (esize / 8), tmp, esize / 8);
    return 0;
}

static int neon_movi_one(emu64 *e, uint32_t insn) {
    uint32_t cmode = (insn >> 12) & 0xF;
    /* imm8 = abc:defgh，实测映射：abc=bits[18:16]、defgh=bits[9:5]。 */
    uint32_t imm8 = ((insn >> 5) & 0x1F) | (((insn >> 16) & 7) << 5);
    int q = (insn >> 30) & 1;
    int op = (insn >> 29) & 1;
    int rd = insn & 31;
    int bytes = q ? 16 : 8;
    uint8_t out[16];
    memset(out, 0, 16);

    if (cmode == 0xF) {                       /* FMOV 向量立即数，不在范围内 */
        e->last_err = ARMEMU_ERR_ILLEGAL_INSN;
        return -1;
    }
    if (cmode == 0xE) {                       /* 2D：op=0 字节复制；op=1 位展开 */
        if (!op) {
            for (int i = 0; i < bytes; i++) out[i] = (uint8_t)imm8;
        } else {
            for (int i = 0; i < bytes; i++)
                out[i] = (imm8 & (1u << (i & 7))) ? 0xFF : 0x00;
        }
        memcpy(e->fregs[rd], out, 16);
        return 0;
    }

    uint32_t lane;
    int nb;
    switch (cmode & 0xE) {
    case 0x0: case 0x2: case 0x4: case 0x6:
        lane = (uint32_t)(imm8 << (((cmode >> 1) & 3) * 8));
        nb = 4;
        break;
    case 0x8: case 0xA:
        lane = (uint16_t)(imm8 << (((cmode >> 1) & 1) * 8));
        nb = 2;
        break;
    case 0xC:
        /* MSL#8/#16：低 8/16 位为全 1，高位放 imm8。 */
        if (cmode & 1) lane = ((uint32_t)imm8 << 16) | 0x0000FFFFu;
        else           lane = ((uint32_t)imm8 << 8) | 0x000000FFu;
        nb = 4;
        break;
    default:
        e->last_err = ARMEMU_ERR_ILLEGAL_INSN;
        return -1;
    }
    uint8_t pat[16];
    memset(pat, 0, 16);
    for (int off = 0; off < bytes; off += nb)
        memcpy(pat + off, &lane, nb);

    uint8_t src[16];
    memcpy(src, e->fregs[rd], 16);
    int kind = (cmode & 1) ? (op ? 3 : 2) : (op ? 1 : 0);
    for (int i = 0; i < bytes; i++) {
        switch (kind) {
        case 0: out[i] = pat[i]; break;
        case 1: out[i] = (uint8_t)~pat[i]; break;
        case 2: out[i] = (uint8_t)(src[i] | pat[i]); break;
        default: out[i] = (uint8_t)(src[i] & ~pat[i]); break;
        }
    }
    memcpy(e->fregs[rd], out, 16);
    return 0;
}

/* LD1/ST1 多结构：返回 0 成功 / 2 成功且含存储 / -1 失败 */
static int neon_ldst1_one(emu64 *e, uint32_t insn) {
    int post = (insn & 0x00800000u) != 0;      /* bit23：后变址形式 */
    uint32_t rt = insn & 31, rn = (insn >> 5) & 31;
    int q = (insn >> 30) & 1;
    int L = (insn >> 22) & 1;
    uint32_t nib = (insn >> 12) & 0xF;
    int nregs = nib == 7 ? 1 : nib == 0xA ? 2 : nib == 6 ? 3 : nib == 2 ? 4 : 0;
    if (nregs == 0) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    int per = q ? 16 : 8;
    int bytes = nregs * per;
    uint64_t base = base_r(e, rn);
    uint64_t rm = fld(insn, 20, 16);
    int ok = 1;
    for (int i = 0; i < nregs && ok; i++) {
        uint32_t reg = (rt + i) & 31;
        uint64_t addr = base + (uint64_t)i * per;
        if (L) memset(e->fregs[reg], 0, 16);
        for (int off = 0; off < per && ok; off += 8) {
            int chunk = per - off < 8 ? per - off : 8;
            uint64_t v;
            if (L) {
                ok = mem_read(e, addr + off, chunk, &v) == 0;
                if (ok) memcpy(e->fregs[reg] + off, &v, chunk);
            } else {
                uint64_t seq = e->jit_seq;
                memcpy(&v, e->fregs[reg] + off, chunk);
                ok = mem_write(e, addr + off, chunk, v) == 0;
                if (!ok) e->jit_fault = 1;
                else if (e->jit_seq != seq) e->jit_smc = 1;
            }
        }
    }
    if (!ok) return -1;
    if (post)
        base_w(e, rn, base_r(e, rn) +
               (rm == 31 ? (uint64_t)bytes : rd_r(e, (int)rm)));
    return L ? 0 : 2;
}

/* LD1/ST1 单结构 lane（一个寄存器的一个元素与内存互换）。
 * 字段（clang 编码基准逐索引实测）：L=bit22，nstruct=1+bit21+2*bit13，
 *   Rn=bits[9:5]，Rt=bits[4:0]。tag=bits[15:10] 组合编码 (类型,index低位)：
 *     tag<=7                 -> B，idx_low=tag（bits12:10）
 *     tag∈{0x10,12,14,16}   -> H，idx_low=tag>>1（bits12:11）
 *     tag∈{0x20,0x24}        -> S，idx_low=tag>>2（bit12）
 *     tag==0x21              -> D，无低位
 *   index 最高位固定 bit30。n>1 时 .d 非法。加载只改目标 lane。 */
static int neon_ldst_single_one(emu64 *e, uint32_t insn) {
    int L = (insn >> 22) & 1;
    uint32_t tag = (insn >> 10) & 0x37;   /* 排除 bit13（nstruct 低位） */
    int size, ilo;
    if (tag <= 7)                   { size = 0; ilo = tag & 7; }
    else if ((tag & 0x19) == 0x10)  { size = 1; ilo = (tag >> 1) & 3; }
    else if (tag == 0x20 || tag == 0x24) { size = 2; ilo = (tag >> 2) & 1; }
    else if (tag == 0x21)           { size = 3; ilo = 0; }
    else { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    int esz = 1 << size;
    int idx = ilo | (((insn >> 30) & 1) << (3 - size));
    int n = 1 + ((insn >> 21) & 1) + 2 * ((insn >> 13) & 1);
    if (n > 1 && size == 3) {
        e->last_err = ARMEMU_ERR_ILLEGAL_INSN;
        return -1;
    }
    uint32_t rt = insn & 31, rn = (insn >> 5) & 31;
    uint64_t base = base_r(e, rn);
    /* 波49 修复：单结构 LD1/ST1 的 <index> 只选寄存器内的 lane，内存地址是
     * [Xn]（多寄存器时第 s 个结构在 [Xn+s*esz]），不得把 idx 加到地址上。
     * 旧实现 addr=base+(idx*n+s)*esz 把 ST1{D}[1] 写到 base+8，恰好落在
     * IMT 重定位函数 VisitPackedImTables 的下一个槽，造成漏写/重复写混和态。 */
    for (int s = 0; s < n; s++) {
        uint32_t reg = (rt + s) & 31;
        uint64_t addr = base + (uint64_t)s * esz;
        uint64_t v = 0;
        if (L) {
            if (mem_read(e, addr, esz, &v) != 0) return -1;
            memcpy(e->fregs[reg] + idx * esz, &v, esz);
        } else {
            uint32_t seq = e->jit_seq;
            memcpy(&v, e->fregs[reg] + idx * esz, esz);
            if (mem_write(e, addr, esz, v) != 0) { e->jit_fault = 1; return -1; }
            if (e->jit_seq != seq) e->jit_smc = 1;
        }
    }
    return L ? 0 : 2;
}

/* SSHLL/SSHLL2/USHLL/USHLL2：源元素零/符号扩展到 2*esz 后左移
 * shift（0..esz-1），结果截断写入目的 lane。esz 由 immh 最高置位定：
 * 0001→8、001x→16、01xx→32；shift = UInt(immh:immb) - esz。 */
static int neon_longshl_one(emu64 *e, uint32_t insn) {
    uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
    int q = (insn >> 30) & 1;          /* “2” 后缀：取 Vn 高 64 位 */
    int u = (insn >> 29) & 1;          /* 1=USHLL 无符号；0=SSHLL 有符号 */
    int imm = (insn >> 16) & 0x7F;     /* immh:immb（gate 保证 bit22=0） */
    int hb = 31 - __builtin_clz((unsigned)imm);
    int k = hb >= 3 ? hb - 3 : 0;
    int eszb = 8 << k;                 /* 源元素位宽 8 / 16 / 32 bit */
    int esz = eszb / 8;                /* 源元素字节数 1 / 2 / 4 */
    int shift = imm - eszb;
    if (shift < 0 || shift >= eszb) {  /* 防御：非法保留编码不得误接受 */
        e->last_err = ARMEMU_ERR_ILLEGAL_INSN;
        return -1;
    }
    int dlb = esz * 2;                 /* 目的元素字节数 2/4/8 */
    int nlanes = 16 / dlb;             /* 8 / 4 / 2 */
    uint8_t tmp[16];
    memset(tmp, 0, 16);
    for (int i = 0; i < nlanes; i++) {
        int off = (q ? 8 : 0) + i * esz;
        uint64_t a = 0;
        memcpy(&a, e->fregs[rn] + off, esz);
        uint64_t r;
        if (u) {                       /* 零扩展后左移 */
            r = a << shift;
        } else {                       /* 符号扩展后算术左移（等价截断） */
            int64_t s = (int64_t)(esz == 1 ? (int8_t)a :
                         esz == 2 ? (int16_t)a :
                         esz == 4 ? (int32_t)a : (int64_t)a);
            r = (uint64_t)(s << shift);
        }
        memcpy(tmp + i * dlb, &r, dlb);    /* 小端截断到目的宽度 */
    }
    memcpy(e->fregs[rd], tmp, 16);     /* 整寄存器写回 */
    return 0;
}

/* 波37：SHLL/SHLL2（USHLL 别名）：源 esz=1/2/4B 零扩展后左移 esz*8，
 * 写入 2*esz 宽目的 lane；Q=1 取源寄存器高 64 位。Unicorn 对拍确认
 * shll v0.8h,v1.8b,#8 为零扩展（0x80 -> 0x8000 而非 0xFF80）。 */
static int neon_shll_one(emu64 *e, uint32_t insn) {
    uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
    int q = (insn >> 30) & 1;
    int size = (insn >> 22) & 3;          /* 0=B->H, 1=H->S, 2=S->D */
    if (size == 3) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    int esz = 1 << size;
    int dlb = esz * 2, nlanes = 16 / dlb;
    uint8_t tmp[16];
    memset(tmp, 0, 16);
    for (int i = 0; i < nlanes; i++) {
        int off = (q ? 8 : 0) + i * esz;
        uint64_t a = 0;
        memcpy(&a, e->fregs[rn] + off, esz);
        uint64_t r = a << (esz * 8);      /* 零扩展左移 */
        memcpy(tmp + i * dlb, &r, dlb);
    }
    memcpy(e->fregs[rd], tmp, 16);
    return 0;
}

/* INS/MOV(element)：Vd[dest] = Vn[src]，其余 lane 保持不变。
 * 字段由 clang/capstone 全索引对拍拟合（见 neon_decode 门注释）。 */
static int neon_inse_one(emu64 *e, uint32_t insn) {
    int q = (insn >> 30) & 1;
    uint32_t rm = (insn >> 16) & 31;
    if (!q || rm == 0) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    int k = __builtin_ctz(rm);
    int sz = 1 << k;                      /* 元素字节宽 1/2/4/8 */
    int nlanes = 16 / sz;
    int di = (rm >> (k + 1)) & (nlanes - 1);
    int si = (insn >> (11 + k)) & (nlanes - 1);
    uint32_t rn = (insn >> 5) & 31, rd = insn & 31;
    memcpy(e->fregs[rd] + di * sz, e->fregs[rn] + si * sz, sz);
    return 0;
}

/* LD1R/LD2R/LD3R/LD4R：从内存连续读 nstruct 个 esz 元素，各自复制填满
 * 目的寄存器（Q=1 16B / Q=0 8B 且高 64 位清零）。bit23=1 时后变址：
 * Rm=31 用 nstruct*esz 立即数增量，否则加 X[Rm]。 */
static int neon_ldr_repl_one(emu64 *e, uint32_t insn) {
    int q = (insn >> 30) & 1;
    int wb = (insn >> 23) & 1;
    int rm = (insn >> 16) & 0x1F;
    int nstruct = 1 + ((insn >> 21) & 1) + 2 * ((insn >> 13) & 1);
    int esz = 1 << ((insn >> 10) & 3);
    if (!wb && rm != 0) {                 /* 无写回时 Rm 域保留必须为 0 */
        e->last_err = ARMEMU_ERR_ILLEGAL_INSN;
        return -1;
    }
    uint32_t rt = insn & 31, rn = (insn >> 5) & 31;
    uint64_t base = base_r(e, rn);
    int nbytes = q ? 16 : 8;
    int nlanes = nbytes / esz;
    for (int s = 0; s < nstruct; s++) {
        uint64_t addr = base + (uint64_t)s * esz;
        uint64_t v = 0;
        if (mem_read(e, addr, esz, &v) != 0) return -1;
        uint8_t vec[16];
        memset(vec, 0, 16);
        for (int l = 0; l < nlanes; l++)
            memcpy(vec + l * esz, &v, esz);
        uint32_t reg = (rt + s) & 31;
        memset(e->fregs[reg], 0, 16);
        memcpy(e->fregs[reg], vec, nbytes);
    }
    if (wb) {
        uint64_t inc = (rm == 31) ? (uint64_t)nstruct * esz : e->x[rm];
        base_w(e, rn, base + inc);
    }
    return 0;
}

/* PMULL/PMULL2：两族语义（编码见 neon_decode 注释）。
 * kind 0/1：.8H <- .8B，逐字节 GF(2) 多项式乘；kind 2/3：.1Q <- .1D，
 * 64×64 进位无关乘（bit i 为 x^i 系数，积次数 ≤126 无需约简）。
 * 奇数 kind 取源向量高 8 字节 / 高 64 位。 */
static int neon_pmull_one(emu64 *e, uint32_t insn, int kind) {
    uint32_t rn = (insn >> 5) & 31, rm = (insn >> 16) & 31, rd = insn & 31;
    int hi = kind & 1;
    uint8_t dst[16];
    if (kind < 2) {
        for (int k = 0; k < 8; k++) {
            uint8_t x = e->fregs[rn][hi * 8 + k];
            uint8_t y = e->fregs[rm][hi * 8 + k];
            uint16_t p = 0;
            for (int b = 0; b < 8; b++)
                if ((y >> b) & 1) p ^= (uint16_t)x << b;
            memcpy(dst + 2 * k, &p, 2);
        }
    } else {
        uint64_t a = 0, b = 0, lo = 0, h = 0;
        memcpy(&a, e->fregs[rn] + (hi ? 8 : 0), 8);
        memcpy(&b, e->fregs[rm] + (hi ? 8 : 0), 8);
        while (a) {
            int i = __builtin_ctzll(a);
            a &= a - 1;
            lo ^= b << i;
            h ^= (i == 0) ? 0 : (b >> (64 - i));
        }
        memcpy(dst, &lo, 8);
        memcpy(dst + 8, &h, 8);
    }
    memcpy(e->fregs[rd], dst, 16);
    return 0;
}

/* ---- 波27：ARMv8 加密扩展（AES/SHA1/SHA256） ----
 * 语义与 tools/simd_ref.py 的 _crypto 独立重写一致，基准为 QEMU
 * target/arm/tcg/crypto_helper.c 与 FIPS-197/FIPS-180。 */
static const uint8_t aes_sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};
static const uint8_t aes_inv_sbox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d,
};

ARMEMU_INLINE uint8_t aes_xtime(uint8_t a) {
    return (uint8_t)((a & 0x80) ? ((a << 1) ^ 0x1b) : (a << 1));
}

static uint8_t aes_mul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    while (b) {
        if (b & 1) p ^= a;
        a = aes_xtime(a);
        b >>= 1;
    }
    return p;
}

/* out[4c+r]=in[4*((c+r)&3)+r]，FIPS-197 状态字节序（列主序）。 */
static void aes_shift_rows(uint8_t *s) {
    uint8_t t[16];
    memcpy(t, s, 16);
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            s[4 * c + r] = t[4 * ((c + r) & 3) + r];
}

static void aes_inv_shift_rows(uint8_t *s) {
    uint8_t t[16];
    memcpy(t, s, 16);
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            s[4 * c + r] = t[4 * ((c - r) & 3) + r];
}

static void aes_mix_columns(uint8_t *s) {
    for (int c = 0; c < 4; c++) {
        uint8_t *a = s + 4 * c, t = a[0] ^ a[1] ^ a[2] ^ a[3];
        uint8_t a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3];
        a[0] = a0 ^ t ^ aes_xtime(a0 ^ a1);
        a[1] = a1 ^ t ^ aes_xtime(a1 ^ a2);
        a[2] = a2 ^ t ^ aes_xtime(a2 ^ a3);
        a[3] = a3 ^ t ^ aes_xtime(a3 ^ a0);
    }
}

static void aes_inv_mix_columns(uint8_t *s) {
    static const uint8_t M[4][4] = {
        {14, 11, 13, 9}, {9, 14, 11, 13},
        {13, 9, 14, 11}, {11, 13, 9, 14},
    };
    for (int c = 0; c < 4; c++) {
        uint8_t a[4], o[4];
        memcpy(a, s + 4 * c, 4);
        for (int i = 0; i < 4; i++) {
            uint8_t v = 0;
            for (int j = 0; j < 4; j++) v ^= aes_mul(a[j], M[i][j]);
            o[i] = v;
        }
        memcpy(s + 4 * c, o, 4);
    }
}

/* kind：0=AESE 1=AESD 2=AESMC 3=AESIMC。 */
static int neon_aes_one(emu64 *e, uint32_t insn, int kind) {
    uint32_t rn = (insn >> 5) & 31, rd = insn & 31;
    if (kind >= 2) {
        /* AESMC/AESIMC：Vd = MC/IMC(Vn)，第二源在 Rn 域（rd 可与 rn 不同） */
        uint8_t tmp[16];
        memcpy(tmp, e->fregs[rn], 16);
        if (kind == 2) aes_mix_columns(tmp); else aes_inv_mix_columns(tmp);
        memcpy(e->fregs[rd], tmp, 16);
        return 0;
    }
    uint8_t *d = e->fregs[rd];
    const uint8_t *n = e->fregs[rn];
    for (int i = 0; i < 16; i++) d[i] ^= n[i];
    const uint8_t *box = (kind == 0) ? aes_sbox : aes_inv_sbox;
    for (int i = 0; i < 16; i++) d[i] = box[d[i]];
    if (kind == 0) aes_shift_rows(d); else aes_inv_shift_rows(d);
    return 0;
}

ARMEMU_INLINE uint32_t rol32_u(uint32_t v, int n) {
    return (v << n) | (v >> (32 - n));
}

ARMEMU_INLINE uint32_t ror32_u(uint32_t v, int n) {
    return (v >> n) | (v << (32 - n));
}

static void get_w(const uint8_t *b, uint32_t w[4]) {
    for (int i = 0; i < 4; i++)
        memcpy(&w[i], b + 4 * i, 4);
}

static void put_w(uint8_t *b, const uint32_t w[4]) {
    for (int i = 0; i < 4; i++)
        memcpy(b + 4 * i, &w[i], 4);
}

static uint32_t sha_cho(uint32_t x, uint32_t y, uint32_t z) { return (x & (y ^ z)) ^ z; }
static uint32_t sha_par(uint32_t x, uint32_t y, uint32_t z) { return x ^ y ^ z; }
static uint32_t sha_maj(uint32_t x, uint32_t y, uint32_t z) { return (x & y) | ((x | y) & z); }

/* SHA1C/P/M（kind 0/1/2）：四轮，回写 Vn.S[0]。 */
static int neon_sha1_3reg(emu64 *e, uint32_t insn, int kind) {
    uint32_t rn = (insn >> 5) & 31, rm = (insn >> 16) & 31, rd = insn & 31;
    uint32_t d[4], m[4], n0;
    get_w(e->fregs[rd], d);
    get_w(e->fregs[rm], m);
    memcpy(&n0, e->fregs[rn], 4);
    for (int i = 0; i < 4; i++) {
        uint32_t t;
        if (kind == 0) t = sha_cho(d[1], d[2], d[3]);
        else if (kind == 1) t = sha_par(d[1], d[2], d[3]);
        else t = sha_maj(d[1], d[2], d[3]);
        t += rol32_u(d[0], 5) + n0 + m[i];
        n0 = d[3];
        d[3] = d[2];
        d[2] = ror32_u(d[1], 2);
        d[1] = d[0];
        d[0] = t;
    }
    put_w(e->fregs[rd], d);
    return 0;
}

/* kind：0=SHA1H 1=SHA1SU1 2=SHA1SU0（3reg）。 */
static int neon_sha1_one(emu64 *e, uint32_t insn, int kind) {
    uint32_t rn = (insn >> 5) & 31, rm = (insn >> 16) & 31, rd = insn & 31;
    if (kind == 0) {                       /* SHA1H Vd,Vn：W0=ROR(W0,2)，其余 0 */
        uint32_t m[4], o[4] = {0, 0, 0, 0};
        get_w(e->fregs[rn], m);
        o[0] = ror32_u(m[0], 2);
        put_w(e->fregs[rd], o);
        return 0;
    }
    if (kind == 1) {                       /* SHA1SU1 Vd,Vn（第二源在 Rn 域） */
        uint32_t d[4], m[4];
        get_w(e->fregs[rd], d);
        get_w(e->fregs[rn], m);
        d[0] = rol32_u(d[0] ^ m[1], 1);
        d[1] = rol32_u(d[1] ^ m[2], 1);
        d[2] = rol32_u(d[2] ^ m[3], 1);
        d[3] = rol32_u(d[3] ^ d[0], 1);
        put_w(e->fregs[rd], d);
        return 0;
    }
    /* kind==2：SHA1SU0 Vd,Vn,Vm。四 lane 公式由真实 libcrypto
     * sha1_block_armv8 数据流反推并经验证（QEMU 源码仅更新两 lane，
     * 与实际硬件/BoringSSL 用法不符——见波27 调查记录）：
     *   o_i = D_i ^ D_{i+2} ^ M_i，D = Vd||Vn（8 字）。 */
    uint32_t d[4], n[4], m[4];
    get_w(e->fregs[rd], d);
    get_w(e->fregs[rn], n);
    get_w(e->fregs[rm], m);
    uint32_t o[4];
    o[0] = d[0] ^ d[2] ^ m[0];
    o[1] = d[1] ^ d[3] ^ m[1];
    o[2] = d[2] ^ n[0] ^ m[2];
    o[3] = d[3] ^ n[1] ^ m[3];
    put_w(e->fregs[rd], o);
    return 0;
}

static uint32_t sha256_S0(uint32_t x) { return ror32_u(x,2) ^ ror32_u(x,13) ^ ror32_u(x,22); }
static uint32_t sha256_S1(uint32_t x) { return ror32_u(x,6) ^ ror32_u(x,11) ^ ror32_u(x,25); }
static uint32_t sha256_s0(uint32_t x) { return ror32_u(x,7) ^ ror32_u(x,18) ^ (x >> 3); }
static uint32_t sha256_s1(uint32_t x) { return ror32_u(x,17) ^ ror32_u(x,19) ^ (x >> 10); }

/* kind：0=SHA256H 1=SHA256H2 2=SHA256SU0 3=SHA256SU1。 */
static int neon_sha256_one(emu64 *e, uint32_t insn, int kind) {
    uint32_t rn = (insn >> 5) & 31, rm = (insn >> 16) & 31, rd = insn & 31;
    uint32_t d[4], n[4], m[4];
    get_w(e->fregs[rd], d);
    get_w(e->fregs[rn], n);
    get_w(e->fregs[rm], m);
    uint32_t o[4];
    if (kind == 0 || kind == 1) {
        for (int i = 0; i < 4; i++) {
            uint32_t t;
            if (kind == 0) {
                t = sha_cho(n[0], n[1], n[2]) + n[3] + sha256_S1(n[0]) + m[i];
                n[3] = n[2]; n[2] = n[1]; n[1] = n[0]; n[0] = d[3] + t;
                t += sha_maj(d[0], d[1], d[2]) + sha256_S0(d[0]);
            } else {
                t = sha_cho(d[0], d[1], d[2]) + d[3] + sha256_S1(d[0]) + m[i];
                d[3] = d[2]; d[2] = d[1]; d[1] = d[0];
                d[0] = n[3 - i] + t;
                continue;
            }
            d[3] = d[2]; d[2] = d[1]; d[1] = d[0]; d[0] = t;
        }
        memcpy(o, d, sizeof(o));
    } else if (kind == 2) {                 /* SHA256SU0 Vd,Vn（第二源在 Rn 域） */
        uint32_t nn[4];
        get_w(e->fregs[rn], nn);
        o[0] = d[0] + sha256_s0(d[1]);
        o[1] = d[1] + sha256_s0(d[2]);
        o[2] = d[2] + sha256_s0(d[3]);
        o[3] = d[3] + sha256_s0(nn[0]);
    } else {                                /* SHA256SU1 Vd,Vn,Vm */
        o[0] = d[0] + sha256_s1(m[2]) + n[1];
        o[1] = d[1] + sha256_s1(m[3]) + n[2];
        o[2] = d[2] + sha256_s1(o[0]) + n[3];   /* 依赖新 d0 */
        o[3] = d[3] + sha256_s1(o[1]) + m[0];   /* 依赖新 d1 */
    }
    put_w(e->fregs[rd], o);
    return 0;
}

/* MOV/FMOV（general）：向量 lane ↔ GPR。kind 0=toV(S/B/H/D lane)、1=toG、
 * 2=toV.D[1]、3=toG.D[1]。imm5 解码与 INS 一致：k=ctz(imm5) 定元素宽，
 * di=(imm5>>(k+1)) 定 lane；imm5=0/16 为保留（显式非法）。 */
static int neon_movg_one(emu64 *e, uint32_t insn, int kind) {
    if (kind >= 2 && kind <= 3) {        /* D lane（仅 index 1 有独立编码） */
        uint32_t rn = (insn >> 5) & 31, rd = insn & 31;
        uint64_t v;
        if (kind == 2) {
            v = rd_r(e, rn);
            memcpy(e->fregs[rd] + 8, &v, 8);
        } else {
            v = 0;
            memcpy(&v, e->fregs[rn] + 8, 8);
            rd_w(e, rd, v);
        }
        return 0;
    }
    uint32_t imm5 = (insn >> 16) & 31;
    if (imm5 == 0 || imm5 == 16) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    int k = __builtin_ctz(imm5);
    if (k > 3) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    int sz = 1 << k;
    int nl = 16 / sz;
    int di = (imm5 >> (k + 1)) & (nl - 1);
    uint32_t rn = (insn >> 5) & 31, rd = insn & 31;
    uint64_t v = 0;
    if (kind == 0) {                    /* W/Xn -> Vd.lane */
        v = rd_r(e, rn);
        memcpy(e->fregs[rd] + di * sz, &v, sz);
    } else if (kind == 1) {             /* Vn.lane -> Wd */
        memcpy(&v, e->fregs[rn] + di * sz, sz);
        rd_w(e, rd, v);
    } else {                            /* kind 4：Vn.lane -> 标量 FP 寄存器 */
        memcpy(e->fregs[rd], e->fregs[rn] + di * sz, sz);
    }
    return 0;
}

/* UADDW/UADDW2（无符号加宽加）：Vd.<2T> = Vn.<2T> + Vm.<T>（零扩展）。
 * Q=1（“2”）取 Vn/Vm 高 8 字节作源并写满 128 位；Q=0 用低 8 字节、
 * 目的高 64 位置零。size=11 无形式。 */
static int neon_widen_add_one(emu64 *e, uint32_t insn) {
    int q = (insn >> 30) & 1;
    int size = (insn >> 22) & 3;
    if (size == 3) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
    int wb = 2 << size;              /* 目的 lane 字节数 2/4/8 */
    int nb = wb / 2;                 /* 窄源 lane 字节数 */
    int dlanes = 16 / wb;            /* 目的 lane 数 8/4/2，占满 128 位 */
    int off = q ? 8 : 0;             /* Q=“2”：窄操作数 Vm 取高 8 字节 */
    uint8_t tmp[16];
    memset(tmp, 0, 16);
    for (int i = 0; i < dlanes; i++) {
        uint64_t a = 0, b = 0, r;
        memcpy(&a, e->fregs[rn] + i * wb, wb);      /* Vn 宽操作数占满全寄存器 */
        memcpy(&b, e->fregs[rm] + off + i * nb, nb);
        r = a + b;                   /* 小端截断到 wb 字节 */
        memcpy(tmp + i * wb, &r, wb);
    }
    memset(e->fregs[rd], 0, 16);
    memcpy(e->fregs[rd], tmp, 16);
    return 0;
}

/* CMHI：逐 lane 无符号大于比较，真=全 1。 */
static int neon_cmhi_one(emu64 *e, uint32_t insn) {
    int q = (insn >> 30) & 1;
    int lb = 1 << ((insn >> 22) & 3);
    if (lb == 8 && !q) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
    int nlanes = (q ? 16 : 8) / lb;
    uint64_t m = lb >= 8 ? ~0ull : ((1ull << (8 * lb)) - 1);   /* lb=8：位移 64 UB，须特判 */
    uint8_t tmp[16];
    memset(tmp, 0, 16);
    for (int i = 0; i < nlanes; i++) {
        uint64_t a = 0, b = 0;
        memcpy(&a, e->fregs[rn] + i * lb, lb);
        memcpy(&b, e->fregs[rm] + i * lb, lb);
        if (a > b) memcpy(tmp + i * lb, &m, lb);
    }
    memset(e->fregs[rd], 0, 16);
    memcpy(e->fregs[rd], tmp, q ? 16 : 8);
    return 0;
}

/* CMGT/CMGE（有符号，寄存器版）：逐 lane a>b / a>=b 置全 1。
 * kind: 0=CMGT、1=CMGE。size=b23:22，size=11(.2d) 仅 Q=1 合法。 */
static int neon_cmgt_one(emu64 *e, uint32_t insn, int ge) {
    int q = (insn >> 30) & 1;
    int lb = 1 << ((insn >> 22) & 3);
    if (lb == 8 && !q) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
    int nlanes = (q ? 16 : 8) / lb;
    uint64_t m = lb >= 8 ? ~0ull : ((1ull << (8 * lb)) - 1);
    uint8_t tmp[16];
    memset(tmp, 0, 16);
    for (int i = 0; i < nlanes; i++) {
        uint64_t a = 0, b = 0;
        memcpy(&a, e->fregs[rn] + i * lb, lb);
        memcpy(&b, e->fregs[rm] + i * lb, lb);
        int64_t sa = lb == 1 ? (int8_t)a : lb == 2 ? (int16_t)a
                   : lb == 4 ? (int32_t)a : (int64_t)a;
        int64_t sb = lb == 1 ? (int8_t)b : lb == 2 ? (int16_t)b
                   : lb == 4 ? (int32_t)b : (int64_t)b;
        if (ge ? (sa >= sb) : (sa > sb)) memcpy(tmp + i * lb, &m, lb);
    }
    memset(e->fregs[rd], 0, 16);
    memcpy(e->fregs[rd], tmp, q ? 16 : 8);
    return 0;
}

/* UQSUB：逐 lane 无符号饱和减，下溢钳到 0。 */
static int neon_uqsub_one(emu64 *e, uint32_t insn) {
    int q = (insn >> 30) & 1;
    int lb = 1 << ((insn >> 22) & 3);
    if (lb == 8 && !q) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
    int nlanes = (q ? 16 : 8) / lb;
    uint8_t tmp[16];
    memset(tmp, 0, 16);
    int qc = 0;
    for (int i = 0; i < nlanes; i++) {
        uint64_t a = 0, b = 0, r;
        memcpy(&a, e->fregs[rn] + i * lb, lb);
        memcpy(&b, e->fregs[rm] + i * lb, lb);
        int64_t d = (int64_t)a - (int64_t)b;
        if (d < 0) { r = 0; qc = 1; } else { r = (uint64_t)d; }
        memcpy(tmp + i * lb, &r, lb);
    }
    memset(e->fregs[rd], 0, 16);
    memcpy(e->fregs[rd], tmp, q ? 16 : 8);
    if (qc) e->fpsr |= ARMEMU_FPSR_QC;
    return 0;
}

/* CMTST：逐 lane (Vn & Vm) != 0 则全 1。 */
static int neon_cmtst_one(emu64 *e, uint32_t insn) {
    int q = (insn >> 30) & 1;
    int lb = 1 << ((insn >> 22) & 3);
    if (lb == 8 && !q) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
    int nlanes = (q ? 16 : 8) / lb;
    uint64_t m = lb >= 8 ? ~0ull : ((1ull << (8 * lb)) - 1);   /* CMTST 同缺陷修复 */
    uint8_t tmp[16];
    memset(tmp, 0, 16);
    for (int i = 0; i < nlanes; i++) {
        uint64_t a = 0, b = 0;
        memcpy(&a, e->fregs[rn] + i * lb, lb);
        memcpy(&b, e->fregs[rm] + i * lb, lb);
        if ((a & b) != 0) memcpy(tmp + i * lb, &m, lb);
    }
    memset(e->fregs[rd], 0, 16);
    memcpy(e->fregs[rd], tmp, q ? 16 : 8);
    return 0;
}

/* NEG（向量整数）：逐 lane 二进制补码取负。 */
static int neon_vneg_one(emu64 *e, uint32_t insn) {
    int q = (insn >> 30) & 1;
    int lb = 1 << ((insn >> 22) & 3);
    if (lb == 8 && !q) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
    int nlanes = (q ? 16 : 8) / lb;
    uint8_t tmp[16];
    memset(tmp, 0, 16);
    for (int i = 0; i < nlanes; i++) {
        uint64_t a = 0, r;
        memcpy(&a, e->fregs[rn] + i * lb, lb);
        r = (uint64_t)0 - a;        /* 小端截断 */
        memcpy(tmp + i * lb, &r, lb);
    }
    memset(e->fregs[rd], 0, 16);
    memcpy(e->fregs[rd], tmp, q ? 16 : 8);
    return 0;
}

/* LD2/LD3/LD4/ST2/ST3/ST4（多结构交错）：第 i 个 lane 的第 s 个结构
 * （esz 字节）落到 V(t+s)[i]，地址 base+(i*nstruct+s)*esz。
 * Q=0 只用低 8 字节 lane 且目的高 64 位置零。
 * 波34：补后变址形式（bit23=1）：Rm=bits20:16，Rm=31 表示立即数增量
 * nstruct*(Q?16:8)（即传输总字节），否则加 X[m]；访存成功后写回 Rn。
 * clang 基准：ld2 {v6.2d,v7.2d},[x11],#32=0x4CDF8D66、
 * ld3 {…},[x11],#48=0x4CDF4D66、ld4 {…},[x11],#64=0x4CDF0D66、
 * st2 {…},[x11],#32=0x4C9F8D66；Android netd 启动在 netd+0x74488
 * 命中 ld2 .2d post-index，原实现判非法 → EL0 undef → SIGILL。 */
static int neon_ldst_multi_one(emu64 *e, uint32_t insn) {
    int q = (insn >> 30) & 1;
    int L = (insn >> 22) & 1;
    uint32_t nib = fld(insn, 15, 12);
    int nstruct = nib == 8 ? 2 : nib == 4 ? 3 : 4;
    int esz = 1 << ((insn >> 10) & 3);
    int nlanes = (q ? 16 : 8) / esz;
    int wb = (insn >> 23) & 1;
    uint32_t rmv = fld(insn, 20, 16);
    if (!wb && rmv != 0) {
        e->last_err = ARMEMU_ERR_ILLEGAL_INSN;
        return -1;
    }
    uint32_t rt = insn & 31, rn = (insn >> 5) & 31;
    uint64_t base = base_r(e, rn);
    if (L) {
        for (int s = 0; s < nstruct; s++)
            memset(e->fregs[(rt + s) & 31], 0, 16);
    }
    for (int i = 0; i < nlanes; i++) {
        for (int s = 0; s < nstruct; s++) {
            uint32_t reg = (rt + s) & 31;
            uint64_t addr = base + ((uint64_t)i * nstruct + s) * esz;
            uint64_t v = 0;
            if (L) {
                if (mem_read(e, addr, esz, &v) != 0) return -1;
                memcpy(e->fregs[reg] + i * esz, &v, esz);
            } else {
                memcpy(&v, e->fregs[reg] + i * esz, esz);
                uint32_t seq = e->jit_seq;
                if (mem_write(e, addr, esz, v) != 0) { e->jit_fault = 1; return -1; }
                if (e->jit_seq != seq) e->jit_smc = 1;
            }
        }
    }
    /* 后变址写回在全部访存成功后进行（同 LD1/LDP 纪律）。 */
    if (wb) {
        uint64_t inc = (rmv == 31) ? (uint64_t)nstruct * (q ? 16 : 8)
                                  : rd_r(e, rmv);
        base_w(e, rn, base + inc);
    }
    return L ? 0 : 2;
}

static int neon_ivec_one(emu64 *e, uint32_t insn, int kind) {
    int q = (insn >> 30) & 1;
    uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
    int lb = 1 << ((insn >> 22) & 3);
    if (lb == 8 && (kind >= 3 || kind == 2 || !q)) {
        e->last_err = ARMEMU_ERR_ILLEGAL_INSN;
        return -1;
    }
    int nlanes = (q ? 16 : 8) / lb;
    uint8_t tmp[16];
    memset(tmp, 0, 16);
    for (int i = 0; i < nlanes; i++) {
        uint64_t a = 0, b = 0, acc = 0;
        memcpy(&a, e->fregs[rn] + i * lb, lb);
        memcpy(&b, e->fregs[rm] + i * lb, lb);
        uint64_t r;
        if (kind >= 3) {              /* MLA/MLS：Vd 为累加器 */
            memcpy(&acc, e->fregs[rd] + i * lb, lb);
            uint64_t p = a * b;
            r = (kind == 3) ? acc + p : acc - p;
        } else {
            r = kind == 2 ? a * b : kind == 1 ? a - b : a + b;
        }
        memcpy(tmp + i * lb, &r, lb);
    }
    memset(e->fregs[rd], 0, 16);
    memcpy(e->fregs[rd], tmp, q ? 16 : 8);
    return 0;
}

/* FP 向量逐 lane；调用方已设 guest RMODE。返回 0/-1。 */
static int neon_fvec_one(emu64 *e, uint32_t insn, int kind, int imm0) {
    int q = (insn >> 30) & 1;
    int wide = ((insn >> 22) & 1) != 0;        /* bit22：1=D（64 位元素） */
    if (wide && !q) {                          /* .1d 形式未分配 */
        e->last_err = ARMEMU_ERR_ILLEGAL_INSN;
        return -1;
    }
    uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
    int lb = wide ? 8 : 4;
    int nlanes = (q ? 16 : 8) / lb;
    uint32_t fl = 0;
    uint8_t dst[16];
    memset(dst, 0, 16);

    if (kind <= 2) {                            /* fadd/fsub/fmul */
        int op = kind == 0 ? FPM_ADD : kind == 1 ? FPM_SUB : FPM_MUL;
        for (int i = 0; i < nlanes; i++) {
            uint64_t r;
            if (wide) {
                uint64_t a = 0, b = 0;
                memcpy(&a, e->fregs[rn] + i * 8, 8);
                memcpy(&b, e->fregs[rm] + i * 8, 8);
                uint32_t lfl = 0;           /* fp_raw* 每次调用会清零入参 */
                r = fp_raw64(op, a, b, fp_ftz(e), &lfl);
                fl |= lfl;
                memcpy(dst + i * 8, &r, 8);
            } else {
                uint32_t a = 0, b = 0, r;
                memcpy(&a, e->fregs[rn] + i * 4, 4);
                memcpy(&b, e->fregs[rm] + i * 4, 4);
                uint32_t lfl = 0;
                r = fp_raw32(op, a, b, fp_ftz(e), &lfl);
                fl |= lfl;
                memcpy(dst + i * 4, &r, 4);
            }
        }
    } else if (kind <= 4) {                     /* fabs/fneg：纯位操作 */
        for (int i = 0; i < nlanes; i++) {
            if (wide) {
                uint64_t b;
                memcpy(&b, e->fregs[rn] + i * 8, 8);
                if (kind == 3) b &= 0x7FFFFFFFFFFFFFFFull;
                else           b ^= 0x8000000000000000ull;
                memcpy(dst + i * 8, &b, 8);
            } else {
                uint32_t b;
                memcpy(&b, e->fregs[rn] + i * 4, 4);
                if (kind == 3) b &= 0x7FFFFFFFu;
                else           b ^= 0x80000000u;
                memcpy(dst + i * 4, &b, 4);
            }
        }
    } else {                                    /* fcmeq/fcmgt/fcmge */
        for (int i = 0; i < nlanes; i++) {
            int hit = 0;
            if (wide) {
                uint64_t a, b = 0;
                memcpy(&a, e->fregs[rn] + i * 8, 8);
                if (!imm0) memcpy(&b, e->fregs[rm] + i * 8, 8);
                if (fp64_is_nan(a) || fp64_is_nan(b)) {
                    /* FCMEQ 为 quiet 比较（仅 SNaN 置 IOC）；FCMGT/FCMGE
                     * 对任一 NaN 置 IOC（Unicorn 逐型实测）。 */
                    int sig = (kind == 5) ? (fp64_is_snan(a) || fp64_is_snan(b))
                                          : 1;
                    if (sig) fl |= ARMEMU_FPSR_IOC;
                } else {
                    double da = fp_u64_f64(a), db = fp_u64_f64(b);
                    hit = kind == 5 ? (da == db) : kind == 6 ? (da > db) : (da >= db);
                }
            } else {
                uint32_t a, b = 0;
                memcpy(&a, e->fregs[rn] + i * 4, 4);
                if (!imm0) memcpy(&b, e->fregs[rm] + i * 4, 4);
                if (fp32_is_nan(a) || fp32_is_nan(b)) {
                    int sig = (kind == 5) ? (fp32_is_snan(a) || fp32_is_snan(b))
                                          : 1;
                    if (sig) fl |= ARMEMU_FPSR_IOC;
                } else {
                    float fa = fp_u32_f32(a), fb = fp_u32_f32(b);
                    hit = kind == 5 ? (fa == fb) : kind == 6 ? (fa > fb) : (fa >= fb);
                }
            }
            if (hit) memset(dst + i * lb, 0xFF, lb);
        }
    }
    e->fpsr |= fl;
    memset(e->fregs[rd], 0, 16);
    memcpy(e->fregs[rd], dst, q ? 16 : 8);
    return 0;
}

/* 波42：AdvSIMD 按元素 FP 乘/乘加。kind 0=FMUL 1=FMULX 2=FMLA 3=FMLS；
 * scalar != 0 为标量形式（仅写目的最低 lane，其余保持）。
 * 索引字段随 size 重排（clang/capstone 全位扫描拟合）：
 *   H(size=00)：idx=M(bit20)+2*L(bit21)+4*H(bit11)，Vm=bits19:16；
 *   S(size=10)：idx=L(bit21)+2*H(bit11)，Vm=bit20:16；
 *   D(size=11)：idx=H(bit11)，L(bit21) 必 0，Vm=bit20:16。
 * FMUL/FMULX 数值与 NaN 传播经 Unicorn 逐组合对照与 fp_raw* 一致；
 * FMLS 的积取负等价于 fp_fma*(a,b,c,o1=0,o0=1)。 */
static int neon_felm_one(emu64 *e, uint32_t insn, int kind, int scalar) {
    int size = (insn >> 22) & 3;
    if (size == 1) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
    int q = (insn >> 30) & 1;
    int lb, nlanes, idx, vm;
    if (size == 0) {                        /* H：未实现，显式非法 */
        e->last_err = ARMEMU_ERR_ILLEGAL_INSN;
        return -1;
    } else if (size == 2) {                 /* S */
        lb = 4;
        idx = ((insn >> 21) & 1) | (((insn >> 11) & 1) << 1);
        vm = (((insn >> 20) & 1) << 4) | ((insn >> 16) & 0xF);
    } else {                                /* D */
        lb = 8;
        if (!scalar && !q) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        if ((insn >> 21) & 1) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        idx = (insn >> 11) & 1;
        vm = (((insn >> 20) & 1) << 4) | ((insn >> 16) & 0xF);
    }
    uint32_t rn = (insn >> 5) & 31, rd = insn & 31;
    nlanes = scalar ? 1 : (q ? 16 : 8) / lb;
    uint8_t tmp[16];
    memset(tmp, 0, 16);
    uint32_t fl = 0;
    int ftz = fp_ftz(e);
    for (int i = 0; i < nlanes; i++) {
        uint64_t a = 0, b = 0, c = 0, r = 0;
        uint32_t ra = 0, rb = 0, rc = 0, rr = 0;
        memcpy(&a, e->fregs[rn] + i * lb, lb);
        memcpy(&b, e->fregs[vm] + idx * lb, lb);
        if (kind >= 2) memcpy(&c, e->fregs[rd] + i * lb, lb);
        uint32_t lfl = 0;
        if (lb == 4) {
            ra = (uint32_t)a; rb = (uint32_t)b; rc = (uint32_t)c;
            if (kind <= 1)      rr = fp_raw32(FPM_MUL, ra, rb, ftz, &lfl);
            else if (kind == 2) rr = fp_fma32(ra, rb, rc, 0, 0, ftz, &lfl);
            else                rr = fp_fma32(ra, rb, rc, 0, 1, ftz, &lfl);
            memcpy(tmp + i * lb, &rr, 4);
            /* 宿主 fmaf 对「精确值 tiny、舍入后恰为最小正规数」不报 UE；
             * ARM 按 before-rounding tininess + inexact 置 UFC（Unicorn
             * 向量侧同判）。仅向量 FMLA/FMLS 需要，标量 FMA 保持既有金标
             * 行为不动。long double 精度远高于边界半 ULP 间距。 */
            if (kind >= 2 && !ftz && (lfl & ARMEMU_FPSR_IXC)) {
                float fa = fp_u32_f32(ra), fb = fp_u32_f32(rb), fc = fp_u32_f32(rc);
                long double ex = kind == 2
                    ? (long double)fa * fb + fc
                    : (long double)fc - (long double)fa * fb;
                if (fabsl(ex) < ldexpl(1.0L, -126))
                    lfl |= ARMEMU_FPSR_UFC;
            }
        } else {
            if (kind <= 1)      r = fp_raw64(FPM_MUL, a, b, ftz, &lfl);
            else if (kind == 2) r = fp_fma64(a, b, c, 0, 0, ftz, &lfl);
            else                r = fp_fma64(a, b, c, 0, 1, ftz, &lfl);
            memcpy(tmp + i * lb, &r, 8);
            if (kind >= 2 && !ftz && (lfl & ARMEMU_FPSR_IXC)) {
                double da = fp_u64_f64(a), db = fp_u64_f64(b), dc = fp_u64_f64(c);
                long double ex = kind == 2
                    ? (long double)da * db + dc
                    : (long double)dc - (long double)da * db;
                if (fabsl(ex) < ldexpl(1.0L, -1022))
                    lfl |= ARMEMU_FPSR_UFC;
            }
        }
        fl |= lfl;
    }
    e->fpsr |= fl;
    /* Unicorn 实证：标量形式目的寄存器高位清零，仅低 lane 写结果。 */
    memset(e->fregs[rd], 0, 16);
    if (scalar) {
        memcpy(e->fregs[rd], tmp, lb);
    } else {
        memcpy(e->fregs[rd], tmp, q ? 16 : 8);
    }
    return 0;
}

/* 波42：ABS/SQABS/SQNEG（向量整数）。kind 0=ABS（回绕）1=SQABS 2=SQNEG；
 * 饱和上界为对应宽度的 INT_MAX，INT_MIN 绝对值/取负饱和为 INT_MAX。 */
static int neon_abs_one(emu64 *e, uint32_t insn, int kind) {
    int size = (insn >> 22) & 3;
    int q = (insn >> 30) & 1;
    int lb = 1 << size, bits = lb * 8;
    int nlanes = (q ? 16 : 8) / lb;
    uint32_t rn = (insn >> 5) & 31, rd = insn & 31;
    uint64_t sign = 1ull << (bits - 1);
    uint64_t maxv = sign - 1;
    uint8_t tmp[16];
    memset(tmp, 0, 16);
    int qc = 0;
    for (int i = 0; i < nlanes; i++) {
        uint64_t v = 0;
        memcpy(&v, e->fregs[rn] + i * lb, lb);
        int64_t s;
        switch (lb) {
            case 1:  s = (int8_t)v;  break;
            case 2:  s = (int16_t)v; break;
            case 4:  s = (int32_t)v; break;
            default: s = (int64_t)v; break;
        }
        uint64_t r;
        if (kind == 0) {                             /* ABS：回绕 */
            r = s < 0 ? (uint64_t)(-(s + 1)) + 1 : (uint64_t)s;
        } else {
            int is_min = (v & sign) != 0 && (v & maxv) == 0;
            if (is_min) {                            /* 饱和并置 QC */
                r = maxv;
                qc = 1;
            } else if (kind == 1) {                  /* SQABS */
                r = s < 0 ? (uint64_t)(-(s + 1)) + 1 : (uint64_t)s;
            } else {                                 /* SQNEG */
                r = (uint64_t)(-(s + 1)) + 1;
            }
        }
        memcpy(tmp + i * lb, &r, lb);
    }
    if (qc) e->fpsr |= ARMEMU_FPSR_QC;
    memset(e->fregs[rd], 0, 16);
    memcpy(e->fregs[rd], tmp, q ? 16 : 8);
    return 0;
}

/* 波42：pairwise FP 三操作数。目的低半=Vn 相邻对、高半=Vm 相邻对。 */
static int neon_pwfp_one(emu64 *e, uint32_t insn, int kind) {
    int fsz = (insn >> 22) & 1, q = (insn >> 30) & 1;
    int flb = fsz ? 8 : 4;
    int pairs = ((q ? 16 : 8) / flb) / 2;
    uint32_t rm = (insn >> 16) & 0x1F, rn = (insn >> 5) & 31, rd = insn & 31;
    uint8_t tmp[16];
    memset(tmp, 0, 16);
    uint32_t fl = 0;
    int ftz = fp_ftz(e);
    const uint32_t reg[2] = {rn, rm};
    const int off[2] = {0, pairs};
    int is_min = (kind == 2 || kind == 4);
    int number_op = (kind >= 3);
    for (int h = 0; h < 2; h++) {
        for (int j = 0; j < pairs; j++) {
            uint64_t a = 0, b = 0, r64 = 0;
            uint32_t ra = 0, rb = 0, rr = 0;
            memcpy(&a, e->fregs[reg[h]] + (2 * j) * flb, flb);
            memcpy(&b, e->fregs[reg[h]] + (2 * j + 1) * flb, flb);
            uint32_t lfl = 0;
            if (kind == 0) {
                if (flb == 4) {
                    ra = (uint32_t)a; rb = (uint32_t)b;
                    rr = fp_raw32(FPM_ADD, ra, rb, ftz, &lfl);
                    memcpy(tmp + (off[h] + j) * flb, &rr, 4);
                } else {
                    r64 = fp_raw64(FPM_ADD, a, b, ftz, &lfl);
                    memcpy(tmp + (off[h] + j) * flb, &r64, 8);
                }
            } else if (flb == 4) {
                ra = (uint32_t)a; rb = (uint32_t)b;
                rr = fp_maxmin32(ra, rb, is_min, number_op, &lfl);
                memcpy(tmp + (off[h] + j) * flb, &rr, 4);
            } else {
                r64 = fp_maxmin64(a, b, is_min, number_op, &lfl);
                memcpy(tmp + (off[h] + j) * flb, &r64, 8);
            }
            fl |= lfl;
        }
    }
    e->fpsr |= fl;
    memset(e->fregs[rd], 0, 16);
    memcpy(e->fregs[rd], tmp, q ? 16 : 8);
    return 0;
}

static int csel_one(emu64 *e, uint32_t insn, uint64_t mask) {
    int op = (insn >> 10) & 1;
    int inv = (insn >> 30) & 1;
    uint32_t rm = fld(insn, 20, 16), rn = fld(insn, 9, 5), rd = insn & 31;
    uint32_t cond = fld(insn, 15, 12);
    int taken = cond_ok(e->nzcv, cond);
    uint64_t b = rd_r(e, rm) & mask;
    uint64_t res;
    if (inv) b = (~b) & mask;
    if (op == 0) res = (taken ? rd_r(e, rn) : b) & mask;
    else         res = taken ? (rd_r(e, rn) & mask) : (b + 1);
    rd_w(e, rd, res & mask);
    return 0;
}

/* NEON/CSEL 入口：返回 0 成功、2 成功含存储、-1 失败、-2 未认领。 */
static int neon_exec(emu64 *e, uint32_t w, uint64_t next) {
    ndec d;
    if (neon_decode(w, &d) != 0) return -2;
    int rc = -1;
    int stored = 0;
    if (d.f == NF_DUP) {
        rc = neon_dup_one(e, w);
    } else if (d.f == NF_MOVI) {
        rc = neon_movi_one(e, w);
    } else if (d.f == NF_LD1_ST1) {
        rc = neon_ldst1_one(e, w);
        stored = (rc == 2);
        if (rc == 2) rc = 0;
    } else if (d.f == NF_LD1S) {
        rc = neon_ldst_single_one(e, w);
        stored = (rc == 2);
        if (rc == 2) rc = 0;
    } else if (d.f == NF_LONGSHL) {
        rc = neon_longshl_one(e, w);
    } else if (d.f == NF_SHLL) {
        rc = neon_shll_one(e, w);
    } else if (d.f == NF_LDR) {
        rc = neon_ldr_repl_one(e, w);
    } else if (d.f == NF_INSE) {
        rc = neon_inse_one(e, w);
    } else if (d.f == NF_PMULL) {
        rc = neon_pmull_one(e, w, (int)d.kind);
    } else if (d.f == NF_AES) {
        rc = neon_aes_one(e, w, (int)d.kind);
    } else if (d.f == NF_SHA1) {
        if ((int)d.kind <= 2)
            rc = neon_sha1_3reg(e, w, (int)d.kind);      /* SHA1C/P/M */
        else {
            /* 编码 kind：3=SHA1SU0 4=SHA1H 5=SHA1SU1 → 子函数子编号 */
            static const int sub[3] = {2, 0, 1};
            rc = neon_sha1_one(e, w, sub[(int)d.kind - 3]);
        }
    } else if (d.f == NF_SHA256) {
        rc = neon_sha256_one(e, w, (int)d.kind);
    } else if (d.f == NF_MOVG) {
        rc = neon_movg_one(e, w, (int)d.kind);
    } else if (d.f == NF_SHLS) {
        uint32_t rn = (w >> 5) & 31, rd = w & 31;
        int imm = (w >> 16) & 0x7F;
        if (imm == 0) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int hb = 31 - __builtin_clz((unsigned)imm);
        if (hb != 6) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int shift = imm - 64;
        uint64_t a;
        memcpy(&a, e->fregs[rn], 8);
        uint64_t r = a << shift;
        memcpy(e->fregs[rd], &r, 8);
        rc = 0;
    } else if (d.f == NF_WIDEN) {
        rc = neon_widen_add_one(e, w);
    } else if (d.f == NF_CMHI) {
        rc = neon_cmhi_one(e, w);
    } else if (d.f == NF_CMGT) {
        rc = neon_cmgt_one(e, w, (int)d.kind != 0);
    } else if (d.f == NF_UQSUB) {
        rc = neon_uqsub_one(e, w);
    } else if (d.f == NF_CMTST) {
        rc = neon_cmtst_one(e, w);
    } else if (d.f == NF_VNEG) {
        rc = neon_vneg_one(e, w);
    } else if (d.f == NF_LD234) {
        rc = neon_ldst_multi_one(e, w);
        stored = (rc == 2);
        if (rc == 2) rc = 0;
    } else if (d.f == NF_IVEC) {
        rc = neon_ivec_one(e, w, (int)d.kind);
    } else if (d.f == NF_FVEC) {
        int saved = fegetround();
        int gm = fp_guest_round_mode(e);
        if (gm != FE_TONEAREST) fesetround(gm);
        rc = neon_fvec_one(e, w, (int)d.kind, d.imm0);
        fesetround(saved);
    } else if (d.f == NF_FELM) {
        int saved = fegetround();
        int gm = fp_guest_round_mode(e);
        if (gm != FE_TONEAREST) fesetround(gm);
        rc = neon_felm_one(e, w, (int)d.kind, d.imm0);
        fesetround(saved);
    } else if (d.f == NF_ABS) {
        rc = neon_abs_one(e, w, (int)d.kind);
    } else if (d.f == NF_PWFP) {
        int saved = fegetround();
        int gm = fp_guest_round_mode(e);
        if (gm != FE_TONEAREST) fesetround(gm);
        rc = neon_pwfp_one(e, w, (int)d.kind);
        fesetround(saved);
    } else if (d.f == NF_CSEL) {
        uint64_t mask = ((w >> 31) & 1) ? ~0ull : 0xFFFFFFFFull;
        rc = csel_one(e, w, mask);
    }
    if (rc != 0) return -1;
    e->pc = next;
    if (getenv("ARMEMU_TRACE_CRYPTO") &&
        (d.f == NF_AES || d.f == NF_SHA1 || d.f == NF_SHA256 ||
         d.f == NF_MOVG || d.f == NF_SHLS))
        fprintf(stderr, "[crypto] pc=%llx f=%d kind=%u insn=%08x\n",
                (unsigned long long)(next - 4), (int)d.f, d.kind, w);
    return stored ? 2 : 0;
}

/* 统一入口：标量 FP → NEON/CSEL；均未认领返回 -2。 */
static int wave7a_claim(uint32_t insn);
/* 波36：FP/NEON 归属判定每条指令都跑两套完整解码链（gprof 实测占 ~20%），
 * 而实际命中只发生在少量指令上。按 insn 字缓存判定结果（纯函数，单例安全），
 * 未命中者一次哈希查表即回原整数分派，语义不变。 */
#define FPDC_SIZE 65536
static struct { uint32_t key; int8_t claim; } g_fpdc[FPDC_SIZE];
static int wave7a_claimed(uint32_t insn) {
    unsigned hi = (unsigned)((insn * 0x9E3779B1u) >> 16);
    int cl = (g_fpdc[hi].key == insn) ? g_fpdc[hi].claim : -1;
    if (cl < 0) {
        cl = wave7a_claim(insn) ? 1 : 0;
        g_fpdc[hi].key = insn;
        g_fpdc[hi].claim = (int8_t)cl;
    }
    return cl;
}
static int wave7a_exec(emu64 *e, uint32_t insn, uint64_t next) {
    if (!wave7a_claimed(insn)) return -2;
    int rc = fp_scalar_exec(e, insn, next);
    if (rc == -2) rc = neon_exec(e, insn, next);
    /* JIT helper 契约：失败必须置故障位，否则宿主会把未写 pc 的
     * helper 当成成功继续；解释器路径读取该位无副作用。 */
    if (rc == -1) e->jit_fault = 1;
    return rc;
}

static int wave7a_claim(uint32_t insn) {
    fpdec fd;
    ndec nd;
    if (fp_scalar_decode(insn, &fd) == 0) return 1;
    if (neon_decode(insn, &nd) == 0) return 1;
    return 0;
}

/* ---- 波28：boringssl_self_test64 失败子项定位（限容探针）----
 * 背景：Android init.rc 对 boringssl_self_test64 设了
 *   reboot_on_failure reboot,boringssl-self-check-failed，
 * 服务非零退出即触发 kernel_restart；但失败子项不打印，串口只剩 reboot 行。
 *
 * libcrypto.so 的 BORINGSSL_self_test()（文件偏移 0x126a38）顺序调用四个
 * 子检查（0x126a6c AES/DRBG/HKDF/HMAC/SHA/TLS-KDF 套件、0x12744c RSA、
 * 0x1276a4 ECDSA、0x128088 FFDH），任一返回 0 即整体失败。
 *
 * 开关（全部默认关，无行为/性能影响）：
 *   ARMEMU_TRACE_SELFTEST=1 记录四个子检查的调用点/返回点与 w0，并统计
 *        [0x126a6c,0x128300) 的 4 字节槽覆盖（判定实际走到哪个 KAT）。
 *   ARMEMU_TRACE_SVC=1     窗口内记录 EL0 syscall（号+参数+[openat 路径]）。
 *   ARMEMU_TRACE_CYC_LO/HI 跟踪窗口（十进制或 0x 十六进制），缺省全窗口。
 *   ARMEMU_TRACE_MAX       单个开关最多输出行数，默认 20000。
 * libcrypto 基址运行时按 BORINGSSL_self_test 的 16 字节代码签名识别
 * （Android PIE/ASLR 下不假设固定基址）。 */
struct st_probe_cfg {
    int init, on, svc;
    uint64_t lo, hi;
    long max;
};
static struct st_probe_cfg g_st;
/* 覆盖位图：自检代码区 [0x126a6c,0x128300)，每 4 字节槽一位 */
#define ST_COV_BASE  0x126a6cull
#define ST_COV_SIZE  (0x128300ull - ST_COV_BASE)
#define ST_COV_BYTES ((ST_COV_SIZE / 4 + 7) / 8)
/* 波28：整段 .text 覆盖，用于定位 RSA_sign 内部停点 */
#define ST_COV2_BASE 0x70000ull
#define ST_COV2_SIZE (0x140b70ull - ST_COV2_BASE)
#define ST_COV2_BYTES ((ST_COV2_SIZE / 4 + 7) / 8)
static uint8_t g_st_cov[ST_COV_BYTES];
static uint8_t g_st_cov2[ST_COV2_BYTES];
static uint64_t g_st_base;         /* 装载基址（可为 0，另有 valid 标记） */
static int g_st_base_valid;        /* 基址是否已识别 */
static uint64_t g_st_base_hint;    /* ARMEMU_TRACE_SELFTEST_BASE：直跑子检查时显式给定 */
static int g_st_hint_valid;
static int64_t g_st_delta;         /* 构建偏移：system=0，conscrypt APEX=-0x7B440 */
static long g_st_n;                /* selftest 事件行数 */
static int g_st_active, g_st_svc_active;  /* emu64_run 入口缓存的开关 */

/* ---------- 波31：EL0 syscall 退出现场环形缓冲 ----------
 * ARMEMU_EXIT_RING=N（N>0 开启，默认关闭；最多 1<<20）记录最近 N 条 EL0
 * SVC；遇到 exit(93)/exit_group(94) 或 tgkill 致命信号时按时间顺序 dump，
 * 并由 ARMEMU_EXIT_RING_MAX 限制 dump 次数（默认 16）。仅诊断用，关闭时
 * 只在 SVC 处多一次 `if (!g_svc_ring)` 判断。 */
struct armemu_svc_rec {
    uint64_t cyc, pc, x[6];
    uint32_t nr;
};
static struct armemu_svc_rec *g_svc_ring;
static uint32_t g_svc_ring_n, g_svc_ring_head, g_svc_ring_cnt;
static long g_exit_ring_max = 16, g_exit_dumps;
static long g_exit_ring_print = 256;   /* 每次 dump 最多打印的环形条数 */
static uint64_t g_last_app_proc_cyc;   /* 最近一次 app_process* execve 的 cycle */
static uint64_t g_zygote_win = 500000000ull; /* 只 dump 该窗口内的退出/信号 */
/* 波38：可选 cycle 过滤，只 dump 指定窗口（避免长跑中早期退出耗尽配额）。 */
static uint64_t g_er_lo, g_er_hi;
static int g_er_only_exit;
static int st_in_er_window(emu64 *e) {
    if (!g_er_hi) return 1;
    return e->cycles >= g_er_lo && e->cycles <= g_er_hi;
}

static void st_exit_ring_cfg(void) {
    const char *s = getenv("ARMEMU_EXIT_RING");
    if (!s) return;
    long n = atol(s);
    if (n <= 0) return;
    if (n > (1 << 20)) n = 1 << 20;
    g_svc_ring = calloc((size_t)n, sizeof *g_svc_ring);
    if (!g_svc_ring) return;
    g_svc_ring_n = (uint32_t)n;
    const char *m = getenv("ARMEMU_EXIT_RING_MAX");
    if (m) {
        long v = atol(m);
        if (v >= 0) g_exit_ring_max = v;
    }
    const char *p = getenv("ARMEMU_EXIT_RING_PRINT");
    if (p) {
        long v = atol(p);
        if (v > 0) g_exit_ring_print = v;
    }
    const char *w = getenv("ARMEMU_ZYGOTE_WINDOW");
    if (w) {
        unsigned long long v = strtoull(w, NULL, 0);
        if (v) g_zygote_win = v;
    }
    const char *lo = getenv("ARMEMU_EXIT_RING_LO");
    const char *hi = getenv("ARMEMU_EXIT_RING_HI");
    if (lo) g_er_lo = strtoull(lo, NULL, 0);
    if (hi) g_er_hi = strtoull(hi, NULL, 0);
    g_er_only_exit = getenv("ARMEMU_EXIT_RING_ONLY_EXIT") != NULL;
    fprintf(stderr, "[exitring] enabled n=%u maxdumps=%ld print=%ld win=%llu\n",
            g_svc_ring_n, g_exit_ring_max, g_exit_ring_print,
            (unsigned long long)g_zygote_win);
}

/* 仅当最近发生过 app_process* execve（zygote 启动/重启）且当前仍在窗口内时，
 * 退出/致命信号才值得 dump；否则早期 boot 的 exec 服务噪声会耗尽 dump 配额。 */
static int st_in_zygote_window(emu64 *e) {
    return g_last_app_proc_cyc && e->cycles >= g_last_app_proc_cyc &&
           (e->cycles - g_last_app_proc_cyc) <= g_zygote_win;
}

static inline void st_svc_record(emu64 *e) {
    if (!g_svc_ring) return;
    struct armemu_svc_rec *r = &g_svc_ring[g_svc_ring_head];
    r->cyc = e->cycles;
    r->pc = e->pc;
    r->nr = (uint32_t)(e->x[8] & 0xffffffffu);
    for (int i = 0; i < 6; i++) r->x[i] = e->x[i];
    g_svc_ring_head = (g_svc_ring_head + 1) % g_svc_ring_n;
    if (g_svc_ring_cnt < g_svc_ring_n) g_svc_ring_cnt++;
}

static void st_exit_ring_dump(emu64 *e, const char *tag, uint32_t trig_nr) {
    if (!g_svc_ring || g_exit_dumps >= g_exit_ring_max) return;
    if (g_er_only_exit && trig_nr != 93 && trig_nr != 94) return;
    if (!st_in_er_window(e)) return;
    g_exit_dumps++;
    fprintf(stderr, "[exitring %ld] tag=%s cyc=%llu trig_nr=%u cnt=%u\n",
            g_exit_dumps, tag, (unsigned long long)e->cycles, trig_nr,
            g_svc_ring_cnt);
    uint32_t cnt = g_svc_ring_cnt;
    if ((long)cnt > g_exit_ring_print) cnt = (uint32_t)g_exit_ring_print;
    uint32_t start = (g_svc_ring_head + g_svc_ring_n - cnt) % g_svc_ring_n;
    for (uint32_t i = 0; i < cnt; i++) {
        const struct armemu_svc_rec *r = &g_svc_ring[(start + i) % g_svc_ring_n];
        fprintf(stderr,
                "[er %ld] cyc=%llu pc=%llx nr=%u x0=%llx x1=%llx x2=%llx "
                "x3=%llx x4=%llx x5=%llx\n",
                g_exit_dumps, (unsigned long long)r->cyc,
                (unsigned long long)r->pc, r->nr,
                (unsigned long long)r->x[0], (unsigned long long)r->x[1],
                (unsigned long long)r->x[2], (unsigned long long)r->x[3],
                (unsigned long long)r->x[4], (unsigned long long)r->x[5]);
    }
}

static void st_undef_note(emu64 *e) {
    if (!g_svc_ring) return;
    static long n = 0;
    if (n < 64)
        fprintf(stderr, "[exitring-undef %ld] pc=%llx insn=%08x\n",
                n, (unsigned long long)e->pc, e->cur_insn);
    n++;
}

/* ---------- 波32：mem_write 区间 watchpoint ----------
 * 目的：抓「把非规范值写入内核 slab/maple 元数据字段」的第一现场写入指令。
 * 只做命中记录与退出 dump，默认关闭；命中判定在翻译后、真正落盘前进行，
 * 因此既能看到 guest 视角 VA，也能看到模拟器实际写入的 PA——用于区分
 * 「指令语义错」与「地址翻译/落页错」。 */
#define ARMEMU_WATCH_RANGES 4
static struct armemu_watch_rec *g_wp_ring;
static uint32_t g_wp_n, g_wp_head, g_wp_cnt;
static int g_wp_inited, g_wp_active;
static int g_wp_kind;            /* 0=both 1=va 2=pa */
static int g_wp_anom;            /* 1=只记异常指针值 */
static uint64_t g_wp_min_val;    /* ANOM 模式附加阈值：小于该值视为普通计数 */
static int g_wp_stop;
/* 值匹配触发：命中地址区间且写入值等于 VAL（可按 VAL_MASK 掩码）时停止，
 * 用于抓「写入了某个具体的坏值」的指令——即使坏值本身仍是规范内核指针
 * （例如 runF list_del 现场 next->prev=0xfffffffe00fb9488）。 */
static uint64_t g_wp_val, g_wp_val2, g_wp_val_mask = ~0ull;
static int g_wp_val_on, g_wp_val2_on;
static long g_wp_print = 256;
static uint64_t g_wp_lo[ARMEMU_WATCH_RANGES], g_wp_hi[ARMEMU_WATCH_RANGES];
static uint64_t g_wp_mask[ARMEMU_WATCH_RANGES];
static int g_wp_nranges;
static volatile int g_wp_stop_flag;
static uint64_t g_wp_anom_cyc, g_wp_anom_pc, g_wp_anom_val;
static int g_wp_have_anom;

/* 8 字节「非规范内核指针」：kernel VA_BITS=39 时合法直接映射指针 bits63:39
 * 全 1；非零且不满足即视为可疑（覆盖 0x0026…、0xffb2… 这类污染值）。 */
static inline int wp_ptr_anom(uint64_t val) {
    if (!val) return 0;
    return (val & 0xFFFFFF8000000000ull) != 0xFFFFFF8000000000ull;
}

static void wp_cfg_once(void) {
    if (g_wp_inited) return;
    g_wp_inited = 1;
    const char *lo = getenv("ARMEMU_WATCH_LO");
    const char *hi = getenv("ARMEMU_WATCH_HI");
    const char *kind = getenv("ARMEMU_WATCH_KIND");
    const char *mask = getenv("ARMEMU_WATCH_MASK");
    g_wp_kind = 0;
    if (kind && strcmp(kind, "va") == 0) g_wp_kind = 1;
    else if (kind && strcmp(kind, "pa") == 0) g_wp_kind = 2;
    g_wp_anom = getenv("ARMEMU_WATCH_ANOM") ? 1 : 0;
    { const char *mv = getenv("ARMEMU_WATCH_MIN");
      if (mv) g_wp_min_val = strtoull(mv, NULL, 0); }
    g_wp_stop = getenv("ARMEMU_WATCH_STOP") ? 1 : 0;
    {
        const char *vm = getenv("ARMEMU_WATCH_VAL_MASK");
        if (vm) g_wp_val_mask = strtoull(vm, NULL, 0);
        const char *v = getenv("ARMEMU_WATCH_VAL");
        if (v) { g_wp_val = strtoull(v, NULL, 0); g_wp_val_on = 1; }
        const char *v2 = getenv("ARMEMU_WATCH_VAL2");
        if (v2) { g_wp_val2 = strtoull(v2, NULL, 0); g_wp_val2_on = 1; }
    }
    const char *pr = getenv("ARMEMU_WATCH_PRINT");
    if (pr) { long v = atol(pr); if (v > 0) g_wp_print = v; }
    if (lo && hi) {
        g_wp_lo[g_wp_nranges] = strtoull(lo, NULL, 0);
        g_wp_hi[g_wp_nranges] = strtoull(hi, NULL, 0);
        g_wp_mask[g_wp_nranges] = mask ? strtoull(mask, NULL, 0) : 0;
        g_wp_nranges++;
    }
    /* 第 2/3/4 区间：LO2..LO4（可选，用于同时监视多个 slab/LRU 元数据节点） */
    for (int ri = 2; ri <= 4; ri++) {
        char nam[32];
        snprintf(nam, sizeof nam, "ARMEMU_WATCH_LO%d", ri);
        const char *l = getenv(nam);
        snprintf(nam, sizeof nam, "ARMEMU_WATCH_HI%d", ri);
        const char *h = getenv(nam);
        if (!l || !h) continue;
        g_wp_lo[g_wp_nranges] = strtoull(l, NULL, 0);
        g_wp_hi[g_wp_nranges] = strtoull(h, NULL, 0);
        snprintf(nam, sizeof nam, "ARMEMU_WATCH_MASK%d", ri);
        const char *mk = getenv(nam);
        g_wp_mask[g_wp_nranges] = mk ? strtoull(mk, NULL, 0) : 0;
        g_wp_nranges++;
    }
    if (g_wp_nranges > 0) {
        uint32_t cap = 524288;
        const char *mc = getenv("ARMEMU_WATCH_MAX");
        if (mc) { long v = atol(mc); if (v > 0 && v <= (1 << 22)) cap = (uint32_t)v; }
        g_wp_ring = calloc((size_t)cap, sizeof *g_wp_ring);
        if (g_wp_ring) g_wp_n = cap;
        g_wp_active = g_wp_ring != NULL;
    }
    fprintf(stderr,
            "[watch] active=%d ranges=%d kind=%d anom=%d stop=%d print=%ld cap=%u\n",
            g_wp_active, g_wp_nranges, g_wp_kind, g_wp_anom, g_wp_stop,
            g_wp_print, g_wp_n);
}

static inline int wp_hit(uint64_t va, uint64_t pa, int bytes) {
    for (int i = 0; i < g_wp_nranges; i++) {
        uint64_t m = g_wp_mask[i];
        int hit = 0;
        if (m) {
            if ((g_wp_kind & 1) && ((va & m) == (g_wp_lo[i] & m))) hit = 1;
            if (!hit && (g_wp_kind & 2) && ((pa & m) == (g_wp_lo[i] & m))) hit = 1;
        } else {
            uint64_t lo = g_wp_lo[i], hi = g_wp_hi[i];
            if ((g_wp_kind & 1) && va >= lo && va + bytes <= hi + 1) hit = 1;
            if (!hit && (g_wp_kind & 2) && pa >= lo && pa + bytes <= hi + 1) hit = 1;
        }
        if (hit) return 1;
    }
    return 0;
}

static inline void wp_record(emu64 *e, uint64_t va, uint64_t pa,
                             int bytes, uint64_t val) {
    struct armemu_watch_rec *r = &g_wp_ring[g_wp_head];
    r->cyc = e->cycles; r->pc = e->pc; r->va = va; r->pa = pa;
    r->val = val; r->el = e->el; r->bytes = (uint8_t)bytes;
    g_wp_head = (g_wp_head + 1) % g_wp_n;
    if (g_wp_cnt < g_wp_n) g_wp_cnt++;
    if (wp_ptr_anom(val) && bytes == 8) {
        if (!g_wp_have_anom) {
            g_wp_have_anom = 1;
            g_wp_anom_cyc = e->cycles; g_wp_anom_pc = e->pc; g_wp_anom_val = val;
        }
        /* 异常值停止仅在显式开启 ANOM 过滤时生效，避免把合法小整数写
         * （如计数 0x1000）误判为污染而提前停机。 */
        if (g_wp_stop && g_wp_anom) g_wp_stop_flag = 1;
    }
    if (g_wp_stop && bytes > 0 &&
        ((g_wp_val_on && (val & g_wp_val_mask) == (g_wp_val & g_wp_val_mask)) ||
         (g_wp_val2_on && (val & g_wp_val_mask) == (g_wp_val2 & g_wp_val_mask))))
        g_wp_stop_flag = 1;
}

static void armemu_watch_try(emu64 *e, uint64_t va, uint64_t pa,
                             int bytes, uint64_t val) {
    if (!g_wp_active) return;
    if (!wp_hit(va, pa, bytes)) return;
    if (g_wp_anom &&
        !(bytes == 8 && val >= g_wp_min_val && wp_ptr_anom(val))) return;
    wp_record(e, va, pa, bytes, val);
}

int armemu_watch_active(void) { wp_cfg_once(); return g_wp_active; }
uint32_t armemu_watch_count(void) { return g_wp_cnt; }
const struct armemu_watch_rec *armemu_watch_at(uint32_t idx) {
    if (idx >= g_wp_cnt) return NULL;
    uint32_t start = (g_wp_head + g_wp_n - g_wp_cnt) % g_wp_n;
    return &g_wp_ring[(start + idx) % g_wp_n];
}
uint32_t armemu_watch_anomaly(uint64_t *cyc, uint64_t *pc, uint64_t *val) {
    if (!g_wp_have_anom) return 0;
    if (cyc) *cyc = g_wp_anom_cyc;
    if (pc) *pc = g_wp_anom_pc;
    if (val) *val = g_wp_anom_val;
    return 1;
}

void armemu_watch_dump(emu64 *e) {
    (void)e;
    if (!g_wp_inited) wp_cfg_once();
    if (!g_wp_active) return;
    fprintf(stderr, "[watch] hits=%u first_anom=%d cyc=%llu pc=%llx val=%llx\n",
            g_wp_cnt, g_wp_have_anom,
            (unsigned long long)g_wp_anom_cyc,
            (unsigned long long)g_wp_anom_pc,
            (unsigned long long)g_wp_anom_val);
    uint32_t cnt = g_wp_cnt;
    if ((long)cnt > g_wp_print) cnt = (uint32_t)g_wp_print;
    uint32_t start = (g_wp_head + g_wp_n - cnt) % g_wp_n;
    for (uint32_t i = 0; i < cnt; i++) {
        const struct armemu_watch_rec *r = &g_wp_ring[(start + i) % g_wp_n];
        fprintf(stderr,
                "[wp %u] cyc=%llu pc=%llx el=%u sz=%u va=%llx pa=%llx val=%llx\n",
                i, (unsigned long long)r->cyc, (unsigned long long)r->pc,
                (unsigned)r->el, (unsigned)r->bytes,
                (unsigned long long)r->va, (unsigned long long)r->pa,
                (unsigned long long)r->val);
    }
    /* 可选：把整个环形缓冲按时间顺序落二进制，供离线重建元数据演变史。 */
    const char *out = getenv("ARMEMU_WATCH_OUT");
    if (out && g_wp_active) {
        FILE *f = fopen(out, "wb");
        if (f) {
            uint32_t cnt = g_wp_cnt;
            uint32_t start = (g_wp_head + g_wp_n - cnt) % g_wp_n;
            for (uint32_t i = 0; i < cnt; i++)
                fwrite(&g_wp_ring[(start + i) % g_wp_n],
                       sizeof(struct armemu_watch_rec), 1, f);
            fclose(f);
            fprintf(stderr, "[watch] ring dumped to %s (%u recs)\n", out, cnt);
        }
    }
}

/* 停止第一现场：写指令编码、全部 GP 寄存器、被写槽位前后内存。
 * 用于把「谁写了什么」直接落到指令与寄存器级别，避免二次长跑。 */
void armemu_watch_report_stop(emu64 *e) {
    if (!g_wp_inited) wp_cfg_once();
    if (!g_wp_active || g_wp_cnt == 0) return;
    const struct armemu_watch_rec *r = armemu_watch_at(g_wp_cnt - 1);
    fprintf(stderr,
            "[watch-stop] cyc=%llu pc=%llx el=%u sz=%u va=%llx pa=%llx "
            "val=%llx insn=%08x\n",
            (unsigned long long)r->cyc, (unsigned long long)r->pc,
            (unsigned)r->el, (unsigned)r->bytes,
            (unsigned long long)r->va, (unsigned long long)r->pa,
            (unsigned long long)r->val, e->cur_insn);
    fprintf(stderr,
            "[watch-stop] x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx "
            "x6=%llx x7=%llx x8=%llx x9=%llx\n",
            (unsigned long long)e->x[0], (unsigned long long)e->x[1],
            (unsigned long long)e->x[2], (unsigned long long)e->x[3],
            (unsigned long long)e->x[4], (unsigned long long)e->x[5],
            (unsigned long long)e->x[6], (unsigned long long)e->x[7],
            (unsigned long long)e->x[8], (unsigned long long)e->x[9]);
    fprintf(stderr,
            "[watch-stop] x10=%llx x11=%llx x12=%llx x13=%llx x14=%llx "
            "x15=%llx x16=%llx x17=%llx x18=%llx x19=%llx\n",
            (unsigned long long)e->x[10], (unsigned long long)e->x[11],
            (unsigned long long)e->x[12], (unsigned long long)e->x[13],
            (unsigned long long)e->x[14], (unsigned long long)e->x[15],
            (unsigned long long)e->x[16], (unsigned long long)e->x[17],
            (unsigned long long)e->x[18], (unsigned long long)e->x[19]);
    fprintf(stderr,
            "[watch-stop] x20=%llx x21=%llx x22=%llx x23=%llx x24=%llx "
            "x25=%llx x26=%llx x27=%llx x28=%llx x29=%llx x30=%llx\n",
            (unsigned long long)e->x[20], (unsigned long long)e->x[21],
            (unsigned long long)e->x[22], (unsigned long long)e->x[23],
            (unsigned long long)e->x[24], (unsigned long long)e->x[25],
            (unsigned long long)e->x[26], (unsigned long long)e->x[27],
            (unsigned long long)e->x[28], (unsigned long long)e->x[29],
            (unsigned long long)e->x[30]);
    fprintf(stderr,
            "[watch-stop] sp=%llx nzcv=%x elr=%llx spsr=%llx ttbr0=%llx ttbr1=%llx\n",
            (unsigned long long)e->sp[e->el & 3], (unsigned)e->nzcv,
            (unsigned long long)e->elr_el[e->el & 3],
            (unsigned long long)e->spsr_el[e->el & 3],
            (unsigned long long)e->ttbr0_el1, (unsigned long long)e->ttbr1_el1);
    uint64_t base = r->pa & ~(uint64_t)0x3f;
    for (int row = 0; row < 4; row++) {
        uint64_t a = base + row * 16;
        if (a >= e->memsz) break;
        fprintf(stderr, "[watch-mem] %llx:", (unsigned long long)a);
        for (int k = 0; k < 16 && a + k < e->memsz; k++)
            fprintf(stderr, " %02x", e->mem[a + k]);
        fprintf(stderr, "\n");
    }
    /* 深度现场：kmem_cache_alloc 停点处 s=x0、旧 object=x24。
     * 解析 s->offset/random 并转储旧 object 头部，用于判断坏值是
     * 「对象内存内容已被污染」还是「解密算术/加载路径」问题。 */
    if ((e->x[0] >> 48) == 0xffffULL) {
        uint64_t rnd = 0, objhdr[8];
        uint32_t off32 = 0;
        if (abort_safe_read(e, e->x[0] + 0xb8, 8, &rnd))
            rnd = 0;
        uint64_t ow = 0;
        if (abort_safe_read(e, e->x[0] + 0x28, 8, &ow) == 0)
            off32 = (uint32_t)ow;
        fprintf(stderr,
                "[watch-deep] s=%llx offset=%x random=%llx old_obj=x24=%llx\n",
                (unsigned long long)e->x[0], off32,
                (unsigned long long)rnd, (unsigned long long)e->x[24]);
        if ((e->x[24] >> 48) == 0xffffULL) {
            int ok = 1;
            for (int i = 0; i < 8 && ok; i++)
                ok = abort_safe_read(e, e->x[24] + i * 8, 8, &objhdr[i]) == 0;
            if (ok) {
                for (int i = 0; i < 8; i++)
                    fprintf(stderr, "[watch-deep] obj+%02x: %016llx\n",
                            i * 8, (unsigned long long)objhdr[i]);
                /* 复算 SLUB 硬化解密：object=sbfx56(old)；addr=object+off；
                 * next = stored ^ random ^ rev(sbfx56(addr))。 */
                uint64_t obj = e->x[24] & 0x00ffffffffffffffull;
                if ((obj >> 55) & 1) obj |= 0xff00000000000000ull;
                uint64_t addr = obj + off32;
                uint64_t sw = addr & 0x00ffffffffffffffull;
                if ((sw >> 55) & 1) sw |= 0xff00000000000000ull;
                uint64_t rv = 0;
                for (int i = 0; i < 8; i++)
                    rv |= ((sw >> (8 * i)) & 0xffull) << (8 * (7 - i));
                uint64_t stored = objhdr[0];
                fprintf(stderr,
                        "[watch-deep] deobf(stored)=%016llx (x25=%016llx)\n",
                        (unsigned long long)(stored ^ rnd ^ rv),
                        (unsigned long long)e->x[25]);
            }
        }
    }
}

void armemu_watch_reset(void) {
    if (g_wp_ring) { free(g_wp_ring); g_wp_ring = NULL; }
    g_wp_n = g_wp_head = g_wp_cnt = 0;
    g_wp_inited = g_wp_active = g_wp_nranges = 0;
    g_wp_kind = g_wp_anom = g_wp_stop = 0;
    g_wp_val = g_wp_val2 = 0;
    g_wp_val_mask = ~0ull;
    g_wp_val_on = g_wp_val2_on = 0;
    g_wp_have_anom = 0;
    g_wp_stop_flag = 0;
    for (int i = 0; i < ARMEMU_WATCH_RANGES; i++) {
        g_wp_lo[i] = g_wp_hi[i] = g_wp_mask[i] = 0;
    }
}

static void st_probe_init(void) {
    memset(&g_st, 0, sizeof g_st);
    g_st.on = getenv("ARMEMU_TRACE_SELFTEST") ? 1 : 0;
    g_st.svc = getenv("ARMEMU_TRACE_SVC") ? 1 : 0;
    st_exit_ring_cfg();
    wp_cfg_once();               /* 波32：mem_write 区间 watchpoint */
    const char *lo = getenv("ARMEMU_TRACE_CYC_LO");
    const char *hi = getenv("ARMEMU_TRACE_CYC_HI");
    g_st.lo = lo ? strtoull(lo, NULL, 0) : 0ull;
    g_st.hi = hi ? strtoull(hi, NULL, 0) : ~0ull;
    const char *m = getenv("ARMEMU_TRACE_MAX");
    g_st.max = m ? atol(m) : 20000L;
    const char *hint = getenv("ARMEMU_TRACE_SELFTEST_BASE");
    if (hint && !g_st_base_hint) {
        g_st_base_hint = strtoull(hint, NULL, 0);
        g_st_hint_valid = 1;
    }
    g_st.init = 1;
    fprintf(stderr, "[st] cfg on=%d svc=%d lo=%llu hi=%llu max=%ld\n",
            g_st.on, g_st.svc, (unsigned long long)g_st.lo,
            (unsigned long long)g_st.hi, g_st.max);
}

static int st_window(emu64 *e) {
    return e->cycles >= g_st.lo && e->cycles <= g_st.hi;
}

/* 波28 规避开关：ARMEMU_SUPPRESS_SELFTEST_REBOOT=1 时，把 init 因
 * reboot_on_failure 发起的、命令串恰为 "reboot,boringssl-self-check-failed"
 * 的 restart2 请求在 SVC 边界伪造成成功返回（x0=0），让启动继续。
 * 仅匹配该精确命令；其余 reboot/shutdown/poweroff 语义不变。
 * 欠账：32 位 boringssl_self_test32 仍无法执行（模拟器无 AArch32），
 * 因此自检失败本身未被修复，只是不再重启——见 docs/android/L4B-STATUS.md §25。 */
static int st_suppress_on(void) {
    static int v = -1;
    if (v < 0) v = getenv("ARMEMU_SUPPRESS_SELFTEST_REBOOT") ? 1 : 0;
    return v;
}

static int st_guest_str(emu64 *e, uint64_t va, char *buf, int cap);

/* 另一条更靠前的规避路径：32 位 boringssl_self_test32 在模拟器的失败点是
 * execve(ENOEXEC，内核见 id_aa64pfr0.EL0=1 不支持 AArch32)，init 子进程随后
 * _exit(127) 触发 reboot_on_failure。这里记录该 execve，并在紧随其后的
 * exit_group(127) 上把退出状态改写为 0——注意必须继续向量化让内核真正终止
 * 该任务（此前直接跳过向量导致子进程存活并引发后续崩溃/崩溃转储链，见 §25）。
 * 返回值：0=无需处理；2=已改写 x0，调用方应继续走正常异常向量。 */
static uint64_t g_st_bad_exec_cyc;

void armemu_selftest_prime_bad_exec(uint64_t cyc) {  /* 仅 test_core/诊断用 */
    g_st_bad_exec_cyc = cyc;
}

static int st_try_service_ok(emu64 *e) {
    if (!st_suppress_on()) return 0;
    unsigned nr = (unsigned)(e->x[8] & 0xffffffffu);
    if (nr == 221) {                             /* execve */
        char path[160]; path[0] = 0;
        if (e->x[0]) st_guest_str(e, e->x[0], path, sizeof path);
        if (strstr(path, "boringssl_self_test32")) {
            g_st_bad_exec_cyc = e->cycles;
            static long n = 0;
            if (n < 4)
                fprintf(stderr, "[st] note failed execve "
                                "boringssl_self_test32 cyc=%llu\n",
                        (unsigned long long)e->cycles);
            n++;
        }
        return 0;
    }
    if (nr == 94) {                              /* exit_group */
        if (g_st_bad_exec_cyc && e->cycles - g_st_bad_exec_cyc < 200000000ull &&
            (uint8_t)e->x[0] == 127) {
            fprintf(stderr, "[st] fake ok exit_group 127->0 cyc=%llu\n",
                    (unsigned long long)e->cycles);
            g_st_bad_exec_cyc = 0;
            e->x[0] = 0;                         /* 内核将以此状态终止任务 */
            return 2;
        }
    }
    return 0;
}

static int st_try_suppress_reboot(emu64 *e, uint64_t next) {
    if (!st_suppress_on()) return 0;
    unsigned nr = (unsigned)(e->x[8] & 0xffffffffu);
    if (nr != 142) return 0;                     /* asm-generic __NR_reboot */
    uint32_t m1 = (uint32_t)e->x[0], m2 = (uint32_t)e->x[1];
    uint32_t cmd = (uint32_t)e->x[2];
    if (m1 != 0xfee1deadu) return 0;
    /* init 传 LINUX_REBOOT_MAGIC2；其余合法 magic2 一并接受 */
    if (m2 != 0x28121969u && m2 != 0x05121996u &&
        m2 != 369367448u && m2 != 537993216u) return 0;
    if (cmd != 0xA1B2C3D4u) return 0;            /* LINUX_REBOOT_CMD_RESTART2 */
    char c[80]; c[0] = 0;
    if (e->x[3]) st_guest_str(e, e->x[3], c, sizeof c);
    /* init 把 rc 里的 "reboot,<reason>" 拆成动作与原因，syscall 实参只有
     * "<reason>"（串口亦只打印 reason）；兼容整串写法。 */
    const char *reason = c;
    if (strncmp(reason, "reboot,", 7) == 0) reason += 7;
    if (strcmp(reason, "boringssl-self-check-failed") != 0) {
        static long n_miss = 0;
        if (n_miss < 4)
            fprintf(stderr, "[st] reboot arg mismatch: '%s'\n", c);
        n_miss++;
        return 0;
    }
    static long n_suppressed = 0;
    if (n_suppressed < 8)
        fprintf(stderr, "[st] suppress boringssl self-test reboot cyc=%llu\n",
                (unsigned long long)e->cycles);
    n_suppressed++;
    e->x[0] = 0;                                 /* 伪装 restart2 成功 */
    e->pc = next;
    return 1;
}

static uint64_t st_translate(emu64 *e, uint64_t va) {
    if (!(e->sctlr_el1 & 1)) return mmu_boot_translate(e, va);
    struct mmu_walk_info wi;
    if (mmu_walk_full(e, va, &wi, NULL, NULL, 0) != 0) return 0;
    return wi.pa;
}

/* 安全读客户机 C 串（只走页表，不注入异常）；失败返回 -1 */
static int st_guest_str(emu64 *e, uint64_t va, char *buf, int cap) {
    int n = 0;
    while (n < cap - 1) {
        uint64_t pa = st_translate(e, va);
        if (!pa || pa >= e->memsz) break;
        char c = (char)e->mem[pa];
        if (!c) break;
        buf[n++] = c;
        va++;
    }
    buf[n] = 0;
    return n;
}

/* ---------- 波34：按 execve 路径子串追踪指定服务的 syscall ----------
 * 波33 版本以「execve 时刻用户 SP 精确相等」过滤线程，实际几乎永不命中，
 * 环形缓冲恒空（build/w33/runNet.err [trace-open] 后无任何记录即为此故）。
 * 本版改为：命中 execve 后在 execve 返回 EL0 的首条指令处取 TPIDR_EL0/SP
 * 作为线程身份，并在整个「已命中窗口」内记录全部 EL0 SVC 到环形缓冲
 * （带 tid），退出时按退出线程 tid 反查最后 K 条 —— 即使并发进程交错，
 * 也能把退出前的 syscall 序列与路径/日志写缓冲还原出来。
 * 默认关闭，env 门控；热路径只增加一次字符串比较。 */
#define ARMEMU_TP_MAXSUB 8
static char g_tp_sub[ARMEMU_TP_MAXSUB][64];
static int g_tp_nsub;
static char g_tp_tag[160];
static int g_tp_on, g_tp_live;
static long g_tp_max = 4096, g_tp_lines;
static uint64_t g_tp_tid;       /* execve 后首条 EL0 指令处的 TPIDR_EL0 */
static uint64_t g_tp_sp;
static int g_tp_wait;            /* execve 已命中，等待 EL0 首指令 */
static uint64_t g_tp_last_cyc;   /* 最近一次命中 execve 的 cycle */
static uint64_t g_tp_win = 100000000000ULL;  /* 退出事件归属窗口 */
static int g_tp_dump_zero;      /* 波38：status==0 的 exit 也导出环形现场 */

/* 波38：EL0 退出/致命信号时按候选名扫描当前 task_struct（TPIDR_EL1），
 * 用于给 [trace-exit]/[exit] 归因具体进程。默认关闭，env 门控。
 * 说明：Linux arm64 的 comm 位于 task_struct 前部，扫描前 0x900 字节
 * 即可命中；命中多个时全部打印，人工判读。 */
static const char *g_comm_cands[] = {
    "app_process64", "zygote", "netd", "statsd", "keystore2",
    "audioserver", "logcat", "crash_dump64", "servicemanager",
    "vold", "init", "gsid", "apexd", "surfaceflinger",
    "system_server", "media.codec", "codec2", "bootanim",
};
static int g_exit_comm;
static int st_guest_mem(emu64 *e, uint64_t va, void *buf, int n);
static void comm_cfg(void) { g_exit_comm = getenv("ARMEMU_EXIT_COMM") != NULL; }
/* 本 ACK android14-6.1 内核的 per-cpu `__entry_task`（=current）符号 VA。
 * 仅诊断用，随内核版本失效；由 System.map（build/w13-ack-system.map）核得。 */
#define ARMEMU_ENTRY_TASK_VA 0xffffffc009c1b308ULL
static void comm_scan(emu64 *e, const char *tag, unsigned nr) {
    if (!g_exit_comm) return;
    static int done;
    if (!done) { done = 1; comm_cfg(); }
    if (!g_exit_comm) return;
    uint64_t cur = 0;
    if (st_guest_mem(e, ARMEMU_ENTRY_TASK_VA, &cur, 8) != 8 || !cur) {
        fprintf(stderr, "[comm] %s cyc=%llu nr=%u entry_task-unavail\n",
                tag, (unsigned long long)e->cycles, nr);
        return;
    }
    uint64_t base = cur;
    if ((base >> 48) != 0xffffULL) {
        fprintf(stderr, "[comm] %s cyc=%llu nr=%u task=%llx nonkernel\n",
                tag, (unsigned long long)e->cycles, nr,
                (unsigned long long)base);
        return;
    }
    /* task_struct 前部扫描；分块读，容忍末尾未映射页。 */
    unsigned char buf[0x900];
    size_t got = 0;
    while (got < sizeof buf) {
        int n = (int)(sizeof buf - got);
        if (n > 64) n = 64;
        int r = st_guest_mem(e, base + got, buf + got, n);
        if (r <= 0) break;
        got += (size_t)r;
        if ((size_t)r < (size_t)n) break;
    }
    if (!got) {
        fprintf(stderr, "[comm] %s cyc=%llu nr=%u base=%llx read-fail\n",
                tag, (unsigned long long)e->cycles, nr,
                (unsigned long long)base);
        return;
    }
    int hit = 0;
    for (size_t i = 0; i < sizeof g_comm_cands / sizeof g_comm_cands[0]; i++) {
        const char *c = g_comm_cands[i];
        size_t cl = strlen(c);
        for (size_t off = 0; off + cl <= got; off++)
            if (memcmp(buf + off, c, cl) == 0) {
                fprintf(stderr,
                        "[comm] %s cyc=%llu nr=%u tid=%llx base=%llx "
                        "match='%s' off=0x%zx\n",
                        tag, (unsigned long long)e->cycles, nr,
                        (unsigned long long)e->tpidr_el0, (unsigned long long)base,
                        c, off);
                hit = 1;
                break;
            }
    }
    (void)hit;
    if (!hit)
        fprintf(stderr,
                "[comm] %s cyc=%llu nr=%u tid=%llx task=%llx nomatch\n",
                tag, (unsigned long long)e->cycles, nr,
                (unsigned long long)e->tpidr_el0, (unsigned long long)base);
}

static int st_guest_mem(emu64 *e, uint64_t va, void *buf, int n) {
    unsigned char *b = buf;
    for (int i = 0; i < n; i++) {
        uint64_t pa = st_translate(e, va + (uint64_t)i);
        if (!pa || pa >= e->memsz) return i;
        b[i] = (unsigned char)e->mem[pa];
    }
    return n;
}

/* ---------- 波48：mmap 族 syscall 取证（env 门控，默认关闭） ----------
 * 背景：§47 实测 ART LinkMethods 把 boot-framework.oat .rodata 地址当 ArtMethod*。
 * 模拟器不实现 guest syscall——EL0 SVC 全部向量化给真实 guest Linux 内核，
 * mmap/mprotect/munmap/mremap/... 语义由 guest 内核提供；模拟器只负责 MMU
 * 翻译与内存后备。为判定关键 VA 的映射来源（哪次 mmap、文件/匿名、长度），
 * 记录目标 syscall 入口实参与 ERET-to-EL0 时的返回值。
 * env：ARMEMU_MMAPLOG=1；ARMEMU_MMAPLOG_MAX 行数上限（默认 6000）。 */
static int g_mm_on;
static long g_mm_max = 6000, g_mm_n;
static uint64_t g_mm_lo = 0, g_mm_hi = ~0ull;
static int g_mm_pend_on;
static unsigned g_mm_pend_nr;
static uint64_t g_mm_pend_cyc;
static char g_mm_pend_path[128];
static char g_mm_fd_path[64][128];
static void mm_cfg(void) {
    static int done;
    if (done) return;
    done = 1;
    g_mm_on = getenv("ARMEMU_MMAPLOG") != NULL;
    const char *m = getenv("ARMEMU_MMAPLOG_MAX");
    if (m) { long v = atol(m); if (v > 0) g_mm_max = v; }
    const char *lo = getenv("ARMEMU_MMAPLOG_LO");
    const char *hi = getenv("ARMEMU_MMAPLOG_HI");
    if (lo) g_mm_lo = strtoull(lo, NULL, 0);
    if (hi) g_mm_hi = strtoull(hi, NULL, 0);
    if (g_mm_on)
        fprintf(stderr, "[mm] mmaplog on, max=%ld win=[%llu,%llu]\n",
                g_mm_max, (unsigned long long)g_mm_lo,
                (unsigned long long)g_mm_hi);
}
/* asm-generic unistd：arm64 通用号 */
static const char *mm_name(unsigned nr) {
    switch (nr) {
        case 56:  return "openat";
        case 57:  return "close";
        case 214: return "brk";
        case 215: return "munmap";
        case 216: return "mremap";
        case 222: return "mmap";
        case 226: return "mprotect";
        case 233: return "madvise";
        case 279: return "memfd_create";
        case 437: return "openat2";
        default:  return "?";
    }
}
static int mm_interesting(unsigned nr) {
    return nr == 56 || nr == 57 || nr == 214 || nr == 215 || nr == 216 ||
           nr == 222 || nr == 226 || nr == 233 || nr == 279 || nr == 437;
}
static void mm_entry(emu64 *e) {
    if (!g_mm_on) return;
    if (e->cycles < g_mm_lo || e->cycles > g_mm_hi) return;
    if (g_mm_n >= g_mm_max) return;
    unsigned nr = (unsigned)(e->x[8] & 0xffffffffu);
    if (!mm_interesting(nr)) return;
    char path[160]; path[0] = 0;
    if ((nr == 56 || nr == 437) && e->x[1])
        st_guest_str(e, e->x[1], path, sizeof path);
    else if (nr == 279 && e->x[0])
        st_guest_str(e, e->x[0], path, sizeof path);
    /* mmap 行带 fd→path（打开时的路径表） */
    char fdpath[128]; fdpath[0] = 0;
    if (nr == 222 || nr == 216) {
        unsigned fd = (unsigned)(e->x[4] & 0xffffffffu);
        if (fd < 64 && g_mm_fd_path[fd][0]) snprintf(fdpath, sizeof fdpath, "%s",
                                                     g_mm_fd_path[fd]);
    }
    fprintf(stderr,
            "[mm] cyc=%llu tid=%llx nr=%s a0=%llx a1=%llx a2=%llx "
            "a3=%llx a4=%llx a5=%llx%s%s%s%s\n",
            (unsigned long long)e->cycles,
            (unsigned long long)e->tpidr_el0, mm_name(nr),
            (unsigned long long)e->x[0], (unsigned long long)e->x[1],
            (unsigned long long)e->x[2], (unsigned long long)e->x[3],
            (unsigned long long)e->x[4], (unsigned long long)e->x[5],
            path[0] ? " path=" : "", path,
            fdpath[0] ? " fdpath=" : "", fdpath);
    g_mm_n++;
    g_mm_pend_on = 1;
    g_mm_pend_nr = nr;
    g_mm_pend_cyc = e->cycles;
    snprintf(g_mm_pend_path, sizeof g_mm_pend_path, "%s", path);
}
/* 在 ERET-to-EL0 处回放上一目标 syscall 的 x0 返回值。ERET 前 x0 已是
 * 内核写入的返回值；仅取一次。openat 成功时登记 fd→path。 */
static void mm_ret(emu64 *e) {
    if (!g_mm_pend_on) return;
    g_mm_pend_on = 0;
    if (g_mm_n >= g_mm_max) return;
    if ((g_mm_pend_nr == 56 || g_mm_pend_nr == 437) &&
        (int64_t)e->x[0] >= 0 && (unsigned)e->x[0] < 64) {
        unsigned fd = (unsigned)e->x[0];
        snprintf(g_mm_fd_path[fd], sizeof g_mm_fd_path[fd], "%s",
                 g_mm_pend_path);
    } else if (g_mm_pend_nr == 279 && (int64_t)e->x[0] >= 0 &&
               (unsigned)e->x[0] < 64) {
        unsigned fd = (unsigned)e->x[0];
        snprintf(g_mm_fd_path[fd], sizeof g_mm_fd_path[fd], "memfd:%s",
                 g_mm_pend_path);
    }
    fprintf(stderr, "[mm-ret] cyc=%llu entry_cyc=%llu nr=%s ret=%llx\n",
            (unsigned long long)e->cycles,
            (unsigned long long)g_mm_pend_cyc, mm_name(g_mm_pend_nr),
            (unsigned long long)e->x[0]);
    g_mm_n++;
}
static void fprint_san_n(FILE *f, const char *s, int n) {
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        fputc((c >= 32 && c < 127) ? (int)c : '.', f);
    }
}

/* syscall 环形：避免长跑时实时打印撑爆 stderr；进程退出时导出最后 K 条。 */
struct armemu_tp_rec {
    uint64_t cyc, pc, nr, x0, x1, x2, x3, tid;
    char path[96];   /* openat/execve/mount 等第一路径参数 */
    char name[64];   /* setxattr/lsetxattr 的 xattr 名 */
    uint16_t namelen;
    char msg[160];   /* write/writev/sendto/xattr 值原始缓冲 */
    uint16_t msglen;
};
static struct armemu_tp_rec *g_tr;
static uint32_t g_tr_n, g_tr_head, g_tr_cnt;
static long g_tr_dump_k = 64;
static void tr_cfg(uint32_t cap) {
    if (cap == 0) return;
    if (cap > (1 << 18)) cap = 1 << 18;
    g_tr = calloc((size_t)cap, sizeof *g_tr);
    if (!g_tr) return;
    g_tr_n = cap;
    const char *k = getenv("ARMEMU_TRACE_DUMP_K");
    if (k) { long v = atol(k); if (v > 0 && v <= 256) g_tr_dump_k = v; }
    fprintf(stderr, "[trace-ring] cap=%u dump_k=%ld\n", g_tr_n, g_tr_dump_k);
}
static inline void tr_push(emu64 *e) {
    if (!g_tr || !g_tp_tag[0]) return;
    struct armemu_tp_rec *r = &g_tr[g_tr_head];
    unsigned nr = (unsigned)(e->x[8] & 0xffffffffu);
    r->cyc = e->cycles; r->pc = e->pc; r->nr = nr;
    r->x0 = e->x[0]; r->x1 = e->x[1]; r->x2 = e->x[2]; r->x3 = e->x[3];
    r->tid = e->tpidr_el0;
    r->path[0] = 0; r->msg[0] = 0; r->msglen = 0;
    r->name[0] = 0; r->namelen = 0;
    switch (nr) {
        case 5: case 6: {                /* setxattr/lsetxattr：观察 restorecon */
            if (e->x[0]) st_guest_str(e, e->x[0], r->path, sizeof r->path);
            if (e->x[1]) st_guest_str(e, e->x[1], r->name, sizeof r->name);
            if (e->x[2]) {
                uint64_t n = e->x[3];
                if (n > sizeof r->msg) n = sizeof r->msg;
                st_guest_mem(e, e->x[2], r->msg, (int)n);
                r->msglen = (uint16_t)n;
            }
            break;
        }
        case 56: case 79: case 48: case 291:  /* openat/newfstatat/faccessat/statx */
            if (e->x[1]) st_guest_str(e, e->x[1], r->path, sizeof r->path);
            break;
        case 221: case 222: case 21:        /* execve/execveat/access */
            if (e->x[0]) st_guest_str(e, e->x[0], r->path, sizeof r->path);
            break;
        case 165:                            /* mount：目标路径 x2 */
            if (e->x[2]) st_guest_str(e, e->x[2], r->path, sizeof r->path);
            break;
        case 64: case 206:                   /* write/sendto：x1=buf x2=len */
            if (e->x[1]) {
                uint64_t n = e->x[2];
                if (n > sizeof r->msg) n = sizeof r->msg;
                st_guest_mem(e, e->x[1], r->msg, (int)n);
                r->msglen = (uint16_t)n;
            }
            break;
        case 66: {                           /* writev：取 iovec[0] */
            uint64_t iv[2];
            if (st_guest_mem(e, e->x[1], iv, sizeof iv) == (int)sizeof iv &&
                iv[0] && iv[1]) {
                uint64_t n = iv[1];
                if (n > sizeof r->msg) n = sizeof r->msg;
                st_guest_mem(e, iv[0], r->msg, (int)n);
                r->msglen = (uint16_t)n;
            }
            break;
        }
        default: break;
    }
    g_tr_head = (g_tr_head + 1) % g_tr_n;
    if (g_tr_cnt < g_tr_n) g_tr_cnt++;
}
static void tr_dump_tid(uint64_t tid, const char *tag, unsigned nr_ex,
                        uint64_t status) {
    if (!g_tr || !g_tr_cnt) return;
    uint32_t k = (uint32_t)g_tr_dump_k;
    if (k > g_tr_cnt) k = g_tr_cnt;
    uint32_t start = (g_tr_head + g_tr_n - k) % g_tr_n;
    uint32_t matched = 0;
    for (uint32_t i = 0; i < k; i++) {
        const struct armemu_tp_rec *r = &g_tr[(start + i) % g_tr_n];
        if (!tid || r->tid == tid) matched++;
    }
    fprintf(stderr, "[trace-dump] %s tid=%llx exit_nr=%u status=%llx matched=%u/%u\n",
            tag, (unsigned long long)tid, nr_ex, (unsigned long long)status,
            matched, k);
    for (uint32_t i = 0; i < k; i++) {
        const struct armemu_tp_rec *r = &g_tr[(start + i) % g_tr_n];
        if (tid && r->tid != tid) continue;
        fprintf(stderr,
                "[tr] cyc=%llu pc=%llx nr=%llx x0=%llx x1=%llx x2=%llx x3=%llx "
                "tid=%llx path='",
                (unsigned long long)r->cyc, (unsigned long long)r->pc,
                (unsigned long long)r->nr,
                (unsigned long long)r->x0, (unsigned long long)r->x1,
                (unsigned long long)r->x2, (unsigned long long)r->x3,
                (unsigned long long)r->tid);
        fprint_san_n(stderr, r->path, (int)strlen(r->path));
        fprintf(stderr, "' name='");
        fprint_san_n(stderr, r->name, (int)strlen(r->name));
        fprintf(stderr, "' msg='");
        fprint_san_n(stderr, r->msg, r->msglen);
        fprintf(stderr, "'\n");
    }
}
static void tp_cfg(void) {
    static int done;
    if (done) return;
    done = 1;
    const char *s = getenv("ARMEMU_TRACE_PROC");
    if (!s || !*s) return;
    /* 逗号分隔多子串：一次运行可同时跟踪 netd/statsd 等多个服务 */
    g_tp_nsub = 0;
    const char *p = s;
    while (*p && g_tp_nsub < ARMEMU_TP_MAXSUB) {
        const char *c = strchr(p, ',');
        size_t n = c ? (size_t)(c - p) : strlen(p);
        if (n >= sizeof g_tp_sub[0]) n = sizeof g_tp_sub[0] - 1;
        memcpy(g_tp_sub[g_tp_nsub], p, n);
        g_tp_sub[g_tp_nsub][n] = 0;
        if (n) g_tp_nsub++;
        if (!c) break;
        p = c + 1;
    }
    if (!g_tp_nsub) return;
    g_tp_on = 1;
    const char *m = getenv("ARMEMU_TRACE_MAX");
    if (m) { long v = atol(m); if (v > 0) g_tp_max = v; }
    const char *rc = getenv("ARMEMU_TRACE_RING");
    if (rc) { long v = atol(rc); if (v > 0) tr_cfg((uint32_t)v); }
    g_tp_dump_zero = getenv("ARMEMU_TRACE_DUMP_ZERO") != NULL;
    g_tp_live = getenv("ARMEMU_TRACE_LIVE") != NULL;
    fprintf(stderr, "[trace] proc='%s' nsub=%d max=%ld ring=%u live=%d\n",
            s, g_tp_nsub, g_tp_max, g_tr_n, g_tp_live);
}
static void tp_execve(emu64 *e) {
    if (!g_tp_on) return;
    unsigned nr0 = (unsigned)(e->x[8] & 0xffffffffu);
    if (nr0 != 221 && nr0 != 222) return;   /* 仅 execve/execveat，避免误匹配 */
    char path[160];
    path[0] = 0;
    if (e->x[0]) st_guest_str(e, e->x[0], path, sizeof path);
    int hit = 0;
    for (int i = 0; i < g_tp_nsub; i++)
        if (g_tp_sub[i][0] && strstr(path, g_tp_sub[i])) { hit = 1; break; }
    if (hit) {
        snprintf(g_tp_tag, sizeof g_tp_tag, "%s", path);
        g_tp_lines = 0;
        g_tp_last_cyc = e->cycles;
        g_tp_wait = 1;          /* 待 EL0 首指令处取真正的线程身份 */
        /* 不清环：多目标（netd/statsd）先后 exec 时保留各自退出前窗口。 */
        fprintf(stderr, "[trace-open] %s cyc=%llu pc=%llx sp=%llx\n",
                g_tp_tag, (unsigned long long)e->cycles,
                (unsigned long long)e->pc,
                (unsigned long long)e->sp[e->el & 3]);
    }
}
/* execve 命中后、EL0 首条指令处调用：此刻 TPIDR_EL0/SP 才属于新进程。 */
static void tp_post_exec(emu64 *e) {
    if (!g_tp_wait || (e->el & 3)) return;
    g_tp_wait = 0;
    g_tp_tid = e->tpidr_el0;
    g_tp_sp = e->sp[e->el & 3];
    fprintf(stderr, "[trace-start] %s tid=%llx sp=%llx pc=%llx\n",
            g_tp_tag, (unsigned long long)g_tp_tid,
            (unsigned long long)g_tp_sp, (unsigned long long)e->pc);
}
static void tp_emit(emu64 *e) {
    if (!g_tp_on || !g_tp_tag[0]) return;
    unsigned nr = (unsigned)(e->x[8] & 0xffffffffu);
    if (g_tr) tr_push(e);
    /* 致命信号（abort/SIGABRT、SIGSEGV、SIGILL）前导出该线程最后的 syscall，
     * 用于还原服务 abort/assert 前动作（波34：surfaceflinger SIGABRT）。 */
    if (g_tr && (nr == 131 || nr == 130)) {
        uint64_t sg = nr == 131 ? e->x[2] : e->x[1];
        if (sg == 4 || sg == 6 || sg == 11)
            tr_dump_tid(e->tpidr_el0, g_tp_tag, nr, sg);
    }
    if (nr == 93 || nr == 94) {                      /* exit / exit_group */
        if ((e->x[0] || g_tp_dump_zero) &&
            (e->cycles - g_tp_last_cyc) < g_tp_win)
            tr_dump_tid(e->tpidr_el0, g_tp_tag, nr, e->x[0]);
        fprintf(stderr,
                "[trace-exit] %s cyc=%llu nr=%u status=%llx tid=%llx pc=%llx\n",
                g_tp_tag, (unsigned long long)e->cycles, nr,
                (unsigned long long)e->x[0],
                (unsigned long long)e->tpidr_el0, (unsigned long long)e->pc);
        /* 不清 tag：同批其他被跟踪服务随后退出时仍按各自 tid 反查导出。 */
        return;
    }
    if (!g_tr) {
        if (g_tp_tid && e->tpidr_el0 != g_tp_tid) return;
        if (g_tp_lines >= g_tp_max) return;
        g_tp_lines++;
        if (!g_tp_live) return;
        fprintf(stderr,
                "[trace] %s cyc=%llu pc=%llx nr=%u x0=%llx x1=%llx x2=%llx "
                "x3=%llx x4=%llx x5=%llx\n",
                g_tp_tag, (unsigned long long)e->cycles,
                (unsigned long long)e->pc, nr,
                (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                (unsigned long long)e->x[2], (unsigned long long)e->x[3],
                (unsigned long long)e->x[4], (unsigned long long)e->x[5]);
    }
}


/* ---------- 波33：致命信号 / 退出码全局日志 ----------
 * 服务死亡时 init 只打印 "received signal N"，无堆栈；本日志在 SVC 边界
 * 记录 tgkill/tkill 的 signo 与 exit_group 状态，用于把每个用户态进程
 * 的退出事件与串口 init 行对齐。默认关闭。 */
static int g_sig_log, g_exit_log;
static void sig_cfg(void) {
    static int done;
    if (done) return;
    done = 1;
    g_sig_log = getenv("ARMEMU_SIGNAL_LOG") != NULL;
    g_exit_log = getenv("ARMEMU_EXIT_LOG") != NULL;
    if (getenv("ARMEMU_EXIT_COMM")) g_exit_comm = 1;
    if (g_sig_log || g_exit_log || g_exit_comm)
        fprintf(stderr, "[sig] signal_log=%d exit_log=%d exit_comm=%d\n",
                g_sig_log, g_exit_log, g_exit_comm);
}
static void sig_emit(emu64 *e) {
    if (!g_sig_log && !g_exit_log && !g_exit_comm) return;
    unsigned nr = (unsigned)(e->x[8] & 0xffffffffu);
    uint64_t sig = 0;
    if (nr == 131) sig = e->x[2];              /* tgkill(tgid,pid,sig) */
    else if (nr == 130) sig = e->x[1];         /* tkill(tid,sig) */
    else if (nr == 129) sig = e->x[1];         /* kill(pid/pgid,sig) */
    /* 波38：退出现场归因（默认关，ARMEMU_EXIT_COMM=1）。 */
    if ((nr == 93 || nr == 94) ||
        (g_sig_log && (sig == 4 || sig == 6 || sig == 9 || sig == 11)))
        comm_scan(e, "exit", nr);
    if (g_sig_log && (sig == 4 || sig == 6 || sig == 9 || sig == 11)) {
        fprintf(stderr,
                "[sig] cyc=%llu pc=%llx nr=%u tgid/pid=%llx pid/tid=%llx "
                "sig=%llx\n",
                (unsigned long long)e->cycles, (unsigned long long)e->pc, nr,
                (unsigned long long)e->x[0], (unsigned long long)e->x[1],
                (unsigned long long)sig);
    }
    if (g_exit_log && (nr == 93 || nr == 94))
        fprintf(stderr,
                "[exit] cyc=%llu pc=%llx nr=%u status=%llx\n",
                (unsigned long long)e->cycles, (unsigned long long)e->pc, nr,
                (unsigned long long)e->x[0]);
}

static void st_log_svc(emu64 *e) {
    static long n = 0;
    if (n >= g_st.max || !st_window(e)) return;
    unsigned nr = (unsigned)(e->x[8] & 0xffffffffu);
    char path[160]; path[0] = 0;
    /* arm64 generic：openat=56（路径 x1）、execve=221（路径 x0）。 */
    if (nr == 56 && e->x[1]) st_guest_str(e, e->x[1], path, sizeof path);
    else if (nr == 221 && e->x[0]) st_guest_str(e, e->x[0], path, sizeof path);
    fprintf(stderr,
            "[svc %ld] cyc=%llu pc=%llx nr=%u x0=%llx x1=%llx x2=%llx "
            "x3=%llx x4=%llx x5=%llx%s%s\n",
            n, (unsigned long long)e->cycles,
            (unsigned long long)e->pc, nr,
            (unsigned long long)e->x[0], (unsigned long long)e->x[1],
            (unsigned long long)e->x[2], (unsigned long long)e->x[3],
            (unsigned long long)e->x[4], (unsigned long long)e->x[5],
            path[0] ? " path=" : "", path);
    n++;
}

/* 每条指令后调用（fetch 之后）：基址识别 + 子检查返回点 + 覆盖位图 */
static void st_probe_insn(emu64 *e, uint32_t insn, uint64_t pa) {
    if (!g_st.init) st_probe_init();
    if (!g_st.on) return;
    if (!g_st_base_valid && g_st_hint_valid) {
        g_st_base = g_st_base_hint;
        uint32_t pre = 0;
        uint64_t pa2 = st_translate(e, g_st_base + 0x126a34);
        if (pa2 && pa2 + 4 <= e->memsz)
            __builtin_memcpy(&pre, e->mem + pa2, 4);
        g_st_delta = (pre == 0x9402556f) ?
                     ((int64_t)0x1267b4 - (int64_t)0xab374) : 0;
        g_st_base_valid = 1;
        fprintf(stderr, "[selftest] base=%llx (hint) delta=%lld\n",
                (unsigned long long)g_st_base, (long long)g_st_delta);
    }
    /* 基址识别：BORINGSSL_self_test 入口前 16 字节签名 */
    if (!g_st_base_valid) {
        static const unsigned char sig[16] = {
            0xfd,0x7b,0xbf,0xa9,0xfd,0x03,0x00,0x91,0x0b,0x00,0x00,0x94,
            0x00,0x01,0x00,0x34
        };
        if (insn == 0xa9bf7bfdu) {
            static long cand = 0;
            if (cand < 8 && st_window(e) && pa + 16 <= e->memsz)
                fprintf(stderr, "[selftest] sig-candidate pc=%llx pa=%llx "
                                "b0..15=%02x%02x%02x%02x %02x%02x%02x%02x "
                                "%02x%02x%02x%02x %02x%02x%02x%02x\n",
                        (unsigned long long)e->pc, (unsigned long long)pa,
                        e->mem[pa+0], e->mem[pa+1], e->mem[pa+2], e->mem[pa+3],
                        e->mem[pa+4], e->mem[pa+5], e->mem[pa+6], e->mem[pa+7],
                        e->mem[pa+8], e->mem[pa+9], e->mem[pa+10], e->mem[pa+11],
                        e->mem[pa+12], e->mem[pa+13], e->mem[pa+14], e->mem[pa+15]);
            cand++;
        }
        if (insn == 0xa9bf7bfdu && pa + sizeof sig <= e->memsz &&
            memcmp(e->mem + pa, sig, sizeof sig) == 0) {
            /* 同一 16 字节体在 system 与 conscrypt APEX 两个 libcrypto 构建里
             * 相同，但装载偏移不同（system entry=0x126a38，APEX=0xab5f8）。
             * 用入口前一条 BL 的编码区分构建：两者 imm 不同。 */
            uint32_t pre = 0;
            if (pa >= 4) __builtin_memcpy(&pre, e->mem + pa - 4, 4);
            uint64_t entry = 0x126a38ull;
            if (pre == 0x9402556fu) {          /* conscrypt APEX 构建 */
                entry = 0xab5f8ull;
                /* sys = apex + 0x7B440，故 actual + delta = sys 等价偏移 */
                g_st_delta = (int64_t)0x1267b4 - (int64_t)0xab374;
            } else {
                g_st_delta = 0;
            }
            g_st_base = e->pc - entry;
            g_st_base_valid = 1;
            fprintf(stderr, "[selftest] base=%llx enter build=%s delta=%lld\n",
                    (unsigned long long)g_st_base,
                    g_st_delta ? "apex" : "system", (long long)g_st_delta);
        } else if (insn != 0xa9bf7bfdu) {
            return;
        }
    }
    uint64_t off = (uint64_t)((int64_t)(e->pc - g_st_base) + g_st_delta);
    /* 覆盖：自检代码区 + 整段 .text */
    if (off >= ST_COV_BASE && off < ST_COV_BASE + ST_COV_SIZE) {
        uint64_t slot = (off - ST_COV_BASE) >> 2;
        g_st_cov[slot >> 3] |= (uint8_t)(1u << (slot & 7));
    }
    if (off >= ST_COV2_BASE && off < ST_COV2_BASE + ST_COV2_SIZE) {
        uint64_t slot = (off - ST_COV2_BASE) >> 2;
        g_st_cov2[slot >> 3] |= (uint8_t)(1u << (slot & 7));
    }
    if (g_st_n >= g_st.max) return;
    /* KAT 比较器（0x1267b4）入口：x3 = 测试名（.rodata），解析后打印；
     * 其 ret（0x126800）处 w0=1 表示该 KAT 通过、0 失败。 */
    if (off == 0x1267b4 && e->x[3]) {
        char name[128]; name[0] = 0;
        st_guest_str(e, e->x[3], name, sizeof name);
        fprintf(stderr, "[selftest] kat begin %s\n", name);
        g_st_n++;
        return;
    }
    if (off == 0x126800) {
        fprintf(stderr, "[selftest] kat ret w0=%llu\n",
                (unsigned long long)e->x[0]);
        g_st_n++;
        return;
    }
    switch (off) {
    case 0x126a40: fprintf(stderr, "[selftest] call check1(AES/DRBG/HKDF/HMAC/SHA/TLS)\n"); g_st_n++; break;
    case 0x126a44: fprintf(stderr, "[selftest] ret  check1 w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0x126a48: fprintf(stderr, "[selftest] call check2(RSA)\n"); g_st_n++; break;
    case 0x126a4c: fprintf(stderr, "[selftest] ret  check2 w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0x126a50: fprintf(stderr, "[selftest] call check3(ECDSA)\n"); g_st_n++; break;
    case 0x126a54: fprintf(stderr, "[selftest] ret  check3 w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0x126a58: fprintf(stderr, "[selftest] call check4(FFDH)\n"); g_st_n++; break;
    case 0x126a5c: fprintf(stderr, "[selftest] ret  check4 w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0x126a64: fprintf(stderr, "[selftest] epilogue w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    /* RSA_sign（0x122b74）内部失败分支探针 */
    case 0x122bcc: fprintf(stderr, "[rsa] after 0x122a6c w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0x122c54: fprintf(stderr, "[rsa] after add_pkcs1_prefix w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0x122c84: fprintf(stderr, "[rsa] after meth+0x28 call w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0x122c94: fprintf(stderr, "[rsa] fallback -> 0x124ad4\n"); g_st_n++; break;
    case 0x122c98: fprintf(stderr, "[rsa] after 0x124ad4 w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    /* BN_mod_exp_mont（0xf6650）内部关键调用/失败点 */
    case 0xf6a70: fprintf(stderr, "[bn] mont0 w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0xf6aa0: fprintf(stderr, "[bn] mont1 w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0xf6ae0: fprintf(stderr, "[bn] mont2 w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0xf6b4c: fprintf(stderr, "[bn] mont3 w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0xf6f28: fprintf(stderr, "[bn] ucmp ret w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0xf6f70: fprintf(stderr, "[bn] fail path (w27=0)\n"); g_st_n++; break;
    case 0xf6f8c: fprintf(stderr, "[bn] from_mont w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0x1248f4: fprintf(stderr, "[rsa] mod_exp_mont ret w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0x124904: fprintf(stderr, "[rsa] free_1248f8 w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    case 0x124938: fprintf(stderr, "[rsa] bn2bin_padded ret w0=%llu\n", (unsigned long long)e->x[0]); g_st_n++; break;
    default: break;
    }
}

void st_probe_dump_coverage(void) {
    if (!g_st.init) st_probe_init();
    if (!g_st.on) return;
    if (!g_st_base_valid) {
        fprintf(stderr, "[selftest] coverage: base not found, no self-test run in window\n");
        return;
    }
    fprintf(stderr, "[selftest] base=%llx build=%s coverage slots:\n",
            (unsigned long long)g_st_base, g_st_delta ? "apex" : "system");
    /* off 是「系统构建等价偏移」；实际 PC = base + off - delta。 */
#define ST_EFF_PC(sysoff) ((g_st_base + (uint64_t)((int64_t)(sysoff) - g_st_delta)))
    int run = -1;
    for (uint64_t slot = 0; slot < ST_COV_SIZE / 4; slot++) {
        int hit = (g_st_cov[slot >> 3] >> (slot & 7)) & 1;
        uint64_t sysaddr = ST_COV_BASE + slot * 4;
        if (hit && run < 0) run = (int)slot;
        if (!hit && run >= 0) {
            fprintf(stderr, "[selftest]   cov %#llx-%#llx\n",
                    (unsigned long long)ST_EFF_PC(ST_COV_BASE + (uint64_t)run * 4),
                    (unsigned long long)ST_EFF_PC(sysaddr - 4));
            run = -1;
            if (g_st_n++ > 4096) break;
        }
    }
    if (run >= 0)
        fprintf(stderr, "[selftest]   cov %#llx-%#llx\n",
                (unsigned long long)ST_EFF_PC(ST_COV_BASE + (uint64_t)run * 4),
                (unsigned long long)ST_EFF_PC(ST_COV_BASE + ST_COV_SIZE - 4));
#undef ST_EFF_PC
    /* 整段 .text 覆盖（定位 RSA_sign 内部路径） */
    fprintf(stderr, "[selftest] text coverage slots:\n");
#define ST_EFF_PC2(sysoff) ((g_st_base + (uint64_t)((int64_t)(sysoff) - g_st_delta)))
    run = -1;
    long printed = 0;
    for (uint64_t slot = 0; slot < ST_COV2_SIZE / 4; slot++) {
        int hit = (g_st_cov2[slot >> 3] >> (slot & 7)) & 1;
        uint64_t sysaddr = ST_COV2_BASE + slot * 4;
        if (hit && run < 0) run = (int)slot;
        if (!hit && run >= 0) {
            fprintf(stderr, "[selftest]   tcov %#llx-%#llx\n",
                    (unsigned long long)ST_EFF_PC2(ST_COV2_BASE + (uint64_t)run * 4),
                    (unsigned long long)ST_EFF_PC2(sysaddr - 4));
            run = -1;
            if (++printed > 8192) break;
        }
    }
    if (run >= 0)
        fprintf(stderr, "[selftest]   tcov %#llx-%#llx\n",
                (unsigned long long)ST_EFF_PC2(ST_COV2_BASE + (uint64_t)run * 4),
                (unsigned long long)ST_EFF_PC2(ST_COV2_BASE + ST_COV2_SIZE - 4));
#undef ST_EFF_PC2
}

static int step(emu64 *e) {
    /* r50 D13：每条指令默认非 unprivileged；LDTR/STTR 解码时置位，
     * mem_read/mem_write 据此选择 EL0 翻译域与 AP 权限。 */
    e->unpriv_access = 0;
    base_step(e);        /* 波33：execve 后首条 EL0 指令 → ELF 基址 */
    tp_post_exec(e);     /* 波34：命中 execve 后取新进程 TPIDR_EL0/SP 身份 */
    int diag = armemu_diag_on();   /* 每条指令只取一次开关（env 已缓存） */
    /* r41 限容探针：setup_arg_pages 的 stack_shift 计算点（
     * 0xffff8000083b25b0: x1 = x20(stack_top对齐) - x26(vma->vm_end)），
     * 快照三方定位谁先坏。 */
    if (diag && e->pc == 0xffff8000083b25b0ull) {
        static int n_sap = 0;
        if (n_sap < 8)
            fprintf(stderr, "[sap-shift %d] x20(top)=%llx x26(vm_end)=%llx "
                            "p_old=%llx\n", n_sap,
                    (unsigned long long)e->x[20],
                    (unsigned long long)e->x[26],
                    (unsigned long long)e->x[0]);
        n_sap++;
    }
    /* r41 限容探针：load_elf_binary 里 bprm->p 最终计算点（arch_align_stack
     * 形态：x24=(x24-x1-w0*8)&~0xF，0xffff800008438854  and 后的 str），
     * 快照参与运算的寄存器，定位谁先坏。 */
    if (diag && e->pc == 0xffff800008438850ull) {
        static int n_bprmp = 0;
        if (n_bprmp < 4)
            fprintf(stderr, "[bprm-p %d] x24=%llx x1=%llx w0=%x x25=%llx\n",
                    n_bprmp, (unsigned long long)e->x[24],
                    (unsigned long long)e->x[1],
                    (unsigned)(e->x[0] & 0xffffffff),
                    (unsigned long long)e->x[25]);
        n_bprmp++;
    }
    /* 波5 JIT-01：MMU 关闭（绝大多数基准/boot 早段）时内联恒等翻译，
     * 省掉 mmu_boot_translate 调用与逐字节取指循环。语义与
     * mmu_boot_translate 的非 MMU 分支逐条一致（内核线性映射回落规则）。 */
    uint64_t pa;
    if (__builtin_expect(!(e->sctlr_el1 & 1), 1)) {
        pa = e->pc;
        if (pa >= 0xFFFF800000000000ull) {   /* 内核高半区才需要翻译回落 */
            if (pa >= 0xFFFF800008000000ull && pa < 0xFFFF800008000000ull + e->memsz)
                pa = pa - 0xFFFF800008000000ull + 0x40000000ull;
            else
                pa &= 0x7FFFFFFFull;
        }
    } else {
        struct mmu_walk_info fwi;
#ifdef ARMEMU_MMU_STATS
        e->n_fetch_walk++;
#endif
        if (mmu_walk_cached(e, e->pc, &fwi) == 0) {
            pa = fwi.pa;
        } else if ((e->el & 3) == 0) {
            /* r26：EL0 用户 VA 翻译失败 → 注入同步异常（不得 legacy 回落） */
            take_sync_abort(e, e->pc, 0, 0x20, 0x5);   /* 指令中止 */
            return -1;   /* emu64_run 见 exc_injected 从异常向量续跑 */
        } else {
            pa = mmu_legacy_translate(e, e->pc);
        }
    }
    if (pa + 4 > e->memsz) {
        e->last_err = ARMEMU_ERR_FETCH_FAULT;
        return -1;
    }
    uint32_t insn;
    __builtin_memcpy(&insn, e->mem + pa, 4);
    e->cur_insn = insn;   /* L4A-02：非法指令注入时作为 ESR.ISS */
    if (__builtin_expect(g_st_active, 0))
        st_probe_insn(e, insn, pa);
    uint64_t next = e->pc + 4;
    int is64 = (insn >> 31) & 1;
    uint64_t mask = is64 ? ~0ull : 0xFFFFFFFFull;
    /* 波7a：标量 FP / 关键 NEON / CSEL 由共享语义层接管；返回 -2 才走原分派。
     * helper 成功写 e->pc=next；失败保持现场（last_err 已置），与既有
     * 解释器「返回 -1」约定一致。 */
    if (wave7a_claimed(insn)) {
        int wr = wave7a_exec(e, insn, next);
        if (wr != -2)
            return (wr == 0 || wr == 2) ? 0 : -1;
    }
    /* ---- 线程化分派（波5 JIT-01）----
     * 类号与下方有序 if 链严格一一对应：未命中缓存时按原顺序 fallthrough，
     * 命中时直接跳到对应分支标签，跳过线性比较。缓存只以 insn 为键
     * （分派是 insn 的纯函数），故 SMC/自修改代码天然失效，无需额外同步。 */
    static const void *const disp_labels[] = {
        &&DISP_0,
        &&DISP_1,
        &&DISP_2,
        &&DISP_3,
        &&DISP_4,
        &&DISP_5,
        &&DISP_6,
        &&DISP_7,
        &&DISP_8,
        &&DISP_9,
        &&DISP_10,
        &&DISP_11,
        &&DISP_12,
        &&DISP_13,
        &&DISP_14,
        &&DISP_15,
        &&DISP_16,
        &&DISP_17,
        &&DISP_18,
        &&DISP_19,
        &&DISP_20,
        &&DISP_21,
        &&DISP_22,
        &&DISP_23,
        &&DISP_24,
        &&DISP_25,
        &&DISP_26,
        &&DISP_27,
        &&DISP_28,
        &&DISP_29,
        &&DISP_30,
        &&DISP_31,
        &&DISP_32,
        &&DISP_33,
        &&DISP_34,
        &&DISP_35,
        &&DISP_36,
        &&DISP_37,
        &&DISP_38,
        &&DISP_39,
        &&DISP_40,
        &&DISP_41,
        &&DISP_42,
        &&DISP_43,
        &&DISP_44,
        &&DISP_45,
        &&DISP_46,
        &&DISP_47,
        &&DISP_48,
        &&DISP_49,
        &&DISP_50,
        &&DISP_51,
        &&DISP_52,
        &&DISP_53,
        &&DISP_54,
        &&DISP_55,
        &&DISP_56,
        &&DISP_57,
        &&DISP_58,
        &&DISP_59,
        &&DISP_60,
        &&DISP_61,
        &&DISP_62,
        &&DISP_63,
        &&DISP_64,
        &&DISP_65,
        &&DISP_66,
        &&DISP_67,
        &&DISP_68,
        &&DISP_69
    };
    int cls = dc_get(insn);
    if (cls >= 0) goto *disp_labels[cls];

    /* --- NOP --- */
    DISP_0: dc_put(insn, 0);
    if (insn == 0xD503201Fu) { e->pc = next; return 0; }

    /* --- 屏障与 hint（DSB/DMB/ISB/CSDB/WFI/WFE…）：顺序解释器下均为 nop 语义。
     *    clang 实测编码：dmb sy=0xD5033FBF、dsb sy=0xD5033F9F、isb=0xD5033FDF、
     *    csdb=0xD503229F、wfi=0xD503207F —— 屏障区 bits[31:12]=0xD5033，hint 区=0xD5032 --- */
    DISP_1: dc_put(insn, 1);
    if ((insn & 0xFFFFF000u) == 0xD5033000u || (insn & 0xFFFFF000u) == 0xD5032000u) {
        e->pc = next; return 0;
    }

    /* --- SVC --- */
    DISP_2: dc_put(insn, 2);
    if ((insn & 0xFFE0001Fu) == 0xD4000001u) {
        /* r32：EL0 SVC = guest Linux 系统调用，必须向量化到 EL1——旧实现把
         * 全部 SVC 吞进 semihost（x0 不匹配任何 op 时仅前进 pc），EL0 syscall
         * 成 no-op：init 的 dup3/write/pause 原样返回、write 永远到不了 tty
         * 层（diag_r32a/b 实测：窗口内 EL1 指令流 0 条）。
         * 向量 = VBAR_EL1+0x400（来自低 EL 的同步异常），ESR_EL1 =
         * EC=0x15(SVC64) | IL=1 | ISS=imm16，ELR = SVC+4，入口屏蔽 D/A/I/F。 */
        if ((e->el & 3) == 0) {
            st_svc_record(e);
            tp_execve(e);
            tp_emit(e);
            sig_emit(e);
            if (__builtin_expect(g_st_svc_active, 0)) st_log_svc(e);
            mm_cfg();               /* 波48：mmap 族取证，默认关闭 */
            mm_entry(e);
            /* 波31：记录最近一次 app_process* execve（zygote 主进程启动点）。 */
            {
                unsigned nr0 = (unsigned)(e->x[8] & 0xffffffffu);
                if (nr0 == 221 && e->x[0]) {
                    char ap[160]; ap[0] = 0;
                    st_guest_str(e, e->x[0], ap, sizeof ap);
                    if (strstr(ap, "app_process"))
                        g_last_app_proc_cyc = e->cycles;
                    ur_exec_watch(ap);
                    base_exec(ap);
                }
            }
            /* 波31：退出现场。exit/exit_group 是进程终止点；tgkill 带致命
             * 信号（SIGILL/SIGABRT/SIGKILL/SIGSEGV=4/6/9/11）通常紧跟
             * abort/崩溃路径。仅在 app_process 窗口内 dump，避免早期 boot
             * 的 exec 服务噪声耗尽配额。 */
            if (st_in_zygote_window(e)) {
                unsigned nr = (unsigned)(e->x[8] & 0xffffffffu);
                if (nr == 93 || nr == 94)
                    st_exit_ring_dump(e, "exit", nr);
                else if ((nr == 131 && (e->x[2] == 4 || e->x[2] == 6 ||
                                        e->x[2] == 9 || e->x[2] == 11)) ||
                         (nr == 130 && (e->x[1] == 4 || e->x[1] == 6 ||
                                        e->x[1] == 9 || e->x[1] == 11)) ||
                         (nr == 129 && (e->x[1] == 4 || e->x[1] == 6 ||
                                        e->x[1] == 9 || e->x[1] == 11)))
                    st_exit_ring_dump(e, "signal", nr);
            }
            /* 波28：32 位自检服务 exit_group(127)→0（继续向量化，返回 2）
             * + 精确匹配的失败重启请求伪装（见两个 st_try_* 与 §25）。 */
            int sr = st_try_service_ok(e);
            if (sr == 1) return 0;
            if (sr == 2) goto vector_svc;        /* x0 已改写，走正常向量 */
            if (st_try_suppress_reboot(e, next)) return 0;
            vector_svc:
            /* L4A-02：统一走 take_sync_exception（EC=0x15, IL=1, ISS=imm16,
             * ELR=SVC+4）；目标 EL1、向量 VBAR_EL1+0x400。 */
            take_sync_exception(e, 0x15, (insn >> 5) & 0xFFFF, next, 1);
            return 0;
        }
        /* r45：EL1 SVC semihost 契约白名单——r44 CLI boot 出现 rc=0 提前停机，
         * 疑内核 EL1 路径某 SVC（imm16!=0）实参 x0 恰为 0x18 误触 SYS_EXIT。
         * 契约（tools/init.S）固定 svc #0，故仅 imm16==0 且 x0 ∈ 已实现 op
         * 集合 {WRITEC,WRITE0,SYS_EXIT} 才进 semihost；其余 SVC 原地前进
         * （与旧 default 一致），不再无差别吞掉。 */
        if (((insn >> 5) & 0xFFFF) == 0) {
            uint32_t op = (uint32_t)e->x[0];
            if (op == 0x03 || op == 0x04 || op == 0x18)
                semihost(e);
        }
        if (e->pc == 0) return 0; /* SYS_EXIT 已把 pc 置 0 表示停机 */
        e->pc = next; return 0;
    }

    /* --- HVC（hyp-stub 契约）：本机 EL2 固件由模拟器自身充当，
     *     finalise_el2/HVC_FINALISE 等调用即返回（等价 stub ERET） --- */
    DISP_3: dc_put(insn, 3);
    if ((insn & 0xFFE0001Fu) == 0xD4000002u) {
        e->pc = next; return 0;
    }

    /* --- BRK（r16：BUG/WARN 分流）--- arm64 内核 BUG/WARN 均编译为
     *     brk #0x800，语义由 __bug_table 表项 flags 区分：
     *     WARN 打印后继续执行；BUG 致命停机；查无表项保持旧行为（致命） */
    DISP_4: dc_put(insn, 4);
    if ((insn & 0xFFE0001Fu) == 0xD4200000u) {
        uint32_t brk_imm = (insn >> 5) & 0xFFFF;
        if (brk_imm == 0x800) {
            uint16_t bflags = 0;
            if (bug_lookup(e, e->pc, &bflags) && (bflags & ARMEMU_BUGFLAG_WARNING)) {
                if (e->out_cb) {
                    char buf[96];
                    int n = snprintf(buf, sizeof buf,
                                     "[armemu] kernel WARN (bug_table flags=0x%x): brk #0x800 at pc=0x%llx, continuing\n",
                                     bflags, (unsigned long long)e->pc);
                    if (n > 0) e->out_cb(buf, e->out_user);
                }
                e->pc = next; return 0;
            }
            if (e->out_cb) {
                char buf[96];
                int n = snprintf(buf, sizeof buf,
                                 "[armemu] kernel BUG() at pc=0x%llx\n", (unsigned long long)e->pc);
                if (n > 0) e->out_cb(buf, e->out_user);
            }
        }
        e->last_err = ARMEMU_ERR_ILLEGAL_INSN;
        return -1;
    }

    /* --- MRS / MSR（系统寄存器，寄存器形式） --- */
    DISP_5: dc_put(insn, 5);
    if ((insn & 0xFFC00000u) == 0xD5000000u) {
        /* 立即数形式的 PSTATE 字段操作（DAIFSet/DAIFClr）：实测前缀 D503_4xxx */
        if ((insn >> 16) == 0xD503 && ((insn >> 12) & 0xF) == 4) {
            int op2 = (insn >> 5) & 7;
            uint32_t imm = (insn >> 8) & 0xF;
            if (op2 == 6)      e->daif = (uint64_t)((e->daif & 0xF) | imm);
            else if (op2 == 7) e->daif = (uint64_t)((e->daif & 0xF) & ~imm);
            else { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
            e->pc = next; return 0;
        }
        /* 波25：AT 地址翻译——必须真实更新 PAR_EL1（内核 spurious-fault
         * 判定依赖）；未识别的 AT 变体与 DC/IC/TLBI 仍走下方 nop 语义。 */
        if (at_stage1(e, insn)) {
            e->pc = next; return 0;
        }
        /* AT/DC/IC/TLBI 系统维护指令（op0=01, L=0）：模型无 MMU/Cache 副作用，nop 语义。
         * clang 实测：dc civac=0xD50B7E21、tlbi vmalle1=0xD508871F、at s1e1r=0xD5087802 */
        if (((insn >> 21) & 1) == 0 && ((insn >> 19) & 3) == 1) {
            /* 波6 SMC：IC/AT/DC/TLBI 维护指令使相关翻译块失效（CRn=7/8）。
             * DC ZVA 是纯内存清零、由写路径位图负责失效，这里不重复 flush。 */
            {
                uint32_t crn_maint = (insn >> 12) & 0xF;
                uint32_t crm = (insn >> 8) & 0xF, op2 = (insn >> 5) & 7, rt = insn & 31;
                int is_zva = (insn & 0xFFFFFFE0u) == 0xD50B7420u;
                if (crn_maint == 8) {
                    /* TLBI：只失效客户机 TLB 项，不改内存/页表。翻译缓存的快照
                     * 有效性由「写页表页」跟踪（ptbits），故此处无需失效。 */
                } else if (crn_maint == 7 && !is_zva) {
                    if (rt == 31 && op2 == 0 && (crm == 1 || crm == 5)) {
                        jit_flush_if_on(e);            /* IC IALLU/IALLUIS：全失效 */
                    } else if (crm == 5 && op2 == 1) {
                        /* IC IVAU：仅当 VA 命中已翻译代码页才失效该缓存 */
                        if (jit_code_va_hit(e, rd_r(e, rt)))
                            jit_flush_if_on(e);
                    }
                    /* DC/AT 的按 VA 数据/地址维护：不改变 RAM 或 PTE 内容，
                     * 对指令翻译缓存无副作用（代码修改必经 mem_write 位图）。 */
                }
            }
            /* DC ZVA（编码 0xD50B7420|Rt，内核 memset 零填充大路径实测）：
             * 按 VA 清零 dczid 声明的 cache 行（BS=4 → 2^(4+2)=64 字节）。r20 的
             * nop 语义使内核 kcalloc/memset 的清零静默失效，残留 SLUB freelist
             * 编码值成为 prepare_lsm 毒指针（diag-r21f 链实测）。 */
            if ((insn & 0xFFFFFFE0u) == 0xD50B7420u) {
                uint64_t zva = rd_r(e, insn & 31) & ~63ull;
                /* r36：逐 qword 走 mem_write（而非直写 e->mem）——
                 * r36 排障实测：直写绕过 mem_hook，busybox TLS 全局
                 * [0x5f84c0] 被静默清零无法溯源；走 mem_write 后
                 * 翻译失败可正确注入数据中止，hook 观测恢复。
                 * r37：首次失败（如 EL0 翻译失败注入中止切到 EL1）即停，
                 * 剩余 qword 不得继续清零（真实语义：异常注入即跳向量）。 */
                int zva_injected = 0;
                for (int i = 0; i < 64; i += 8) {
                    if (mem_write(e, zva + i, 8, 0) != 0) {
                        /* mem_write 返回 -2 表示已注入同步中止（pc=异常向量、
                         * el 抬到 1、exc_injected=1）。必须上抛给 emu64_run
                         * 走「异常向量续跑」，否则本函数末尾的 e->pc=next 会
                         * 吞掉异常：CPU 停在 EL1 却继续顺序执行用户代码。
                         * 波15 实测：init memset 跨入未映射页时 DC ZVA 注入
                         * abort 被吞，同指令在 EL1 重放、翻译失败落 legacy
                         * 回落 → PA=VA 越界 MEM_FAULT（err=3）。 */
                        if (e->exc_injected) zva_injected = 1;
                        break;
                    }
                }
                if (zva_injected) return -1;
            }
            e->pc = next; return 0;
        }
        int is_mrs = (insn >> 21) & 1;
        int rt = insn & 31;
        uint32_t pat = insn & 0xFFFFFFE0u;
        /* r50 ⑩：RNDR（S3_3_C2_C4_0=0xD5332800）/RNDRRS（…20）——每次读取
         * 返回新随机值（xorshift64），配合 id_pfr0 FEAT_RNG 位 + bootargs
         * random.trust_cpu=on 供内核 crng 初始化（模拟器无其他熵源，
         * getrandom 持续 -EAGAIN → glibc abort() → brk 实测链） */
        if (is_mrs && (pat == 0xD5332800u || pat == 0xD5332820u)) {
            uint64_t v = e->rndr_state;
            v ^= v << 13; v ^= v >> 7; v ^= v << 17;
            e->rndr_state = v;
            rd_w(e, rt, v);
            e->pc = next; return 0;
        }
        /* 波29：NZCV（S3_3_C4_C2_0）。libcrypto BN_mod_mul 的进位链用
         * `mrs x10, nzcv` 读回 ADCS/CMN 的标志（bn_mul_comba8 循环），
         * 未注册时落入下方“未注册 sysreg 读 0”分支：x10 恒 0 → 高位进位
         * 丢失 → RSA KAT 模幂结果错。MRS/MSR 都是伪寄存器，直接映射内部
         * nibble 与架构位 [31:28]。编码基准 clang --target=aarch64：
         * mrs x10,nzcv=0xD53B420A、msr nzcv,x10=0xD51B420A。 */
        if (pat == 0xD53B4200u) {                 /* MRS Xt, NZCV */
            rd_w(e, rt, (uint64_t)(e->nzcv & 0xF) << 28);
            e->pc = next; return 0;
        }
        if (pat == 0xD51B4200u) {                 /* MSR NZCV, Xt */
            e->nzcv = (rd_r(e, rt) >> 28) & 0xF;
            e->pc = next; return 0;
        }
        int found = sysreg_find(e, pat);
        if (found < 0) {
            /* r24 兜底：未注册系统寄存器不再停机——MRS 读 0（特性不存在），
             * MSR 写忽略。内核启动路径会探测大量 PMU/debug/勘误寄存器，
             * 逐轮补注册不可扩展；警告行经 UART 输出保持缺口可见。 */
            if (is_mrs) {
                printf("[armemu] mrs x/w%d, unregistered sysreg pat=0x%08x -> 0\n",
                       rt, pat);
                rd_w(e, rt, 0);
            } else {
                printf("[armemu] msr unregistered sysreg pat=0x%08x -> ignored\n", pat);
            }
            e->pc = next; return 0;
        }
        uint64_t *slot = e->sysregs[found].storage;
        /* TVAL 差值语义（r21）：CNTP/CNTV_TVAL 是 32 位有符号倒计时，
         * 读 = CVAL - 计数器当前值；写 = CVAL = 计数器当前值 + (int32)TVAL。
         * r20 的直存会把内核写入的倒计时当成绝对 CVAL 暴露（反之亦然），
         * 定时事件沿到期时间链污染下游数据结构（prepare_lsm 毒指针主线）。
         * clang 实测编码：cntp_tval=0xD53BE200/0xD51BE200、cntv_tval=0xD53BE300/0xD51BE300 */
        uint32_t tval_msr = e->sysregs[found].msr_pat;
        if (tval_msr == 0xD51BE200u || tval_msr == 0xD51BE300u) {
            uint64_t cnt = (tval_msr == 0xD51BE200u) ? e->cntpct_el0 : e->cntvct_el0;
            if (is_mrs) {
                rd_w(e, rt, (uint64_t)(int64_t)(int32_t)(uint32_t)(*slot - cnt));
            } else {
                *slot = cnt + (uint64_t)(int64_t)sext(rd_r(e, rt) & 0xFFFFFFFFu, 32);
            }
            e->pc = next; return 0;
        }
        if (is_mrs) {
            if (slot == NULL) rd_w(e, rt, (uint64_t)e->el << 2);  /* CurrentEL */
            else {
                uint64_t sv = *slot;
                /* 波14：CNTP/CNTV_CTL 的 bit2=ISTATUS 是只读状态位，由比较器
                 * （counter >= CVAL）动态置位；驱动 timer_handler 依赖它判定
                 * 本次中断是否需处理。旧实现直存写入值（永远为 0）→ 驱动每次
                 * 进 handler 都返回 IRQ_NONE、不重编 CVAL → 定时器风暴。 */
                if (slot == &e->cntp_ctl || slot == &e->cntv_ctl) {
                    uint64_t cval = (slot == &e->cntp_ctl) ? e->cntp_cval : e->cntv_cval;
                    sv &= ~4ull;
                    if (e->cycles >= cval) sv |= 4ull;
                }
                /* 波14：DAIF 在 PSTATE 的架构位置是 [9:6]（F/I/A/D），内部按
                 * 低 4 位存储。MRS/MSR 必须平移，否则内核 read_sysreg(daif)
                 * 的 I 位（0x80）恒 0：preempt_schedule_irq 的前置检查误判
                 * 「中断未屏蔽」→ 直接 brk #0x800 BUG。 */
                if (slot == &e->daif) sv = (sv & 0xF) << 6;
                rd_w(e, rt, sv);
            }
        } else {
            if (slot == NULL || e->sysregs[found].msr_pat == 0) {
                e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
            }
            uint64_t oldv = *slot;
            uint64_t nval = rd_r(e, rt);
            if (slot == &e->daif) nval = (nval >> 6) & 0xF;
            *slot = nval;
            /* 波7d：MMU/页表上下文变更 -> 翻译缓存整体失效（正确优先）。
             * TTBR/SCTLR/TCR 的写入若值未变则映射语义不变，无需失效；
             * CONTEXTIDR 只影响 ASID 匹配，本模型页表遍历不使用 ASID。 */
            /* 波36：只比较「真正影响翻译」的位。ARM64 Linux 把 ASID 放在
             * TTBR0/TTBR1 的 bits[63:48]，每次上下文切换都会写不同值；本模型
             * 遍历不使用 ASID，若不屏蔽会导致 TLB/JIT 每切换就全失效
             * （3.5e9 步实测 epoch 4000 万）。BADDR=bits[47:12]。 */
            int map_chg;
            if (slot == &e->ttbr0_el1 || slot == &e->ttbr1_el1)
                map_chg = ((oldv ^ *slot) & 0x0000FFFFFFFFF000ull) != 0;
            else
                map_chg = (oldv != *slot);
            if (map_chg &&
                (slot == &e->ttbr0_el1 || slot == &e->ttbr1_el1 ||
                 slot == &e->sctlr_el1 || slot == &e->tcr_el1)) {
                jit_flush_if_on(e);
                tlb_flush(e);      /* 波36：映射上下文切换，翻译缓存失效 */
            }
            /* r41 限容探针：盯全部 msr sp_el0 写入者与值（内核约定 EL1 期
             * SP_EL0=current 暂存、ERET 前 msr sp_el0,regs->sp 恢复）。
             * 环形留最近 4 次写入（pc,val），ERET 回 EL0 时回放。 */
            if (armemu_diag_on() && e->sysregs[found].msr_pat == 0xD5184100u) {
                static int n_sp0w = 0;
                uint64_t v = *slot;
                if (n_sp0w < 64)
                    fprintf(stderr, "[sp0-w %d] pc=%llx el=%d val=%llx\n",
                            n_sp0w, (unsigned long long)e->pc, e->el & 3,
                            (unsigned long long)v);
                n_sp0w++;
                r41_pc[r41_n & 3] = e->pc; r41_val[r41_n & 3] = v; r41_n++;
            }
            /* CSSELR_EL1 写入切换 CCSIDR 视图：按 level 给出自洽的 cache 几何 */
            if (e->sysregs[found].msr_pat == 0xD51A0000u) {
                static const uint64_t ccsidr_tab[8] = {
                    0x7E01Aull,  /* L1D：64B line，4 路，64 组（32KB） */
                    0x7FE12ull,  /* L1I：64B line，3 路，256 组（48KB） */
                    0x3FE7Aull,  /* L2 统一：64B line，16 路，512 组（512KB） */
                    0, 0, 0, 0, 0,
                };
                e->ccsidr_el1 = ccsidr_tab[(e->csselr_el1 >> 1) & 7];
            }
        }
        e->pc = next; return 0;
    }

    /* --- ERET：从当前 EL 的 SPSR/ELR 恢复 --- */
    DISP_6: dc_put(insn, 6);
    if (insn == 0xD69F03E0u) {
        e->excl_valid = 0;          /* 波32：ERET 清除独占监视器 */
        uint64_t s = e->spsr_el[e->el & 3];
        uint8_t m = (uint8_t)(s & 0xF);
        uint64_t target = e->elr_el[e->el & 3]; /* 先取当前 EL 的 ELR，再降级 */
        e->nzcv = (uint32_t)((s >> 28) & 0xF);
        e->daif = (uint64_t)((s >> 6) & 0xF);
        /* SPSR.M[3:2] 编码异常级：0b00=EL0（用户态，r26 起允许）、0b01=EL1、0b10=EL2 */
        uint8_t el_new = (uint8_t)((m >> 2) & 3);
        /* r41 限容探针：ERET 回 EL0 时回放最近 4 次 msr sp_el0 写入 +
         * 当前 sp[0]，并记录每次回 EL0 的 sp[0] 变化序列（首 8 次全打，
         * 之后仅值变化时打，总 cap 32）。 */
        if (armemu_diag_on() && el_new == 0) {
            static int n_er0 = 0;
            static uint64_t last_sp0 = 0;
            static int n_printed = 0;
            int show = (n_er0 < 8) || (e->sp[0] != last_sp0 && n_printed < 32);
            if (show && n_printed < 32) {
                n_printed++;
                fprintf(stderr, "[ERET-EL0 %d] elr=%llx sp0=%llx last4:",
                        n_er0, (unsigned long long)target,
                        (unsigned long long)e->sp[0]);
                for (int i = (r41_n > 4 ? r41_n - 4 : 0); i < r41_n; i++)
                    fprintf(stderr, " [%llx=%llx]",
                            (unsigned long long)r41_pc[i & 3],
                            (unsigned long long)r41_val[i & 3]);
                fprintf(stderr, "\n");
            }
            last_sp0 = e->sp[0];
            n_er0++;
        }
        if (el_new == 0) mm_ret(e);   /* 波48：回放 mmap 族 syscall 返回值 */
        e->el = el_new;
        e->pc = target;
        return 0;
    }

    /* --- BLR（寄存器跳转并链接；BR/RET 见下） --- */
    DISP_7: dc_put(insn, 7);
    if ((insn & 0xFFFFFC00u) == 0xD63F0000u) {
        uint64_t target = rd_r(e, (insn >> 5) & 31);
        e->x[30] = next;
        e->pc = target;
        return 0;
    }
    /* --- BR / RET --- */
    DISP_8: dc_put(insn, 8);
    if ((insn & 0xFFFFFC00u) == 0xD61F0000u) { e->pc = rd_r(e, (insn >> 5) & 31); return 0; }
    DISP_9: dc_put(insn, 9);
    if ((insn & 0xFFFFFC00u) == 0xD65F0000u) { e->pc = rd_r(e, (insn >> 5) & 31); return 0; }

    /* --- B / BL（B=000101imm26，BL=100101imm26：区分位是 bit31） --- */
    DISP_10: dc_put(insn, 10);
    if ((insn & 0x7C000000u) == 0x14000000u) {
        int bl = (insn >> 31) & 1;
        int64_t off = sext(fld(insn, 25, 0), 26) * 4;
        if (bl) e->x[30] = next;
        e->pc = (uint64_t)((int64_t)e->pc + off);
        return 0;
    }

    /* --- B.cond --- */
    DISP_11: dc_put(insn, 11);
    if ((insn & 0xFF000010u) == 0x54000000u) {
        uint32_t cond = insn & 0xF;
        int64_t off = sext(fld(insn, 23, 5), 19) * 4;
        e->pc = cond_ok(e->nzcv, cond) ? (uint64_t)((int64_t)e->pc + off) : next;
        return 0;
    }

    /* --- CBZ / CBNZ --- */
    {
        uint32_t key = (insn >> 24) & 0xFF;
        if (key == 0x34 || key == 0x35 || key == 0xB4 || key == 0xB5) {
            int sf = (key >> 7) & 1;
            int ne = key & 1;
            uint64_t v = sf ? rd_r(e, insn & 31) : (rd_r(e, insn & 31) & 0xFFFFFFFFu);
            int64_t off = sext(fld(insn, 23, 5), 19) * 4;
            int take = ne ? (v != 0) : (v == 0);
            e->pc = take ? (uint64_t)((int64_t)e->pc + off) : next;
            return 0;
        }
    }

    /* --- LDR (literal)：PC 相对加载（clang 实测 ldr w8,[pc+off]=0x580000C8 族） --- */
    DISP_12: dc_put(insn, 12);
    if ((insn & 0x3F000000u) == 0x18000000u) {
        int64_t off = sext(fld(insn, 23, 5), 19) * 4;
        uint32_t rt = insn & 31;
        int is64 = (insn >> 30) & 1;
        uint64_t v = 0;
        int bytes = is64 ? 8 : 4;
        if (mem_read(e, (uint64_t)((int64_t)e->pc + off), bytes, &v) != 0) return -1;
        if (!is64) v &= 0xFFFFFFFFu;
        rd_w(e, rt, v);
        e->pc = next; return 0;
    }

    /* --- LDR (literal) SIMD&FP：PC 相对加载 S/D/Q ---
     * clang 编码基准：ldr s8,[pc+16]=0x1C000088、d8=0x5C000088、
     * q8=0x9C000088。位段 bits29:24=011100 固定，size=bits31:30
     * （0=S 4B / 1=D 8B / 2=Q 16B；3 未分配），imm19=bits23:5 ×4。
     * 现场（波37）：zygote 执行 `ldr s8,[pc+0x11c]`=0x1C0008E8 落 EL0
     * undef → SIGILL（build/w37/long-j0-w37e.err:376）。 */
    if ((insn & 0x3F000000u) == 0x1C000000u && ((insn >> 30) & 3) != 3) {
        int sz = (insn >> 30) & 3;
        int bytes = sz == 0 ? 4 : sz == 1 ? 8 : 16;
        uint32_t rt = insn & 31;
        int64_t off = sext(fld(insn, 23, 5), 19) * 4;
        memset(e->fregs[rt], 0, 16);
        int ok = 1;
        for (int o = 0; o < bytes && ok; o += 8) {
            int chunk = bytes - o < 8 ? bytes - o : 8;
            uint64_t v;
            ok = mem_read(e, (uint64_t)((int64_t)e->pc + off + o), chunk, &v) == 0;
            if (ok) memcpy(e->fregs[rt] + o, &v, chunk);
        }
        if (!ok) return -1;
        e->pc = next; return 0;
    }

    /* --- TBZ / TBNZ（位测试分支，clang 实测 tbnz w0,#0x1f=0x37F80580 族） --- */
    {
        uint32_t key = (insn >> 24) & 0x7F;    /* 排除 bit23（属于 bit40 字段） */
        if (key == 0x36 || key == 0x37 || key == 0x3E || key == 0x3F) {
            int nz = key & 1;                          /* 0=TBZ 1=TBNZ */
            uint64_t bit = ((insn >> 31) << 5) | fld(insn, 23, 19);
            uint64_t v = rd_r(e, insn & 31);
            int64_t off = sext(fld(insn, 18, 5), 14) * 4;
            int take = nz ? (v >> bit) & 1 : !((v >> bit) & 1);
            e->pc = take ? (uint64_t)((int64_t)e->pc + off) : next;
            return 0;
        }
    }

    /* --- MOVZ / MOVK / MOVN --- */
    DISP_13: dc_put(insn, 13);
    if (((insn >> 23) & 0x3F) == 0x25) {
        int opc = (insn >> 29) & 3;
        int hw = (insn >> 21) & 3;
        uint32_t imm = fld(insn, 20, 5);
        int rd = insn & 31;
        uint64_t v = (uint64_t)imm << (16 * hw);
        if (!is64) v &= 0xFFFFFFFFu;
        if (opc == 2) {          /* MOVZ */
            rd_w(e, rd, v);
        } else if (opc == 3) {   /* MOVK */
            uint64_t cur = rd_r(e, rd) & ~(0xFFFFull << (16 * hw)) & mask;
            rd_w(e, rd, cur | v);
        } else if (opc == 0) {   /* MOVN */
            v = ~v & mask;
            rd_w(e, rd, v);
        } else { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        e->pc = next; return 0;
    }

    /* --- ADD / SUB（立即数与寄存器移位） --- */
    DISP_14: dc_put(insn, 14);
    if (((insn >> 24) & 0x1F) == 0x0B) {
        int op = (insn >> 30) & 1, s = (insn >> 29) & 1;
        uint32_t rm = fld(insn, 20, 16), rn = fld(insn, 9, 5), rd = insn & 31;
        /* SP 语义按形式区分（ARM ARM，r19 实测闭环）：
         *  - 移位寄存器形式（bit21=0）：Rn=31/Rd=31 一律 XZR —— neg x26,x26
         *    = SUB x26,XZR,x26，若 Rn=31 误读 SP 则得 SP-0x1000 垃圾掩码，
         *    内核 memblock_find_in_range_node 候选地址恒非法 → 分配失败 panic（r19 实测）；
         *  - 扩展寄存器形式（bit21=1）：Rn=31 为 SP。曾用 rd_r(31)=0：内核
         *    aarch64_insn_read 的 add x0,sp,x2 得 0+4=VA4，ftrace_init_nop 校验
         *    读回 0 → -EINVAL → ftrace_bug（r18 实测）；
         *  - 立即数形式：Rn=31 为 SP（下一段分支）。
         * S=1（ADDS/SUBS/CMP/CMN）时 Rd=31 一律 XZR。 */
        int ext = (insn >> 21) & 1;
        /* 基址操作数语义按形式区分（ARMv8 ADD/SUB）：
         *  - 移位寄存器形式（bit21=0，含 neg/subs xzr,xRm）：Rn=31 读 XZR；
         *  - 扩展寄存器形式（bit21=1）：Rn=31 读 SP——与 S 位无关。S=1 只影响
         *    Rd=31 的解释（一律 XZR）和是否置标志，不影响基址取 SP。
         * 曾写作 (s||!ext)：把扩展形式 SUBS/CMP/CMN 的 Rn=31 也当 XZR，
         * 如 printf VLA 栈探测的 `cmp sp,x0` 得 0-x0，Z 永不为真 →
         * 探测循环每轮降 0x10000、直到撞上 RLIMIT_STACK → SIGSEGV（波8）。 */
        uint64_t a = (ext && rn == 31) ? base_r(e, rn) : rd_r(e, rn);
        if (!is64) a &= 0xFFFFFFFFull;   /* W 寄存器源零扩展：x 高位不得污染 32 位标志 */
        uint64_t b;
        if ((insn >> 21) & 1) {
            /* 扩展寄存器形式：add/sub x6,x5,w6,sxth#2 —— bit21=1，
             * bits15:13=option（00 UXTB…11 UXTX / 100 SXTB…111 SXTX），bits12:10=imm3。
             * 旧实现误当移位寄存器，把 option<<3|imm3 当移位量（vsprintf pointer()
             * 跳表 add x6,x5,w6,sxth#2 被算成 x5+(w6<<42)，br x6 野跳转）。 */
            uint32_t option = (insn >> 13) & 7, imm3 = fld(insn, 12, 10);
            b = rd_r(e, rm);
            switch (option) {
                case 0: b &= 0xFFull; break;                    /* UXTB */
                case 1: b &= 0xFFFFull; break;                  /* UXTH */
                case 2: case 6: b &= 0xFFFFFFFFull; break;      /* UXTW / SXTW(32位源) */
                case 3: case 7: break;                          /* UXTX / SXTX：64 位源 */
                default: break;                                 /* 其余不合法，按 64 位原值 */
            }
            switch (option) {                                   /* 符号扩展类 */
                case 4: b = (uint64_t)(int64_t)(int8_t)b; break;   /* SXTB */
                case 5: b = (uint64_t)(int64_t)(int16_t)b; break;  /* SXTH */
                case 6: b = (uint64_t)(int64_t)(int32_t)b; break;  /* SXTW */
                default: break;
            }
            b <<= imm3;
            /* W 形的扩展源（尤其 UXTX/SXTX）虽为 64 位扩展值，但 ADDS/SUBS W
             * 的 C/V 由 32 位加法产生：操作数须截到低 32 位再算标志。旧实现
             * 用未截断的 64 位 b 求 bit32，`adds w20,w3,w2,sxtx#1` 等 Imm3>0
             * 场景 C/V 与 Unicorn 分歧（波40 tools/w_signed_diff.py 实测）。 */
            if (!is64) b &= 0xFFFFFFFFull;
        } else {
            b = do_shift(rd_r(e, rm), (insn >> 22) & 3, fld(insn, 15, 10), is64);
        }
        uint64_t res; int carry = 0, ovf = 0;
        if (op == 0) { /* ADD：进位须按操作数宽度判定（32 位溢出到 bit32，
                     *   旧实现用未截断的 u64 res<a 判进位恒为 0——ACK 内核
                     *   skip_atoi 的 cmn w11,#0xb 依赖该 C 位，曾致 early BUG） */
            unsigned __int128 fsum = (unsigned __int128)a + b;
            res = (uint64_t)fsum & mask;
            carry = (int)((fsum >> (is64 ? 64 : 32)) & 1);
            ovf = ((((a ^ ~b) & (a ^ res)) >> (is64 ? 63 : 31)) & 1);
        } else {       /* SUB：C = NOT borrow（a>=b 则 1），结果按宽度回绕 */
            if (a >= b) { res = a - b; carry = 1; }
            else {
                unsigned __int128 base = (unsigned __int128)1 << (is64 ? 64 : 32);
                res = (uint64_t)(base + a - b) & mask;
                carry = 0;
            }
            ovf = ((((a ^ b) & (a ^ res)) >> (is64 ? 63 : 31)) & 1);
        }
        res &= mask;
        if (s) set_flags(e, res, carry, ovf, is64);
        if (s) rd_w(e, rd, res);   /* ADDS/SUBS：Rd=31 → XZR */
        else if (ext) base_w(e, rd, res); /* 扩展形式 ADD/SUB：Rd=31 → SP */
        else   rd_w(e, rd, res);   /* 移位寄存器形式：Rd=31 → XZR（丢弃） */
        e->pc = next; return 0;
    }
    DISP_15: dc_put(insn, 15);
    if (((insn >> 23) & 0x3F) == 0x22) { /* ADD/SUB 立即数 */
        int op = (insn >> 30) & 1, s = (insn >> 29) & 1;
        uint32_t rn = fld(insn, 9, 5), rd = insn & 31;
        uint64_t a = base_r(e, rn);
        if (!is64) a &= 0xFFFFFFFFull;   /* W 寄存器源零扩展，同上 */
        uint64_t res; int carry = 0, ovf = 0;
        {
            /* 立即数类（bits28:23=100010）中 bit21 只是 imm12 的数据位，不是形式判别位
             * （此前误把 bit21=1 当扩展寄存器形式，add x22,x22,#0x9fa 被算成
             *  x22+(x7<<2) 毒值——真正的扩展寄存器形式属于 0x0B 类，见上方分支）。
             * sh 是 bit22（bit23 属于固定模式 100010），置 1 时 imm12<<12（如 add x1,x0,#1,lsl#12） */
            int sh = (insn >> 22) & 1;
            uint64_t b = (uint64_t)fld(insn, 21, 10) << (sh ? 12 : 0);
            if (!is64) b &= 0xFFFFFFFFull;
            if (op == 0) {
                unsigned __int128 fsum = (unsigned __int128)a + b;
                res = (uint64_t)fsum & mask;
                carry = (int)((fsum >> (is64 ? 64 : 32)) & 1);
                ovf = ((((a ^ ~b) & (a ^ res)) >> (is64 ? 63 : 31)) & 1);
            } else {
                if (a >= b) { res = a - b; carry = 1; }
                else {
                    unsigned __int128 base = (unsigned __int128)1 << (is64 ? 64 : 32);
                    res = (uint64_t)(base + a - b) & mask;
                    carry = 0;
                }
                ovf = ((((a ^ b) & (a ^ res)) >> (is64 ? 63 : 31)) & 1);
            }
        }
        res &= mask;
        /* ADD/SUB 立即数：Rn=31 为 SP；Rd=31 在 S=0 时为 SP、S=1（ADDS/SUBS/CMP）时为 XZR */
        if (s) set_flags(e, res, carry, ovf, is64);
        if (s) rd_w(e, rd, res);
        else   base_w(e, rd, res);
        e->pc = next; return 0;
    }

    /* --- MUL/SMULH/UMULH（3 源类，内核 put_dec 大数除法用 umulh，编码=vmlinux 实测 0x9BCB7D2A） --- */
    DISP_16: dc_put(insn, 16);
    if ((insn & 0xFFE0FC00u) == 0x9BC07C00u ||  /* UMULH（64 位） */
        (insn & 0xFFE0FC00u) == 0x9B407C00u ||  /* SMULH（64 位有符号） */
        (insn & 0x7FE0FC00u) == 0x1B007C00u) {  /* MUL（MADD Ra=XZR，sf 双态） */
        uint32_t rm = fld(insn, 20, 16), rn = fld(insn, 9, 5), rd = insn & 31;
        uint64_t a = rd_r(e, rn), b = rd_r(e, rm), res;
        if ((insn & 0xFFE0FC00u) == 0x9BC07C00u) {          /* UMULH */
            res = (uint64_t)(((unsigned __int128)a * b) >> 64);
        } else if ((insn & 0xFFE0FC00u) == 0x9B407C00u) {   /* SMULH */
            res = (uint64_t)(((__int128)(int64_t)a * (int64_t)b) >> 64);
        } else {                                            /* MUL：低半积 */
            if (is64) res = a * b;
            else      res = (uint32_t)(a * b);
        }
        rd_w(e, rd, res);
        e->pc = next; return 0;
    }

    /* --- ADC/SBC（进位链，寄存器形式）：mpihelp_addmul_1 实测 adc x0,x4,x3
     *    （0x9A030080）；编码 sf|opc(2)|11010000|00000|Rn|Rd，opc 0/1=ADC(S) 2/3=SBC(S) --- */
    DISP_17: dc_put(insn, 17);
    if (((insn >> 21) & 0xFF) == 0xD0) {
        int opc = (insn >> 29) & 3;
        uint32_t rm = fld(insn, 20, 16), rn = fld(insn, 9, 5), rd = insn & 31;
        uint64_t a = rd_r(e, rn), b = rd_r(e, rm), res;
        int cin = (e->nzcv >> 1) & 1, carry, ovf;
        if (!is64) a &= 0xFFFFFFFFu, b &= 0xFFFFFFFFu;
        if (opc < 2) {                              /* ADC(S)：带进位加 */
            /* 进位须按操作数宽度取位：32 位形式要用 33 位和，旧写法
             * (res<a)||(cin&&res==a) 在 a+b 越过 2^32（如 0xFFFFFFFF+1）
             * 时漏报 C——Unicorn 差分实测 adcs w 命中。 */
            unsigned __int128 s = (unsigned __int128)a + b + cin;
            res = (uint64_t)s & mask;
            carry = (int)((s >> (is64 ? 64 : 32)) & 1);
            ovf = ((((a ^ ~b) & (a ^ res)) >> (is64 ? 63 : 31)) & 1);
        } else {                                    /* SBC(S)：带借位减（借位=进位取反） */
            /* 波29：sub = b + (1-Cin) 可能达到 2^64（b=全 1、Cin=0），
             * 旧写法用 uint64 相加回绕为 0，丢失借位：C 误报 1。ECDSA
             * 自检 BN 减法链实测首分歧即 sbcs x5,x5,x7（x7=~0）。用
             * 128 位算 subtrahend 与比较，结果仍按操作数宽度回绕。 */
            unsigned __int128 sub128 = (unsigned __int128)b +
                                       (unsigned __int128)(cin ^ 1);
            res = (uint64_t)((unsigned __int128)a - sub128) & mask;
            carry = ((unsigned __int128)a >= sub128) ? 1 : 0;
            ovf = ((((a ^ b) & (a ^ res)) >> (is64 ? 63 : 31)) & 1);
        }
        res &= mask;
        if (opc & 1) set_flags(e, res, carry, ovf, is64);
        rd_w(e, rd, res);
        e->pc = next; return 0;
    }

    /* --- 逻辑运算（移位寄存器） --- */
    DISP_18: dc_put(insn, 18);
    if (((insn >> 24) & 0x1F) == 0x0A) {
        int opc = (insn >> 29) & 3;
        int shift = (insn >> 22) & 3;
        int invert = (insn >> 21) & 1;        /* N=1 → BIC/BICS */
        uint32_t rm = fld(insn, 20, 16), imm6 = fld(insn, 15, 10);
        uint32_t rn = fld(insn, 9, 5), rd = insn & 31;
        uint64_t b = do_shift(rd_r(e, rm), shift, imm6, is64);
        uint64_t a = rd_r(e, rn), res = 0;
        if (invert) b = ~b;
        switch (opc) {
            case 0: res = a & b; break;  /* AND / BIC */
            case 1: res = a | b; break;  /* ORR / ORN */
            case 2: res = a ^ b; break;  /* EOR / EON */
            case 3: res = a & b; break;  /* ANDS（置标志） */
        }
        res &= mask;
        if (opc == 3) set_flags(e, res, 0, 0, is64);
        rd_w(e, rd, res);
        e->pc = next; return 0;
    }

    /* --- 逻辑运算（立即数 bitmask：AND/ORR/EOR/ANDS，Rd=31 时为 TST） ---
     *    clang 实测：tst x1,#7 = 0xF240083F —— bits[28:24] = 10010 --- */
    DISP_19: dc_put(insn, 19);
    if (((insn >> 24) & 0x1F) == 0x12) {
        int opc = (insn >> 29) & 3;
        int nbit = (insn >> 22) & 1;
        uint32_t immr = fld(insn, 22, 16), imms = fld(insn, 15, 10);
        uint32_t rn = fld(insn, 9, 5), rd = insn & 31;
        /* ARM ARM DecodeBitMasks：len = N:~imms 的最高置位位置 */
        int len = -1;
        uint32_t inv_imms = (~imms) & 0x3F;
        for (int i = nbit ? 6 : 5; i >= 0; i--) {
            int bit = i == 6 ? nbit : (inv_imms >> i) & 1;
            if (bit) { len = i; break; }
        }
        if (len < 1) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        uint32_t levels = (1u << len) - 1;
        uint32_t s = imms & levels, r = immr & levels;
        if (s == levels) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        uint32_t esize = 1u << len;
        uint64_t welem = (1ull << (s + 1)) - 1;            /* esize 内的 1..0..1 场 */
        uint64_t wrot = (welem >> r) | ((r ? welem << (esize - r) : 0));
        wrot &= (esize == 64) ? ~0ull : ((1ull << esize) - 1);
        uint64_t wmask = 0;
        for (uint32_t i = 0; i < (is64 ? 64 : 32); i += esize)
            wmask |= wrot << i;
        uint64_t a = rd_r(e, rn), res = 0;
        switch (opc) {
            case 0: res = a & wmask; break;   /* AND imm */
            case 1: res = a | wmask; break;   /* ORR imm */
            case 2: res = a ^ wmask; break;   /* EOR imm */
            case 3: res = a & wmask; break;   /* ANDS/TST（置标志） */
        }
        res &= mask;
        if (opc == 3) {
            set_flags(e, res, 0, 0, is64);
            if (rd != 31) rd_w(e, rd, res);    /* TST：Rd=31 为 XZR，丢弃结果 */
        } else {
            /* AND/ORR/EOR（立即数）：Rd=31 是 SP 而非 XZR——clang 栈重对齐
             * 实测 `sub x9,sp,#N; and sp,x9,#~0x1f`。旧实现按 XZR 丢弃写回，
             * 令 smp_call_function_single 栈指针未下移、复用/覆盖上层帧的
             * 已存 x29，返回调用者时 __stack_chk_fail。 */
            base_w(e, rd, res);
        }
        e->pc = next; return 0;
    }

    /* --- 位域组：UBFM/SBFM/BFM（含 UBFX/SBFX/LSL/LSR 变体）与 EXTR。
     *    clang 实测：bits[28:23]=011011 为位域组（sf 在 bit31），011100 为 EXTR --- */
    DISP_20: dc_put(insn, 20);
    if (((insn >> 23) & 0x3F) == 0x26) {
        int opc = (insn >> 29) & 3;      /* 00=SBFM 01=BFM 10=UBFM */
        uint32_t imr = fld(insn, 21, 16), ims = fld(insn, 15, 10);
        uint32_t rn = fld(insn, 9, 5), rd = insn & 31;
        int w = is64 ? 64 : 32;
        uint64_t m = (w == 64) ? ~0ull : 0xFFFFFFFFull;
        /* ARM ARM：N 必须等于 sf，否则 UNDEFINED（QEMU disas_bitfield 同判）。 */
        if ((uint32_t)is64 != fld(insn, 22, 22) || imr >= (uint32_t)w ||
            ims >= (uint32_t)w) {
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        uint64_t src = rd_r(e, rn) & m;
        uint64_t dst = rd_r(e, rd) & m;
        uint64_t res;
        if (ims < imr) {
            /* 插入别名 UBFIZ/SBFIZ/BFI：lsb = w - immr，宽度 = imms+1。
             * clang 实测 ubfiz x1,x1,#5,#7 = UBFM #59,#6（内核 __nr_to_section
             * 路径）；原代码落入 extract 分支后 imms-imr+1 无符号下溢。 */
            int lsb = w - imr, width = ims + 1;
            uint64_t field = src & ((1ull << width) - 1);
            if (opc == 2) {                               /* UBFIZ：零扩展插入 */
                res = field << lsb;
            } else if (opc == 0) {                        /* SBFIZ：域外按符号位扩展 */
                res = field << lsb;
                int top = lsb + width;
                /* 仅当位域未顶到最高位（lsb+width < w）才向上符号扩展；
                 * 旧实现用 1ull << (lsb+width)，顶格时移位量=64 溢出，
                 * 把整位置成符号位（实测 sbfm #25,#24 分歧）。 */
                if (top < w && ((field >> (width - 1)) & 1))
                    res |= m & ~((1ull << top) - 1);
            } else {                                      /* BFI：保留域外 dst 位 */
                uint64_t fm = ((1ull << width) - 1) << lsb;
                res = (dst & ~fm) | (field << lsb);
            }
        } else {
            /* 连续位域：宽度 = imms-immr+1。UBFM/SBFM 取源位 [imms:immr]；
             * BFM/BFXIL 把源的**低位 width 位**放进 dst[imms:immr]
             * （BFXIL Xd,Xn,#lsb,#width：Xd[lsb+width-1:lsb] = Xn[width-1:0]）。
             * 旧实现按 (src>>imr)&((1<<(imms+1))-1) 放在 bit0，位域错位且
             * 域外 dst 位被误清——ACK calculate_sizes 的 bfxil w11,w9,#14,#1
             * 因此算出 allocflags=0x40018（多 __GFP_MOVABLE），gfp_migratetype
             * 映射成 MIGRATE_HIGHATOMIC 后落入分配器回退路径触发 UBSan bounds trap。 */
            uint64_t width = (uint64_t)ims - imr + 1;
            uint64_t fmask = (width >= 64) ? m : ((1ull << width) - 1);
            if (opc == 2) {                               /* UBFM：源位右移后零扩展 */
                res = (src >> imr) & fmask;
            } else if (opc == 0) {                        /* SBFM：按位域最高位符号扩展 */
                uint64_t sfield = (src >> imr) & fmask;
                int sbit_pos = ims - imr;
                /* 域宽 == w（sbit_pos == w-1）时无需向高位符号扩展；
                 * 旧代码在 64 位下 1ull<<64 溢出得 hi=m，SBFM #0,#63
                 * 被误符号扩展成全 1（实测与 Unicorn 分歧）。 */
                uint64_t hi = (sbit_pos >= w - 1) ? 0 :
                    (m ^ ((1ull << (sbit_pos + 1)) - 1));
                res = ((sfield >> sbit_pos) & 1) ? (sfield | hi) : sfield;
            } else {                                      /* BFM/BFXIL：抽取源位 [imms:immr] 插入 dst 低 width 位 */
                /* BFXIL＝Bitfield extract and insert at low end：
                 * dst[width-1:0] = src[imms:immr]，dst 高位不变。
                 * 旧实现误把 src 低位左移 imr，BN 路径 bfxil x8,x13,#1,#63
                 * 因此算错（波29 step-diff 首个分歧指令即此）。
                 * QEMU：tmp=src>>imr; deposit(rd,tmp,pos=0,len=width)。 */
                res = (dst & ~fmask & m) | ((src >> imr) & fmask);
            }
        }
        rd_w(e, rd, res & mask);
        e->pc = next; return 0;
    }
    DISP_21: dc_put(insn, 21);
    if (((insn >> 23) & 0x3F) == 0x27) { /* EXTR（ROR 立即数变体：Rn=Rm） */
        /* 内核 link_path_walk 实测 0x93C280A5（extr x5,x5,x2,#32）：
         * lsb 编码在 bits15:10（与 BFM 族 immr 同位），bits21:16 是 Rm/N 域。 */
        uint32_t imr = fld(insn, 15, 10);
        uint32_t rm = fld(insn, 20, 16), rn = fld(insn, 9, 5), rd = insn & 31;
        uint64_t hi = rd_r(e, rn), lo = rd_r(e, rm);
        uint64_t res;
        if (is64) {
            res = imr ? ((hi << (64 - imr)) | (lo >> imr)) : lo;
        } else {
            uint32_t h = (uint32_t)hi, l = (uint32_t)lo;
            res = (uint64_t)(imr ? ((h << (32 - imr)) | (l >> imr)) : l);
        }
        rd_w(e, rd, res & mask);
        e->pc = next; return 0;
    }

    /* --- LDP / STP / LDNP / STNP（寄存器对：post/offset/pre-index）---
     * r41：补 NP 变体——内核 clear_page/copy_page 大循环用 stnp/ldnp 非时间
     * 性形式（实测 0xffff800008c8bc70 stnp x2,x3,[x0,#-0x100]=0xA8300C02）。
     * NP 与普通对同 bits29:27=101 域，区别仅在 mode bits[24:23]=00（仅
     * offset 形式），语义与 offset 形式等价。 */
    DISP_22: dc_put(insn, 22);
    if (((insn >> 27) & 7) == 5 && !((insn >> 26) & 1)) {
        int sf = (insn >> 31) & 1;
        int L = (insn >> 22) & 1;
        int mode = (insn >> 23) & 3;   /* 01=post 10=offset 11=pre */
        uint32_t rn = fld(insn, 9, 5), rt = insn & 31, rt2 = fld(insn, 14, 10);
        int sz = sf ? 8 : 4;
        int64_t imm = sext(fld(insn, 21, 15), 7) * sz;
        uint64_t addr = base_r(e, rn);
        /* r41：pre/post-index 写回必须在访存成功后进行——架构规定故障的
         * store/load 不得写回基址寄存器。此前先写回再访存，EL0 中止重试
         * 时基址被反复推进（stp [sp,#-0xa0]! 每次 far 递减 0xa0 的实测根因）。 */
        int wb = 0;
        if (mode == 3) {                       /* pre-index：基址+偏移访问 */
            addr += imm;
            wb = 1;
        } else if (mode == 1) {                /* post-index：旧基址访问 */
            wb = 1;
        } else if (mode == 2 || mode == 0) {   /* offset：基址+偏移（00=NP 变体，仅此形式） */
            addr += imm;
        } else {                               /* 其余未编码 */
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        uint64_t m = sf ? ~0ull : 0xFFFFFFFFull;
        if (L) {
            uint64_t v1 = 0, v2 = 0;
            if (mem_read(e, addr, sz, &v1) != 0) return -1;
            if (mem_read(e, addr + sz, sz, &v2) != 0) return -1;
            rd_w(e, rt, v1 & m);
            rd_w(e, rt2, v2 & m);
        } else {
            if (mem_write(e, addr, sz, rd_r(e, rt) & m) != 0) return -1;
            if (mem_write(e, addr + sz, sz, rd_r(e, rt2) & m) != 0) return -1;
        }
        if (wb) base_w(e, rn, (mode == 1) ? base_r(e, rn) + imm : addr);
        e->pc = next; return 0;
    }

    /* --- LDP / STP（SIMD/FP：V=1；r26）---
     * 内核 fpsimd_load_state/save_state（fork/信号路径）实测 ldp q0,q1,[x0] /
     * stp q 同型。opc：00=S(4B) 01=D(8B) 10=Q(16B)，L=bit22 区分存取。
     * 值存取模拟器内 FP 寄存器文件 fregs[32]（128 位/个）。 --- */
    DISP_23: dc_put(insn, 23);
    if (((insn >> 26) & 1) == 1 && ((insn >> 27) & 7) == 5 &&
            ((insn >> 25) & 1) == 0) {
        uint32_t opc = (insn >> 30) & 3;
        int L = (insn >> 22) & 1;
        int mode = (insn >> 23) & 3;
        uint32_t rn = fld(insn, 9, 5), rt = insn & 31, rt2 = fld(insn, 14, 10);
        int sz = (opc == 0) ? 4 : (opc == 1) ? 8 : 16;
        int64_t imm = sext(fld(insn, 21, 15), 7) * sz;
        uint64_t addr = base_r(e, rn);
        int wb_post = 0;
        uint64_t wb_val = 0;
        if (mode == 3) {
            addr += imm;
            base_w(e, rn, addr);
        } else if (mode == 1) {
            /* 波51：post-index 写回必须等两次访存都成功——故障指令会被
             * 内核原样重试，若基址已推进则重试写到 +imm，造成跨页堆对象
             * 「前段正确＋断口零页＋后段错位」（preload 资源名损坏实测）。 */
            wb_post = 1;
            wb_val = base_r(e, rn) + imm;
        } else if (mode == 2) {
            addr += imm;
        } else {
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        if (opc == 3) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int ok = 1;
        for (int i = 0; i < 2 && ok; i++) {
            uint8_t *freg = e->fregs[i ? rt2 : rt];
            uint64_t a = addr + (uint64_t)i * (uint64_t)sz;
            /* 逐 ≤8 字节块搬运（mem_read/mem_write 单次上限 8 字节） */
            for (int off = 0; off < sz && ok; off += 8) {
                int chunk = (sz - off) < 8 ? (sz - off) : 8;
                uint64_t v = 0;
                if (L) {
                    ok = mem_read(e, a + off, chunk, &v) == 0;
                    if (ok) memcpy(freg + off, &v, chunk);
                } else {
                    memcpy(&v, freg + off, chunk);
                    ok = mem_write(e, a + off, chunk, v) == 0;
                }
            }
        }
        if (!ok) return -1;
        if (wb_post) base_w(e, rn, wb_val);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD DUP（r34：busybox memset 零填充路径实测 dup v0.16b,w1
     *      =0x4E010C20 停点）——公共头部 0Q0011100000（Q=bit30）：
     *   bits15-10=000011 DUP(scalar)：Rd 向量全 lane 填 Rn 低 esize 位；
     *   bits15-10=000001 DUP(element)：Rd 全 lane 填 Vn 第 index 个 lane。
     *   imm5 最高置位 p → esize=1<<(p+3)，index=imm5>>(p+1)。 --- */
    DISP_24: dc_put(insn, 24);
    if ((((insn >> 21) & 0x7FF) == 0x270 || ((insn >> 21) & 0x7FF) == 0x070) &&
        ((insn >> 26) & 1) == 1) {
        uint32_t opc = (insn >> 10) & 0x3F;
        if (opc == 3 || opc == 1) {
            int q = (insn >> 30) & 1;
            uint32_t imm5 = (insn >> 16) & 0x1F;
            uint32_t rn = fld(insn, 9, 5), rd = insn & 31;
            int p = -1;
            for (int i = 0; i < 5; i++)
                if (imm5 & (1u << i)) { p = i; break; }
            if (p < 0) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
            int esize = 1 << (p + 3);              /* 8/16/32/64 */
            int idx = imm5 >> (p + 1);
            int bytes = q ? 16 : 8;
            int nlane = bytes * 8 / esize;
            uint8_t tmp[8] = {0};
            if (opc == 3) {                        /* scalar：Rn 为通用寄存器 */
                uint64_t v = rd_r(e, rn);
                memcpy(tmp, &v, esize / 8);
            } else {                               /* element：Rn 为向量 lane */
                memcpy(tmp, e->fregs[rn] + idx * (esize / 8), esize / 8);
            }
            memset(e->fregs[rd], 0, 16);           /* Q=0 时上半清零（AArch64 SIMD 写零语义） */
            for (int i = 0; i < nlane; i++)
                memcpy(e->fregs[rd] + i * (esize / 8), tmp, esize / 8);
            e->pc = next; return 0;
        }
    }

    /* --- LDR / STR（SIMD imm12：r34 busybox memset 主体 str q0,[x0]=0x3D800020 实测）---
     * 0qv111110 op imm12 Rn Rt：V=1；opc=00 STR b、01 LDR b、10/11 size=00 为 STR/LDR Q
     * （16 字节）；其余宽度 1<<size。Q 形式整 16 字节搬运，读回时上半清零。 --- */
    DISP_25: dc_put(insn, 25);
    if (((insn >> 24) & 0x3F) == 0x3D && ((insn >> 26) & 1) == 1) {
        uint32_t size = (insn >> 30) & 3, opc = (insn >> 22) & 3;
        uint32_t rn = fld(insn, 9, 5), rt = insn & 31;
        int q = (size == 0 && opc >= 2);
        int bytes = q ? 16 : (1 << size);
        uint64_t addr = base_r(e, rn) + (uint64_t)fld(insn, 21, 10) * (uint64_t)bytes;
        uint8_t buf[16] = {0};
        int ok = 1;
        for (int off = 0; off < bytes && ok; off += 8) {
            int chunk = (bytes - off) < 8 ? (bytes - off) : 8;
            uint64_t v = 0;
            if (opc & 1) {
                ok = mem_read(e, addr + off, chunk, &v) == 0;
                if (ok) memcpy(buf + off, &v, chunk);
            } else {
                memcpy(&v, e->fregs[rt] + off, chunk);
                ok = mem_write(e, addr + off, chunk, v) == 0;
            }
        }
        if (!ok) return -1;
        if (opc & 1) { memset(e->fregs[rt], 0, 16); memcpy(e->fregs[rt], buf, bytes); }
        e->pc = next; return 0;
    }

    /* --- LDUR / STUR + 寄存器偏移（SIMD：V=1；r43 busybox 停点 stur q0,[x5,#-0x10]=0x3C9F00A0 实测）
     * 0qv111100 0L 000000 imm9 10 Rn Rt（unscaled/post/pre，bit21=0）；
     * bit21=1 为寄存器偏移形式 0qv111100 Rm opt S 10 Rn Rt（r44 busybox memset
     * str q0,[x0,x3]=0x3CA36800 实测：此前被整数 regoff 块漏 V 吞掉致 x0 清零）。
     * Q 形式整 16 字节搬运，读回时上半清零；写回语义与整数 imm9 块一致。 --- */
    DISP_26: dc_put(insn, 26);
    if (((insn >> 24) & 0x3F) == 0x3C && ((insn >> 26) & 1) == 1) {
        uint32_t size = (insn >> 30) & 3, opc = (insn >> 22) & 3;
        uint32_t rn = fld(insn, 9, 5), rt = insn & 31;
        uint32_t mode = (insn >> 10) & 3; /* 00=unscaled 01=post 11=pre */
        int64_t imm9 = 0;
        int q = (size == 0 && opc >= 2);  /* STR/LDR Q（opc=10/11，clang 对拍 0x3C9F00A0/0x3CC00021） */
        int bytes = q ? 16 : (1 << size);
        uint64_t addr = base_r(e, rn);
        if ((insn >> 21) & 1) {
            /* 寄存器偏移：option 3=LSL/UXTX、2=UXTW、6=SXTW，S=0/1 缩放 */
            uint32_t rm = fld(insn, 20, 16);
            uint32_t opt = (insn >> 13) & 7, sh = (insn >> 12) & 1;
            /* r48 修复：S 位 = lsl #log2(访问宽度)；Q 形式（size=0、opc=2/3）
             * 访问宽度 16B → 指数 4，不能取 size=0（实测 ldr q,[x,#sx] 应移 4）。
             * （str s0,[x0,x3,lsl #2] 应移 2；旧码 8ull<<size 得 32，
             * far=x0+(x3<<32)=0x11a2ca610 → init SIGSEGV，diag_r48 实测） */
            /* r50 修复：off 须为 64 位——此前 uint32_t 截断负偏移（UXTX
             * 语义）致 32 位和不回绕（far=x3+x5=0x11a2c9a81 → init
             * 14.8s SIGSEGV，diag-r50-da5 实测） */
            uint32_t amt = sh ? (q ? 4u : size) : 0;
            uint64_t rv = rd_r(e, rm), off;
            if (opt == 3 || opt == 7) off = rv << amt;   /* LSL/UXTX、SXTX：64 位源 */
            else if (opt == 2) off = (rv & 0xFFFFFFFFu) << amt;
            else if (opt == 6) off = ((uint64_t)(int64_t)(int32_t)(rv & 0xFFFFFFFFu)) << amt;
            else { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
            addr += off;
            mode = 0; /* regoff 无写回 */
        } else {
            imm9 = sext(fld(insn, 20, 12), 9);
            if (mode == 3 || mode == 0) addr += imm9;
            if (mode == 2) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        }
        uint8_t buf[16] = {0};
        int ok = 1;
        for (int off = 0; off < bytes && ok; off += 8) {
            int chunk = (bytes - off) < 8 ? (bytes - off) : 8;
            uint64_t v = 0;
            if (opc & 1) {
                ok = mem_read(e, addr + off, chunk, &v) == 0;
                if (ok) memcpy(buf + off, &v, chunk);
            } else {
                memcpy(&v, e->fregs[rt] + off, chunk);
                ok = mem_write(e, addr + off, chunk, v) == 0;
            }
        }
        if (!ok) return -1;
        if (opc & 1) { memset(e->fregs[rt], 0, 16); memcpy(e->fregs[rt], buf, bytes); }
        if (mode == 1) base_w(e, rn, base_r(e, rn) + imm9); /* post：写回旧基址+偏移 */
        else if (mode == 3) base_w(e, rn, addr);            /* pre：写回新地址 */
        e->pc = next; return 0;
    }

    /* --- AdvSIMD MOVI（r35：busybox memset 停点 movi v31.4s,#0=0x4F00041F 实测）
     * 0Q0011110 cmode 000000 abcdefgh 01 00000 Rd；.2d 形式 bit29=1（0Q1011110）。
     * bits21:19 恒 000（imm8[7:5] 在 bits18:16，自由）——r45 补该条件，否则
     * SHRN 等 0q001111 移位类（immh6=b21:16 高位非零）被 MOVI 误截胡执行。
     * clang 单 bit 探针对拍（23 条）：imm8[4:0]=bits9:5、imm8[7:5]=bits18:16
     * （不连续）、cmode=bits15:12、bits11:10=01 恒 1。Q 形式填 16 字节，
     * 否则低 8 字节、上半清零。 --- */
    DISP_27: dc_put(insn, 27);
    /* 波21：与 neon_decode 同补 size=bits23:22==0 约束，避免把 USHR/SSHR/
     * SHL 立即数移位（size≠0）误作 MOVI（KAT tag 错根因之一）。 */
    if ((((insn >> 24) & 0xFF) == 0x0F || ((insn >> 24) & 0xFF) == 0x4F ||
          ((insn >> 24) & 0xFF) == 0x6F) &&
        ((insn >> 22) & 3) == 0 &&
        ((insn >> 10) & 1) == 1 && ((insn >> 19) & 0x7) == 0) {
        uint32_t cmode = (insn >> 12) & 0xF;
        uint32_t imm8 = (insn >> 5 & 0x1F) | ((insn >> 16 & 7) << 5);
        int q = (insn >> 30) & 1;
        int op = (insn >> 29) & 1;              /* r50 D14：0=MOVI/ORR，1=MVNI/BIC */
        int rd = insn & 31;
        int bytes = q ? 16 : 8;
        uint8_t pat[16];
        memset(pat, 0, 16);
        if (cmode == 0xF) {
            /* 波34：FMOV（向量立即数）。imm8[7]=符号；imm8[6:4] 经
             * ((x+4)&7)-3 得指数；imm8[3:0]/16 为尾数。clang 基准：
             * fmov v0.2s,#1.0=0x0F03F600、v1.4s,#1.0=0x4F03F601、
             * v0.2d,#1.0=0x6F03F600。Android surfaceflinger/zygote 实测
             * 命中 0x0F03F600，原实现按 MVNI/BIC 误执行或判非法。 */
            unsigned top = (insn >> 24) & 0xFF;
            if (top == 0x0F || top == 0x4F) {           /* .2s / .4s */
                int E = (int)(((imm8 >> 4) + 4) & 7) - 3;
                uint32_t bits = ((uint32_t)(imm8 >> 7) << 31) |
                                ((uint32_t)((E + 127) & 0xFF) << 23) |
                                ((uint32_t)(imm8 & 0xF) << 19);
                memset(pat, 0, 16);
                for (int i = 0; i < (q ? 4 : 2); i++)
                    memcpy(pat + i * 4, &bits, 4);
                memset(e->fregs[rd], 0, 16);
                memcpy(e->fregs[rd], pat, 16);
                e->pc = next; return 0;
            } else if (top == 0x6F) {                  /* .2d */
                int E = (int)(((imm8 >> 4) + 4) & 7) - 3;
                uint64_t bits = ((uint64_t)(uint32_t)(imm8 >> 7) << 63) |
                                ((uint64_t)(uint32_t)((E + 1023) & 0x7FF) << 52) |
                                ((uint64_t)(imm8 & 0xF) << 48);
                memset(pat, 0, 16);
                memcpy(pat, &bits, 8);
                memcpy(pat + 8, &bits, 8);
                memset(e->fregs[rd], 0, 16);
                memcpy(e->fregs[rd], pat, 16);
                e->pc = next; return 0;
            } else {
                if (!op) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
                uint64_t val = imm8 << 8;
                memcpy(pat, &val, 8);
                memcpy(pat + 8, &val, 8);
            }
        } else {
            uint64_t lane = 0;
            int nb = 0;
            switch (cmode & 0xE) {
            case 0x0: case 0x2: case 0x4: case 0x6:   /* 32 位 lane */
                lane = (uint32_t)(imm8 << (((cmode >> 1) & 3) * 8));
                nb = 4;
                break;
            case 0x8: case 0xA:                        /* 16 位 lane */
                lane = (uint16_t)(imm8 << (((cmode >> 1) & 1) * 8));
                nb = 2;
                break;
            case 0xC:                            /* 32 位 lane，MSL ones */
                if (cmode & 1) lane = ((uint32_t)imm8 << 16) | 0xFFFF;
                else           lane = ((uint32_t)imm8 << 8) | 0xFF;
                nb = 4;
                break;
            case 0xE:                            /* 字节 lane */
                lane = imm8;
                nb = 1;
                break;
            default:
                e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
            }
            for (int off = 0; off < bytes; off += nb)
                memcpy(pat + off, &lane, nb);
        }
        /* 应用操作：MOVI/MVNI 覆盖，ORR/BIC 就地读改写（先快照 Vd 防别名） */
        uint8_t src[16], out[16];
        memcpy(src, e->fregs[rd], 16);
        memset(out, 0, 16);
        int odd_cmode = cmode & 1;
        int kind = odd_cmode ? (op ? 3 : 2)      /* 2=ORR 3=BIC */
                            : (op ? 1 : 0);      /* 0=MOVI 1=MVNI */
        for (int i = 0; i < bytes; i++) {
            switch (kind) {
            case 0: out[i] = pat[i]; break;
            case 1: out[i] = (uint8_t)~pat[i]; break;
            case 2: out[i] = (uint8_t)(src[i] | pat[i]); break;
            default: out[i] = (uint8_t)(src[i] & ~pat[i]); break;
            }
        }
        memcpy(e->fregs[rd], out, 16);
        e->pc = next; return 0;
    }
    /* --- FMOV 标量两向（r45：busybox 停点 fmov d31,x0=0x9E67001F 实测）
     * GPR→Vn：sf 1111 1100 111 Rn 000111 Rd（X→D=0x9E670000 / W→S=0x1E270000）
     * Vn→GPR：sf 1111 1100 111 Rn 000110 Rd（D→X=0x9E660000 / S→W=0x1E260000）
     * clang 编码对拍（本文件 build/enc45.S 生成）：写入低 64/32 位、上半清零 --- */
    DISP_28: dc_put(insn, 28);
    if ((insn & 0xFF3FFC00u) == 0x9E270000u ||
        (insn & 0xFF3FFC00u) == 0x1E270000u) {   /* GPR → Vn */
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
        memset(e->fregs[rd], 0, 16);
        if ((insn >> 31) & 1)                     /* 64 位：X→D */
            memcpy(e->fregs[rd], &e->x[rn], 8);
        else                                      /* 32 位：W→S（bits63:32 清零） */
            memcpy(e->fregs[rd], &e->x[rn], 4);
        e->pc = next; return 0;
    }
    DISP_29: dc_put(insn, 29);
    if ((insn & 0xFF3FFC00u) == 0x9E260000u) {    /* D → X */
        uint32_t rd = insn & 31;
        memcpy(&e->x[rd], e->fregs[(insn >> 5) & 31], 8);
        e->pc = next; return 0;
    }
    DISP_30: dc_put(insn, 30);
    if ((insn & 0xFF3FFC00u) == 0x1E260000u) {    /* S → W */
        uint32_t rd = insn & 31, val32;
        memcpy(&val32, e->fregs[(insn >> 5) & 31], 4);
        rd_w(e, rd, val32);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD CNT（r45：busybox 哈希/随机初始化路径）：0q001110 00000000
     * 010110 Rn Rd = 0x0E205800（q=0）/0x4E205800（q=1），字节 popcount --- */
    DISP_31: dc_put(insn, 31);
    if ((insn & 0xBF3FFC00u) == 0x0E205800u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
        int q = (insn >> 30) & 1;
        /* D1 修复：AArch64 向量目的写 ≤64 位（Q=0）时必须将 Vd 高 64 位置零，
         * 不得保留旧值；先算入临时区再回写以支持 rd==rn 就地形式 */
        uint8_t tmp[16];
        int n = q ? 16 : 8;
        for (int off = 0; off < n; off++) {
            uint8_t b = e->fregs[rn][off];
            tmp[off] = (uint8_t)((b & 1) + ((b >> 1) & 1) +
                ((b >> 2) & 1) + ((b >> 3) & 1) + ((b >> 4) & 1) +
                ((b >> 5) & 1) + ((b >> 6) & 1) + ((b >> 7) & 1));
        }
        memset(e->fregs[rd], 0, 16);
        memcpy(e->fregs[rd], tmp, n);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD ADDV 跨 lane 横向求和（r45：busybox 校验和路径实测
     * addv b31,v31.8b=0x0E31BBFF capstone 对拍；clang 基准：b,16b=0x4E31B821、
     * h,4h=0x0E71B821、h,8h=0x4E71B821、s,4s=0x4EB1B821）。
     * 编码 0q001110 size 11000 11011 10 Rn Rd：size=b23:22（00=B/01=H/10=S），
     * 结果零扩展（上半清零）；size=11 保留 → 显式非法 --- */
    DISP_32: dc_put(insn, 32);
    if ((insn & 0xBF3FFC00u) == 0x0E31B800u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
        int q = (insn >> 30) & 1;
        int lb = 1 << ((insn >> 22) & 3);         /* 源 lane 字节数：B=1/H=2/S=4 */
        if (lb == 8) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int nlanes = (q ? 16 : 8) / lb;
        uint64_t sum = 0;
        if (lb == 1) {
            for (int i = 0; i < nlanes; i++) sum += e->fregs[rn][i];
        } else if (lb == 2) {
            uint16_t h; for (int i = 0; i < nlanes; i++)
                { memcpy(&h, e->fregs[rn] + i * 2, 2); sum += h; }
        } else {
            uint32_t s; for (int i = 0; i < nlanes; i++)
                { memcpy(&s, e->fregs[rn] + i * 4, 4); sum += s; }
        }
        memset(e->fregs[rd], 0, 16);
        memcpy(e->fregs[rd], &sum, lb);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD 跨向量/成对长加 / 最值（波14：Android init bionic 实测）---
     * clang 基准编码族（mask 保留 U 位，清 q/size/Rn/Rd）：
     *   SADDLV/UADDLV 0x0E303800/0x2E303800；SMAXV/UMAXV 0x0E30A800/0x2E30A800
     *   SMINV/UMINV 0x0E31A800/0x2E31A800；SADDLP/UADDLP 0x0E202800/0x2E202800
     *   SADALP/UADALP 0x0E206800/0x2E206800；浮点 across 0x3E30D8/F8/C8、0x2E30F8/C8 */
    DISP_67: dc_put(insn, 67);
    {
        uint32_t pat = insn & 0xBF3FFC00u;
        int is_saddlv = (pat == 0x0E303800u);
        int is_uaddlv = (pat == 0x2E303800u);
        int is_smaxv  = (pat == 0x0E30A800u);
        int is_umaxv  = (pat == 0x2E30A800u);
        int is_sminv  = (pat == 0x0E31A800u);
        int is_uminv  = (pat == 0x2E31A800u);
        int is_saddlp = (pat == 0x0E202800u);
        int is_uaddlp = (pat == 0x2E202800u);
        int is_sadalp = (pat == 0x0E206800u);
        int is_uadalp = (pat == 0x2E206800u);
        /* 浮点 across/成对：bit23=min、bit22=D、U(bit29)=1（H 形式 U=0
         * 不在支持范围，显式拒绝）。fppat 固定 bits23:20，避免 FMAX*/
        /* FMIN* 因 bit23 未屏蔽而撞车（波41 Unicorn 差分实测）。 */
        uint32_t fppat = insn & 0xBFFFFC00u;
        int fu = (insn >> 29) & 1;
        int fmn = (insn >> 23) & 1;
        int fsz = (insn >> 22) & 1;
        int is_faddp   = fu && !fmn && (fppat == (0x3E30D800u | (fsz << 22)));
        int is_fmaxp   = fu && !fmn && (fppat == (0x3E30F800u | (fsz << 22)));
        int is_fminp   = fu &&  fmn && (fppat == (0x3EB0F800u | (fsz << 22)));
        int is_fmaxnmp = fu && !fmn && (fppat == (0x3E30C800u | (fsz << 22)));
        int is_fminnmp = fu &&  fmn && (fppat == (0x3EB0C800u | (fsz << 22)));
        int is_fmaxv   = fu && !fmn && (fppat == 0x2E30F800u);
        int is_fminv   = fu &&  fmn && (fppat == 0x2EB0F800u);
        int is_fmaxnmv = fu && !fmn && (fppat == 0x2E30C800u);
        int is_fminnmv = fu &&  fmn && (fppat == 0x2EB0C800u);
        int fp_across = is_faddp || is_fmaxp || is_fminp || is_fmaxnmp || is_fminnmp ||
                        is_fmaxv || is_fminv || is_fmaxnmv || is_fminnmv;
        if (is_saddlv || is_uaddlv || is_smaxv || is_umaxv || is_sminv || is_uminv ||
            is_saddlp || is_uaddlp || is_sadalp || is_uadalp || fp_across) {
            int q = (insn >> 30) & 1;
            int size = (insn >> 22) & 3;
            /* size==3（bits23:22=11）仅对整数跨向量非法；标量 FP pairwise
             * D 形态该两位为 11，必须放行（旧码误拒导致 fminp.d/fminnmp.d
             * 被判非法）。 */
            if (size == 3 && !fp_across) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
            int lb = 1 << size;
            uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
            uint8_t tmp[16];
            memset(tmp, 0, sizeof tmp);

            if (is_saddlp || is_uaddlp || is_sadalp || is_uadalp) {
                /* 成对长加：源 lane=lb，结果 lane=2lb；npairs 对 */
                int rb = lb * 2;
                int npairs = ((q ? 16 : 8) / lb) / 2;
                for (int j = 0; j < npairs; j++) {
                    uint64_t a = 0, b = 0;
                    memcpy(&a, e->fregs[rn] + (2 * j) * lb, lb);
                    memcpy(&b, e->fregs[rn] + (2 * j + 1) * lb, lb);
                    int sgn = (is_saddlp || is_sadalp);
                    if (sgn) {
                        if (a & (1ull << (lb * 8 - 1))) a |= ~((1ull << (lb * 8)) - 1);
                        if (b & (1ull << (lb * 8 - 1))) b |= ~((1ull << (lb * 8)) - 1);
                    }
                    uint64_t sum;
                    if (is_saddlp || is_uaddlp) {
                        sum = a + b;
                    } else {
                        /* SADALP/UADALP：成对和与 Vd 累加为模 2^(2*esize)
                         * 环绕（Unicorn/QEMU neon_addl_* 实测不饱和；波41
                         * 差分纠正旧实现的 Saturate 语义）。 */
                        uint64_t acc = a + b;
                        uint64_t cur = 0;
                        memcpy(&cur, e->fregs[rd] + j * rb, rb);
                        sum = cur + acc;
                    }
                    uint64_t m = (rb == 8) ? ~0ull : ((1ull << (rb * 8)) - 1);
                    memcpy(tmp + j * rb, &sum, rb);
                    (void)m;
                }
                memcpy(e->fregs[rd], tmp, 16);
                e->pc = next; return 0;
            }

            if (fp_across) {
                int vec_across = is_fmaxv || is_fminv || is_fmaxnmv || is_fminnmv;
                /* 标量 pairwise：S/D 由 bit22 定宽；向量 across 仅 S（H 形式
                 * U=0 已在解码层拒绝）。 */
                int flb = vec_across ? 4 : (fsz ? 8 : 4);
                int n = vec_across ? ((q ? 16 : 8) / flb) : 2;
                uint32_t fl = 0;
                uint8_t out[8];
                memset(out, 0, sizeof out);
                if (is_faddp) {
                    /* 标量 pairwise add：同寄存器相邻两 lane 做一次 FP 加，
                     * 经 fp_raw* 取得正确的单次舍入与 FPSR 异常。 */
                    if (flb == 4) {
                        uint32_t a = 0, b = 0, r;
                        memcpy(&a, e->fregs[rn], 4);
                        memcpy(&b, e->fregs[rn] + 4, 4);
                        r = fp_raw32(FPM_ADD, a, b, fp_ftz(e), &fl);
                        memcpy(out, &r, 4);
                    } else {
                        uint64_t a = 0, b = 0, r;
                        memcpy(&a, e->fregs[rn], 8);
                        memcpy(&b, e->fregs[rn] + 8, 8);
                        r = fp_raw64(FPM_ADD, a, b, fp_ftz(e), &fl);
                        memcpy(out, &r, 8);
                    }
                } else if (flb == 4) {
                uint32_t tv[16];
                for (int i = 0; i < n; i++)
                    memcpy(tv + i, e->fregs[rn] + i * 4, 4);
                int m = n;
                while (m > 1) {          /* ARM Reduce()：相邻成对逐层折半 */
                    for (int i = 0; i < m / 2; i++)
                        tv[i] = fp_maxmin32(tv[2 * i], tv[2 * i + 1],
                                            is_fminp || is_fminv ||
                                            is_fminnmp || is_fminnmv,
                                            is_fmaxnmp || is_fminnmp ||
                                            is_fmaxnmv || is_fminnmv, &fl);
                    m /= 2;
                }
                memcpy(out, tv, 4);
            } else {
                uint64_t tv[8];
                for (int i = 0; i < n; i++)
                    memcpy(tv + i, e->fregs[rn] + i * 8, 8);
                int m = n;
                while (m > 1) {
                    for (int i = 0; i < m / 2; i++)
                        tv[i] = fp_maxmin64(tv[2 * i], tv[2 * i + 1],
                                            is_fminp || is_fminv ||
                                            is_fminnmp || is_fminnmv,
                                            is_fmaxnmp || is_fminnmp ||
                                            is_fmaxnmv || is_fminnmv, &fl);
                    m /= 2;
                }
                memcpy(out, tv, 8);
            }
            e->fpsr |= fl;
            memset(e->fregs[rd], 0, 16);
            memcpy(e->fregs[rd], out, flb);
            e->pc = next; return 0;
            }

            /* 既有整数跨向量：SADDLV/UADDLV/SMAXV/UMAXV/SMINV/UMINV */
            int rb = (is_saddlv || is_uaddlv) ? lb * 2 : lb;
            int nlanes = (q ? 16 : 8) / lb;
            if (is_saddlv || is_uaddlv) {
                uint64_t acc = 0;
                for (int i = 0; i < nlanes; i++) {
                    uint64_t v = 0;
                    memcpy(&v, e->fregs[rn] + i * lb, lb);
                    if (is_saddlv && (v & (1ull << (lb * 8 - 1))))
                        v |= ~((1ull << (lb * 8)) - 1);
                    acc += v;
                }
                uint64_t m = (rb == 8) ? ~0ull : ((1ull << (rb * 8)) - 1);
                acc &= m;
                memcpy(tmp, &acc, rb);
            } else {
                uint64_t best = 0;
                memcpy(&best, e->fregs[rn], lb);
                for (int i = 1; i < nlanes; i++) {
                    uint64_t v = 0;
                    memcpy(&v, e->fregs[rn] + i * lb, lb);
                    int take;
                    if (is_smaxv || is_sminv) {
                        int64_t a, b;
                        uint64_t m = (1ull << (lb * 8)) - 1;
                        a = (int64_t)(best & m) << (64 - lb * 8) >> (64 - lb * 8);
                        b = (int64_t)(v & m) << (64 - lb * 8) >> (64 - lb * 8);
                        take = (is_smaxv) ? (b > a) : (b < a);
                    } else {
                        take = (is_umaxv) ? (v > best) : (v < best);
                    }
                    if (take) best = v;
                }
                memcpy(tmp, &best, lb);
            }
            memset(e->fregs[rd], 0, 16);
            memcpy(e->fregs[rd], tmp, rb);
            e->pc = next; return 0;
        }
    }

    /* --- AdvSIMD MOV/UMOV/SMOV 向量元素 <-> 通用寄存器（波14：Android init
     * bionic 实测 mov v1.d[1],x27=0x4E181F61，旧实现未识别 → EL0 undef）。
     * clang 基准编码：INS/MOV-general pat=0x0E001C00、UMOV pat=0x0E003C00、
     * SMOV pat=0x0E002C00（mask 0xBFE0FC00，清 q/imm5/Rn/Rd（保留 bit21 以区分逻辑族））。
     * imm5 解码：imm5 = (idx<<k)|(1<<(k-1))，k=1/2/3/4 对应 B/H/S/D。 */
    DISP_68: dc_put(insn, 68);
    {
        uint32_t mpat = insn & 0xBFE0FC00u;
        int is_ins = (mpat == 0x0E001C00u);
        int is_umov = (mpat == 0x0E003C00u);
        int is_smov = (mpat == 0x0E002C00u);
        if (is_ins || is_umov || is_smov) {
            uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
            uint32_t imm5 = (insn >> 16) & 0x1Fu;
            int k = 0, idx = 0, esz = 0;
            for (int kk = 1; kk <= 4; kk++) {
                if (((imm5 >> (kk - 1)) & 1u) && ((imm5 & ((1u << (kk - 1)) - 1u)) == 0)) {
                    k = kk; idx = imm5 >> kk; esz = 1 << (kk - 1);
                    break;
                }
            }
            if (!k) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
            if (is_ins) {
                int nbytes = esz;
                uint64_t v = (nbytes == 8) ? rd_r(e, rn) : (rd_r(e, rn) & 0xFFFFFFFFu);
                memcpy(e->fregs[rd] + idx * nbytes, &v, nbytes);
            } else {
                uint64_t v = 0;
                memcpy(&v, e->fregs[rn] + idx * esz, esz);
                if (is_smov && (v & (1ull << (esz * 8 - 1))))
                    v |= ~((1ull << (esz * 8)) - 1);   /* 符号扩展 */
                if (esz == 8) rd_w(e, rd, v);
                else          rd_w(e, rd, v & 0xFFFFFFFFu);
            }
            e->pc = next; return 0;
        }
    }

    /* --- AdvSIMD 长乘/乘加（波14：Android init 实测 umlal v0.2d,v2.2s,v3.2s
     * =0x2EA38040；旧实现未识别 → EL0 undef → SIGILL）。clang 基准：
     *   UMULL 0x2E20C000 / UMLAL 0x2E208000；SMULL 0x0E20C000 / SMLAL 0x0E208000
     *   （mask 0xBF20FC00，清 q/size/Rm/Rn/Rd）；size=B/H/S→结果 H/S/D；
     *   Q=1 取源高半（-2 形式），结果宽度=2×源宽。 */
    DISP_69: dc_put(insn, 69);
    {
        uint32_t lpat = insn & 0xBF20FC00u;
        int is_umull = (lpat == 0x2E20C000u);
        int is_umlal = (lpat == 0x2E208000u);
        int is_smull = (lpat == 0x0E20C000u);
        int is_smlal = (lpat == 0x0E208000u);
        if (is_umull || is_umlal || is_smull || is_smlal) {
            int q = (insn >> 30) & 1;
            int size = (insn >> 22) & 3;
            if (size == 3) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
            int lb = 1 << size, db = lb * 2;
            int n = (q ? 16 : 8) / lb;
            /* Q=1（-2 形式）取源寄存器高半区：字节偏移恒为 8，
             * 元素下标偏移 = 8/lb（旧码误用 n=元素数，越界读到下一寄存器）。 */
            int src_off = q ? (8 / lb) : 0;
            int sgn = (is_smull || is_smlal);
            int acc = (is_umlal || is_smlal);
            uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
            uint8_t tmp[16];
            memset(tmp, 0, 16);
            uint64_t dmask = (db == 8) ? ~0ull : ((1ull << (db * 8)) - 1);
            for (int i = 0; i < n; i++) {
                uint64_t a = 0, b = 0, prod;
                memcpy(&a, e->fregs[rn] + (src_off + i) * lb, lb);
                memcpy(&b, e->fregs[rm] + (src_off + i) * lb, lb);
                if (sgn) {
                    if (a & (1ull << (lb * 8 - 1))) a |= ~((1ull << (lb * 8)) - 1);
                    if (b & (1ull << (lb * 8 - 1))) b |= ~((1ull << (lb * 8)) - 1);
                }
                prod = (a * b) & dmask;
                if (acc) {
                    uint64_t cur = 0;
                    memcpy(&cur, e->fregs[rd] + i * db, db);
                    prod = (prod + cur) & dmask;
                }
                memcpy(tmp + i * db, &prod, db);
            }
            memcpy(e->fregs[rd], tmp, 16);
            e->pc = next; return 0;
        }
    }

    /* --- AdvSIMD LD1/ST1 多结构（无写回）（r45：busybox strlen SIMD 路径实测
     * ld1 {v0.16b},[x1]=0x4C407020 capstone 对拍；clang 基准：st1 1reg=0x4C007020、
     * ld1 2reg=0x4C40A020、3reg=0x4C406020、4reg=0x4C402020）。
     * 编码 0q001100 0S 000000 L 000xxx Rn Rd：reg 数由 b15:13（7/5/3/1→1/2/3/4），
     * 拷贝量 = reg 数 × (q?16:8) 字节；LD2/3/4 与写回形式显式非法 --- */
    DISP_33: dc_put(insn, 33);
    if ((insn & 0xBFBF0C00u) == 0x0C000000u) {
        uint32_t rt = insn & 31, rn = (insn >> 5) & 31;
        int q = (insn >> 30) & 1;
        int L = (insn >> 22) & 1;
        uint32_t nib = (insn >> 12) & 0xF;        /* 7=1reg A=2reg 6=3reg 2=4reg */
        int nregs = nib == 7 ? 1 : nib == 0xA ? 2 : nib == 6 ? 3 : nib == 2 ? 4 : 0;
        if (nregs == 0) {
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        /* D6 修复：每寄存器独立搬运一个结构（Q=1=16B / Q=0=8B），
         * 目标寄存器号 mod 32 回绕；加载时整个 Vd 先清零（D1）。
         * mem_read/mem_write 单次至多 8 字节：按 8 字节分块 */
        int per = q ? 16 : 8;
        uint64_t base = base_r(e, rn);
        int ok = 1;
        for (int i = 0; i < nregs && ok; i++) {
            uint32_t reg = (rt + i) & 31;
            uint64_t addr = base + (uint64_t)i * per;
            if (L) memset(e->fregs[reg], 0, 16);
            for (int off = 0; off < per && ok; off += 8) {
                int chunk = per - off < 8 ? per - off : 8;
                uint64_t v;
                if (L) {
                    ok = mem_read(e, addr + off, chunk, &v) == 0;
                    if (ok) memcpy(e->fregs[reg] + off, &v, chunk);
                } else {
                    memcpy(&v, e->fregs[reg] + off, chunk);
                    ok = mem_write(e, addr + off, chunk, v) == 0;
                }
            }
        }
        if (!ok) return -1;
        e->pc = next; return 0;
    }

    /* --- AdvSIMD LD1/ST1 多结构（后变址写回）（r49：busybox init 实测
     * ld1 {v4.2d,v5.2d},[sp],#32=0x4CDFAFE4 capstone 对拍）。编码
     * 0q001100 1 Rm 00L0 xxxx 11 Rn Rd（bit23=1、bits11:10=11），reg 数由
     * b15:12（7/A/6/2→1/2/3/4），LD2/3/4 显式非法；Rm=11111 为立即写回
     * （增量 = reg数×(q?16:8)），否则按 Rm 寄存器值写回 --- */
    /* D7 修复：bits11:10 是排列（size）字段，00=8b/01=16b/10=32b/11=64b
     * 均合法；门不再固定为 11（此前仅 dword 排列可用）。Rm=31 立即增量。 */
    DISP_34: dc_put(insn, 34);
    if ((insn & 0xBF800000u) == 0x0C800000u) {
        uint32_t rt = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
        int q = (insn >> 30) & 1;
        int L = (insn >> 22) & 1;
        uint32_t nib = (insn >> 12) & 0xF;
        int nregs = nib == 7 ? 1 : nib == 0xA ? 2 : nib == 6 ? 3 : nib == 2 ? 4 : 0;
        if (nregs == 0) {
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        /* D6 修复：同上，逐寄存器搬运并清零 Vd 上半 */
        int per = q ? 16 : 8;
        int bytes = nregs * per;
        uint64_t base = base_r(e, rn);
        int ok = 1;
        for (int i = 0; i < nregs && ok; i++) {
            uint32_t reg = (rt + i) & 31;
            uint64_t addr = base + (uint64_t)i * per;
            if (L) memset(e->fregs[reg], 0, 16);
            for (int off = 0; off < per && ok; off += 8) {
                int chunk = per - off < 8 ? per - off : 8;
                uint64_t v;
                if (L) {
                    ok = mem_read(e, addr + off, chunk, &v) == 0;
                    if (ok) memcpy(e->fregs[reg] + off, &v, chunk);
                } else {
                    memcpy(&v, e->fregs[reg] + off, chunk);
                    ok = mem_write(e, addr + off, chunk, v) == 0;
                }
            }
        }
        if (!ok) return -1;
        /* 后变址写回在访存成功后进行（同 r41 LDP/STP 纪律） */
        base_w(e, rn, base_r(e, rn) + (rm == 31 ? (uint64_t)bytes : rd_r(e, rm)));
        e->pc = next; return 0;
    }

    /* --- AdvSIMD CMEQ #0（2-reg-misc 零比较）（r45：busybox strlen 路径实测
     * cmeq v1.16b,v0.16b,#0=0x4E209801；clang 基准 8b=0x0E209801）。
     * 编码 0q001110 size 100000 100011 10 Rn Rd：lane==0 → 全 1 否则全 0 --- */
    DISP_35: dc_put(insn, 35);
    if ((insn & 0xBF3FFC00u) == 0x0E209800u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
        int q = (insn >> 30) & 1;
        int lb = 1 << ((insn >> 22) & 3);         /* B/H/S/D；size=11（.2d）仅 Q=1 合法 */
        if (lb == 8 && !q) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int nlanes = (q ? 16 : 8) / lb;
        /* D12 修复：Rn==Rd（就地形式，如 strlen 的 cmeq v0.8b,v0.8b,#0）
         * 必须先取源快照再清零目的，否则源被清成全零 → 恒判零。
         * 真实后果：glibc strlen SIMD 阶段提前判定 NUL → 57 字节串返回 32，
         * join 少算分配尺寸 → strcpy 溢出覆盖 malloc top chunk 头。 */
        uint8_t src[16];
        memcpy(src, e->fregs[rn], 16);
        memset(e->fregs[rd], 0, 16);
        for (int i = 0; i < nlanes; i++) {
            uint64_t v = 0;
            memcpy(&v, src + i * lb, lb);
            if (v == 0) memset(e->fregs[rd] + i * lb, 0xFF, lb);
        }
        e->pc = next; return 0;
    }

    /* --- AdvSIMD SHRN/SHRN2 右移窄化（r45/r53：busybox strlen 路径实测
     * shrn v2.8b,v1.8h,#4=0x0F0C8422；clang 基准：#8=0x0F088422、#1=0x0F0F8422、
     * .4h=#4=0x0F1C8422、.2s=#4=0x0F3C8422；q=1 为 SHRN2（结果写高 64 位）。
     * 编码 0Q001111 immh:7 110001 10 Rn Rd：imm=(bits22:16)，最高置位定
     * esize，shift = 2*esize - imm（esize∈{8,16,32}）；q=0 整寄存器清零后
     * 写低 64 位，q=1 只写高 64 位、低 64 位保持 Vd 原值（Unicorn/QEMU 实证）。 */
    DISP_36: dc_put(insn, 36);
    if (((insn & 0xFFC0FC00u) == 0x0F008400u) ||
        ((insn & 0xFFC0FC00u) == 0x4F008400u)) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
        int q = (insn >> 30) & 1;
        /* D8 修复：esize/shift 由 immh:immb（bits22:16）最高置位译出，
         * 不能用 bits23:22。immh:immb ∈ [esz,2*esz)，shift = 2*esz - imm */
        int imm = (insn >> 16) & 0x7F;
        if (imm == 0) {
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        int hb = 31 - __builtin_clz((unsigned)imm);   /* imm>0，最高置位 */
        int k = hb >= 3 ? hb - 3 : 0;
        int esz = 1 << (3 + k);                       /* 目的 lane：8/16/32 */
        int shift = 2 * esz - imm;
        if (esz > 32 || shift < 1 || shift > esz) {
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        uint64_t mask = (1ull << esz) - 1;        /* esz 为位宽 */
        int lb = esz >> 3;                        /* 目的 lane 字节数 */
        /* 目的 64 位内 8/lb 个 lane；源读取完整 16B Vn 的前若干双宽 lane。
         * rn==rd 就地形式：q=0 先整体清零再回写；q=1 先复制 Vd 到临时区，
         * 源读数不受影响。 */
        int nlanes = 8 / lb;
        uint8_t sres[16];
        if (q) memcpy(sres, e->fregs[rd], 16);    /* SHRN2 低 64 位保持 */
        else memset(sres, 0, 16);
        int off = q ? 8 : 0;
        for (int i = 0; i < nlanes; i++) {        /* 源 .8h/.4s/.2d */
            uint64_t v = 0;
            memcpy(&v, e->fregs[rn] + i * 2 * lb, 2 * lb);
            uint64_t res = (v >> shift) & mask;
            memcpy(sres + off + i * lb, &res, lb);
        }
        memcpy(e->fregs[rd], sres, 16);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD CMEQ 寄存器版（3-same U=1 opcode 100011）（r45：busybox
     * strlen 路径实测 cmeq v3.16b,v1.16b,v0.16b=0x6E208C23 capstone 对拍）。
     * lane 相等 → 全 1 否则全 0；size=b23:22（B/H/S），q 选 8/16 lane --- */
    DISP_37: dc_put(insn, 37);
    if ((insn & 0xBF20FC00u) == 0x2E208C00u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
        int q = (insn >> 30) & 1;
        int lb = 1 << ((insn >> 22) & 3);         /* B/H/S/D；size=11（.2d）仅 Q=1 合法 */
        if (lb == 8 && !q) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int nlanes = (q ? 16 : 8) / lb;
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        for (int i = 0; i < nlanes; i++) {
            uint64_t a = 0, b = 0;
            memcpy(&a, e->fregs[rn] + i * lb, lb);
            memcpy(&b, e->fregs[rm] + i * lb, lb);
            if (a == b) memset(tmp + i * lb, 0xFF, lb);
        }
        memcpy(e->fregs[rd], tmp, 16);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD BIT（3-different）（r45：busybox strlen 路径实测
     * bit v2.16b,v3.16b,v4.16b=0x6EA41C62 capstone 对拍）。
     * Vd = (Vn & Vm) | (Vd & ~Vm)；编码 0q101110 00 0 Rm 000111 10 Rn Rd --- */
    DISP_38: dc_put(insn, 38);
    if ((insn & 0xBFE0FC00u) == 0x2EA01C00u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
        int q = (insn >> 30) & 1;
        /* D1 修复：BIT Q=0 时只影响低 8 字节且高 64 位清零；
         * D5 修复：门固定为 BIT（bits23:21=101、U=1），Rn 5 位全自由 */
        int n = q ? 16 : 8;
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        for (int i = 0; i < n; i++) {
            uint8_t nn = e->fregs[rn][i], m = e->fregs[rm][i], d = e->fregs[rd][i];
            tmp[i] = (uint8_t)((nn & m) | (d & ~m));
        }
        memcpy(e->fregs[rd], tmp, 16);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD EXT（3-different）（r45：busybox 字节交换实测
     * ext v31.16b,v31.16b,v31.16b,#8=0x6E1F43FF capstone 对拍；clang 基准
     * .8b,#3=0x2E021821）。拼接 Vn:Vm（Vn 高位、Vm 低位）共 2*len 字节，
     * 从 imm4 偏移取 len 字节：result[i] = concat[i + imm4] --- */
    DISP_39: dc_put(insn, 39);
    if ((insn & 0xBFE08400u) == 0x2E000000u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
        int q = (insn >> 30) & 1;
        /* D2 修复：index = imm4 = bits14:11（旧码误取 bits15:12）；
         * 门不再固定 bits14:11（旧门只接受 #8）。 */
        int index = (insn >> 11) & 0xF;
        int len = q ? 16 : 8;                     /* 目标/各源半段字节数 */
        if (index >= len) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        for (int i = 0; i < len; i++) {
            int src = i + index;                  /* 拼接内偏移：0..2*len-1 */
            if (src < len) tmp[i] = e->fregs[rn][src];
            else tmp[i] = e->fregs[rm][src - len];
        }
        memset(e->fregs[rd], 0, 16);
        memcpy(e->fregs[rd], tmp, len);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD CMHS 寄存器版（3-same U=1 opcode 001111）（r45：busybox
     * strlen 路径实测 cmhs v3.16b,v3.16b,v1.16b=0x6E213C63 capstone 对拍）。
     * lane 无符号 a >= b → 全 1 否则全 0；size=b23:22（B/H/S），q 选 8/16 lane --- */
    DISP_40: dc_put(insn, 40);
    if ((insn & 0xBF20FC00u) == 0x2E203C00u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
        int q = (insn >> 30) & 1;
        int lb = 1 << ((insn >> 22) & 3);         /* B/H/S/D；size=11（.2d）仅 Q=1 合法 */
        if (lb == 8 && !q) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int nlanes = (q ? 16 : 8) / lb;
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        for (int i = 0; i < nlanes; i++) {
            uint64_t a = 0, b = 0;
            memcpy(&a, e->fregs[rn] + i * lb, lb);
            memcpy(&b, e->fregs[rm] + i * lb, lb);
            if (a >= b) memset(tmp + i * lb, 0xFF, lb);
        }
        memcpy(e->fregs[rd], tmp, 16);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD CMGT/CMGE/CMLT/CMLE #0（零比较立即数族，r50：busybox init
     * 实测 cmlt v0.16b,v0.16b,#0=0x4E20A800 clang 汇编 7 条对拍）。
     * 编码 0Q U 01110 size 100001 op15:11 Rn Rd：门 & 0x9F208C00==0x0E208800，
     * op6=bits15:10：100000=CMGT/CMGE（U 区分）、100110 U=1=CMLE（U=0 为
     * CMEQ#0 由 r45 门处理，此处放行）、101010 U=0=CMLT；size=b23:22
     * （B/H/S 有符号逐 lane 与 0 比较，真 lane 全 1/假全 0），size=11 无 .2d
     * 形式落 MAXP 非法分支显式拒绝。必须位于 MAXP 门之前（0xA800 形式
     * bits11:10=00 会撞 MAXP op10=00 非法分支）。Q=0 只处理低 8 字节 --- */
    DISP_41: dc_put(insn, 41);
    if ((insn & 0x9F208C00u) == 0x0E208800u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
        int q = (insn >> 30) & 1;
        int u = (insn >> 29) & 1;
        int op6 = (insn >> 10) & 0x3F;
        int lb = 1 << ((insn >> 22) & 3);
        int kind = -1;                      /* 0=CMGT 1=CMGE 2=CMLT 3=CMLE */
        if (op6 == 0x22) kind = u ? 1 : 0;
        else if (op6 == 0x2A && !u) kind = 2;
        else if (op6 == 0x26 && u) kind = 3;
        if (kind >= 0) {
            /* .2d 形式仅 Q=1 合法（clang/Unicorn 均接受 cmxx #0 .2d Q=1） */
            if (lb == 8 && !q) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
            int nlanes = (q ? 16 : 8) / lb;
            uint8_t tmp[16];
            memset(tmp, 0, 16);
            for (int i = 0; i < nlanes; i++) {
                int64_t n = 0;
                memcpy(&n, e->fregs[rn] + i * lb, lb);
                int64_t se = lb == 1 ? (int8_t)n : lb == 2 ? (int16_t)n
                             : lb == 4 ? (int32_t)n : n;
                int hit = kind == 0 ? se > 0 : kind == 1 ? se >= 0
                          : kind == 2 ? se < 0 : se <= 0;
                if (hit) memset(tmp + i * lb, 0xFF, lb);
            }
            /* D1 修复：tmp 已清零，Q=0 也须把高 64 位一并写零 */
            memcpy(e->fregs[rd], tmp, 16);
            e->pc = next; return 0;
        }
        /* kind<0：族外形式（CMEQ#0/U=1 0x2A 等）落到后续既有门 */
    }

    /* --- AdvSIMD MAXP/MINP（3-same opcode 1010xx）（r49：busybox init 实测
     * umaxp v4.16b,v3.16b,v3.16b=0x6E23A464 capstone 对拍）。成对取相邻 lane
     * 最大/最小：result[2i]=result[2i+1]=max/min(n[2i],m[2i])；size=b23:22
     * （B/H/S，.2d 显式非法），q 选 8/16 lane，U=b29 选无/有符号，
     * bits11:10=01 MAXP / 11 MINP（00/10 未分配显式非法） --- */
    DISP_42: dc_put(insn, 42);
    if ((insn & 0x1F20F000u) == 0x0E20A000u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
        int q = (insn >> 30) & 1;
        int u = (insn >> 29) & 1;
        int lb = 1 << ((insn >> 22) & 3);
        if (lb == 8) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int op10 = (insn >> 10) & 3;
        if (op10 != 1 && op10 != 3) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int is_min = (op10 == 3);
        int npairs = (q ? 16 : 8) / (2 * lb);
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        for (int i = 0; i < npairs; i++) {
            /* pairwise：目的布局前半 = Vn 成对结果，后半 = Vm 成对结果（D3） */
            uint64_t a = 0, b = 0, c = 0, d = 0;
            int off = i * 2 * lb;
            memcpy(&a, e->fregs[rn] + off, lb);
            memcpy(&b, e->fregs[rn] + off + lb, lb);
            memcpy(&c, e->fregs[rm] + off, lb);
            memcpy(&d, e->fregs[rm] + off + lb, lb);
            /* 有符号路径用 int64_t 比较（SX 只是符号扩展，比较必须带符号） */
            int64_t sa = u ? (int64_t)a : (int64_t)(lb == 1 ? (int8_t)a :
                          lb == 2 ? (int16_t)a : lb == 4 ? (int32_t)a : (int64_t)a);
            int64_t sb = u ? (int64_t)b : (int64_t)(lb == 1 ? (int8_t)b :
                          lb == 2 ? (int16_t)b : lb == 4 ? (int32_t)b : (int64_t)b);
            int64_t sc = u ? (int64_t)c : (int64_t)(lb == 1 ? (int8_t)c :
                          lb == 2 ? (int16_t)c : lb == 4 ? (int32_t)c : (int64_t)c);
            int64_t sd = u ? (int64_t)d : (int64_t)(lb == 1 ? (int8_t)d :
                          lb == 2 ? (int16_t)d : lb == 4 ? (int32_t)d : (int64_t)d);
            uint64_t r1 = is_min ? (u ? (a < b ? a : b) : (sa < sb ? a : b))
                                 : (u ? (a > b ? a : b) : (sa > sb ? a : b));
            uint64_t r2 = is_min ? (u ? (c < d ? c : d) : (sc < sd ? c : d))
                                 : (u ? (c > d ? c : d) : (sc > sd ? c : d));
            for (int k = 0; k < lb; k++) {
                tmp[i * lb + k] = (uint8_t)(r1 >> (8 * k));
                tmp[(npairs + i) * lb + k] = (uint8_t)(r2 >> (8 * k));
            }
        }
#undef SIMD_MAXP_SX
        /* D1/D3 修复：整寄存器先清零（Q=0 高 64 位清零），低半写结果 */
        memset(e->fregs[rd], 0, 16);
        memcpy(e->fregs[rd], tmp, q ? 16 : 8);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD ADDP（pairwise add，r50 D15：busybox applet exec 实测
     * addp v0.16b,v1.16b,v2.16b=0x4E22BC20；族 .8b/.4h/.2s/.1d(Q=0)、
     * .16b/.8h/.4s/.2d(Q=1)）。编码 0Q 0 001110 size 1 Rm 110101 Rn Rd：
     * 前半 = Vn 相邻元素两两和，后半 = Vm 相邻元素两两和；按 lane 宽回绕。 */
    DISP_43: dc_put(insn, 43);
    if ((insn & 0xBF20FC00u) == 0x0E20BC00u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
        int q = (insn >> 30) & 1;
        int lb = 1 << ((insn >> 22) & 3);
        if (lb == 8 && !q) {
            /* .1d 形态未分配（Unicorn 实测拒绝），仅 .2d 合法 */
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        int npairs = (q ? 16 : 8) / (2 * lb);
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        for (int i = 0; i < npairs; i++) {
            for (int half = 0; half < 2; half++) {
                const uint8_t *src = half ? e->fregs[rm] : e->fregs[rn];
                uint64_t a = 0, b = 0, sum;
                memcpy(&a, src + (2 * i) * lb, lb);
                memcpy(&b, src + (2 * i + 1) * lb, lb);
                sum = a + b;
                memcpy(tmp + (half * npairs + i) * lb, &sum, lb);
            }
        }
        memset(e->fregs[rd], 0, 16);
        memcpy(e->fregs[rd], tmp, q ? 16 : 8);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD ADDP 标量形式（Dd = Vn.2d lane0+lane1）---
     * 波16：init!__murmur2_or_cityhash 的 `addp d0,v0.2d`(0x5EF1B800)/
     * `addp d1,v3.2d`(0x5EF1B860) 未实现 → EL0 SIGILL → InitFatalReboot。
     * 与向量族区分在 U(bit29)=1、size=11；Rm 字段为固定 11000（保留）。
     * 结果写 Vd 低 8 字节，高 64 位清零（ARM 语义：D 尺寸写的上半清零）。 */
    if ((insn & 0xBFE0FC00u) == 0x1EE0B800u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
        uint64_t a, b, sum;
        memcpy(&a, e->fregs[rn], 8);
        memcpy(&b, e->fregs[rn] + 8, 8);
        sum = a + b;
        memset(e->fregs[rd], 0, 16);
        memcpy(e->fregs[rd], &sum, 8);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD 逻辑 3-same（AND/BIC/ORR/ORN/EOR/BSL/BIT/BIF；.8b/.16b）---
     * r49/r50 已有 AND/BIC（busybox）；波16 补 ORR/EOR/ORN：init!__murmur2_or_cityhash
     * 的 `orr v2.16b,v2.16b,v16.16b`(0x4EB01C42) 未实现 → EL0 SIGILL →
     * InitFatalReboot → reboot("bootloader")（build/w16-undef.err）。
     * 波18 推进 init 再遇 `bif v3.16b,v5.16b,v7.16b`(0x6EE71CA3) → SIGILL
     * kill-init；同族 BSL/BIT 一并补齐（编码 clang 基准 + Unicorn 逐位真值表）。
     * 编码 0 Q U 01110 0 opc(2) 1 Rm 000111 10 Rn Rd：
     *   U=0：opc 00=AND 01=BIC 10=ORR 11=ORN；U=1：00=EOR 01=BSL 10=BIT 11=BIF。
     * 掩码必须包含 bit29(U) 与 bits23:22(opc)——旧 AND/BIC 掩码忽略 U 会把
     * EOR 误判为 AND。clang 编码基准（tests/simd_logical_w16.S）：
     *   and=0x4E201C00 orr=0x4EA01C00 eor=0x6E201C00 bic=0x4E601C00
     *   orn=0x4EE01C00 bsl=0x6E601C00 bit=0x6EA01C00 bif=0x6EE01C00。
     * 语义（Unicorn oracle 逐位真值表实测，n=Vn、m=Vm、d=Vd）：
     *   BSL=(d&n)|(~d&m)  BIT=(m&n)|(~m&d)  BIF=(m&d)|(~m&n)。
     * Q=0 时高 64 位清零。 */
    DISP_44: dc_put(insn, 44);
    if ((insn & 0xBFE0FC00u) == 0x0E601C00u ||  /* BIC */
        (insn & 0xBFE0FC00u) == 0x0E201C00u ||  /* AND */
        (insn & 0xBFE0FC00u) == 0x0EA01C00u ||  /* ORR */
        (insn & 0xBFE0FC00u) == 0x0EE01C00u ||  /* ORN */
        (insn & 0xBFE0FC00u) == 0x2E201C00u ||  /* EOR */
        (insn & 0xBFE0FC00u) == 0x2E601C00u ||  /* BSL */
        (insn & 0xBFE0FC00u) == 0x2EA01C00u ||  /* BIT */
        (insn & 0xBFE0FC00u) == 0x2EE01C00u) {  /* BIF */
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
        int q = (insn >> 30) & 1;
        uint32_t masked = insn & 0xBFE0FC00u;
        int op_and = masked == 0x0E201C00u;
        int op_bic = masked == 0x0E601C00u;
        int op_orr = masked == 0x0EA01C00u;
        int op_orn = masked == 0x0EE01C00u;
        int op_eor = masked == 0x2E201C00u;
        int op_bsl = masked == 0x2E601C00u;
        int op_bit = masked == 0x2EA01C00u;
        int op_bif = masked == 0x2EE01C00u;
        int n = q ? 16 : 8;
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        for (int i = 0; i < n; i++) {
            uint8_t a = e->fregs[rn][i], b = e->fregs[rm][i], d = e->fregs[rd][i], v;
            if (op_and)      v = a & b;
            else if (op_bic) v = a & ~b;
            else if (op_orr) v = a | b;
            else if (op_orn) v = a | ~b;
            else if (op_eor) v = a ^ b;
            else if (op_bsl) v = (d & a) | (~d & b);
            else if (op_bit) v = (b & a) | (~b & d);
            else if (op_bif) v = (b & d) | (~b & a);
            else             v = 0;
            tmp[i] = v;
        }
        memcpy(e->fregs[rd], tmp, 16);
        e->pc = next; return 0;
    }
    DISP_45: dc_put(insn, 45);

    /* --- AdvSIMD TBL/TBX（表查找，r50：busybox init 实测
     * tbl v0.16b,{v4.16b,v5.16b},v1.16b=0x4E012080 clang 汇编 8 条对拍）。
     * 编码 0Q001110 00 Rm 0000 0op 0 len? 形式：门 & 0xBFE08C00==0x0E000000，
     * len=b14:13（表寄存器数=len+1），op=b12（0=TBL/1=TBX），Rn=表基址寄存器，
     * Rm=索引向量，Rd=目的。表 = 自 Vn 起连续 len+1 个寄存器的 16B 级联
     * （寄存器号 mod 32 回绕）；逐 lane 按 Vm 字节索引取表字节：
     * TBL 越界 lane 填 0，TBX 越界 lane 保留 Vd 原值；Q=0 只取/写低 8 字节 --- */
    DISP_46: dc_put(insn, 46);
    if ((insn & 0xBFE08C00u) == 0x0E000000u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
        int q = (insn >> 30) & 1;
        int len = (insn >> 13) & 3;        /* 表寄存器数 = len+1 */
        int tbx = (insn >> 12) & 1;
        int nbytes = q ? 16 : 8;
        uint8_t tab[64];
        for (int r = 0; r <= len; r++)
            memcpy(tab + r * 16, e->fregs[(rn + r) & 31], 16);
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        for (int i = 0; i < nbytes; i++) {
            unsigned idx = e->fregs[rm][i];
            tmp[i] = (idx < (unsigned)(16 * (len + 1)))
                     ? tab[idx] : (tbx ? e->fregs[rd][i] : 0);
        }
        /* D1 修复：Q=0 高 64 位清零 */
        memset(e->fregs[rd], 0, 16);
        memcpy(e->fregs[rd], tmp, nbytes);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD ZIP1/ZIP2（交错存取，波3b D10）clang 基准：
     * zip1 v2.16b,v1.16b,v0.16b=0x4E003822、zip2=0x4E007822（bit14 区分）。
     * 编码 0Q001110 size 00 Rm 001110/011110 Rn Rd：目的 lane 2e 取 Vn 第 e
     * （ZIP1）或第 half+e（ZIP2）个元素，lane 2e+1 取 Vm 同序号元素；
     * size=11（.2d）仅 Q=1，Q=0 上半清零。 --- */
    DISP_47: dc_put(insn, 47);
    {
        uint32_t zpat = insn & 0xBF20FC00u;
        int is_zip1 = (zpat == 0x0E003800u);
        int is_zip2 = (zpat == 0x0E007800u);
        int is_uzp1 = (zpat == 0x0E001800u);
        int is_uzp2 = (zpat == 0x0E005800u);
        int is_trn1 = (zpat == 0x0E002800u);
        int is_trn2 = (zpat == 0x0E006800u);
        if (is_zip1 || is_zip2 || is_uzp1 || is_uzp2 || is_trn1 || is_trn2) {
            uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
            int q = (insn >> 30) & 1;
            int lb = 1 << ((insn >> 22) & 3);     /* B/H/S/D */
            if (lb == 8 && !q) {                  /* .2d 形式仅 Q=1 合法 */
                e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
            }
            int elems = (q ? 16 : 8) / lb;
            int half = elems / 2;
            uint8_t tmp[16];
            memset(tmp, 0, 16);
            if (is_zip1 || is_zip2) {
                /* ZIP：交叉连续元素（zip1 下半、zip2 上半） */
                for (int ee = 0; ee < half; ee++) {
                    int src = ee + (is_zip2 ? half : 0);
                    memcpy(tmp + 2 * ee * lb, e->fregs[rn] + src * lb, lb);
                    memcpy(tmp + (2 * ee + 1) * lb, e->fregs[rm] + src * lb, lb);
                }
            } else if (is_uzp1 || is_uzp2) {
                /* UZP：解交叉，偶/奇 lane 分别落入目的低/高半 */
                for (int ee = 0; ee < half; ee++) {
                    int src = 2 * ee + (is_uzp2 ? 1 : 0);
                    memcpy(tmp + ee * lb, e->fregs[rn] + src * lb, lb);
                    memcpy(tmp + (half + ee) * lb, e->fregs[rm] + src * lb, lb);
                }
            } else {
                /* TRN：成对转置，偶/奇 lane 交错（trn1 偶、trn2 奇） */
                for (int ee = 0; ee < half; ee++) {
                    int src = 2 * ee + (is_trn2 ? 1 : 0);
                    memcpy(tmp + 2 * ee * lb, e->fregs[rn] + src * lb, lb);
                    memcpy(tmp + (2 * ee + 1) * lb, e->fregs[rm] + src * lb, lb);
                }
            }
            memcpy(e->fregs[rd], tmp, 16);
            e->pc = next; return 0;
        }
    }

    /* --- AdvSIMD REV16/REV32/REV64（字节序反转，波3b D10）clang 基准：
     * rev16 v1.16b,v0.16b=0x4E201801、rev32 v1.8h=0x6E600801、
     * rev64 v1.4s=0x4EA00801。编码组 bit31=0、bits28:24=01110、bit21=1、
     * bits20:16=0；op15:10=000110(REV16)/000010(REV32|64)；bit29(U)+size
     * 定形式：REV16 U=0/size=00；REV32 U=1/size<=01；REV64 U=0/size<=10。
     * 语义：block=kind/8 字节内反转 nelem=block/esz 个 esz 位元素（size 为
     * 源元素宽度）；非法组合显式拒绝（不放宽接受）。Q=0 只处理低 8 字节且
     * 上半清零。 --- */
    DISP_48: dc_put(insn, 48);
    if (((insn >> 31) & 1) == 0 && ((insn >> 24) & 0x1F) == 0x0E &&
        ((insn >> 21) & 1) == 1 && ((insn >> 16) & 0x1F) == 0 &&
        (((insn >> 10) & 0x3F) == 0x06 || ((insn >> 10) & 0x3F) == 0x02)) {
        uint32_t op = (insn >> 10) & 0x3F;
        int q = (insn >> 30) & 1, u = (insn >> 29) & 1;
        int size = (insn >> 22) & 3;
        int block, esz;
        if (op == 0x06) {                         /* REV16 */
            if (u || size != 0) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
            block = 2; esz = 1;
        } else if (u) {                           /* REV32 */
            if (size > 1) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
            block = 4; esz = size == 0 ? 1 : 2;
        } else {                                  /* REV64 */
            if (size > 2) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
            block = 8; esz = 1 << size;
        }
        uint32_t rn = fld(insn, 9, 5), rd = insn & 31;
        int n = q ? 16 : 8;
        int nelem = block / esz;
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        for (int blk = 0; blk < n; blk += block) {
            for (int ee = 0; ee < nelem; ee++)
                memcpy(tmp + blk + (nelem - 1 - ee) * esz,
                       e->fregs[rn] + blk + ee * esz, esz);
        }
        memset(e->fregs[rd], 0, 16);
        memcpy(e->fregs[rd], tmp, n);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD ADD/SUB/MUL（向量逐 lane，波3b D10）clang 基准：
     * add v2.16b,v1.16b,v0.16b=0x4E208422、sub=0x6E208422、mul=0x4E209C22。
     * 编码 0QU001110 size 1 Rm 100001(ADD/SUB)/100111(MUL) 10 Rn Rd；
     * U=b29 选 SUB/ADD（MUL 恒 U=0），size=b23:22。结果按 lane 截断到
     * size 宽度；Q=0 高 64 位清零。.2d 仅 Q=1（ADD/SUB），MUL 无 .2d。 --- */
    DISP_49: dc_put(insn, 49);
    if ((insn & 0x9F20FC00u) == 0x0E208400u ||
        (insn & 0x9F20FC00u) == 0x0E209C00u) {
        int is_mul = (insn & 0x00001000u) != 0;   /* op bit12=1 → MUL */
        int u = (insn >> 29) & 1;
        int q = (insn >> 30) & 1;
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
        int lb = 1 << ((insn >> 22) & 3);
        if (lb == 8 && (is_mul || !q)) {          /* .2d 仅 Q=1，且无 MUL */
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        int nlanes = (q ? 16 : 8) / lb;
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        for (int i = 0; i < nlanes; i++) {
            uint64_t a = 0, b = 0;
            memcpy(&a, e->fregs[rn] + i * lb, lb);
            memcpy(&b, e->fregs[rm] + i * lb, lb);
            uint64_t r = is_mul ? a * b : u ? a - b : a + b;
            memcpy(tmp + i * lb, &r, lb);         /* 小端截断写入 */
        }
        memset(e->fregs[rd], 0, 16);
        memcpy(e->fregs[rd], tmp, q ? 16 : 8);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD SSHL/USHL（向量按 lane 寄存器移位，r50/r53：busybox init 实测
     * sshl v0.16b,v0.16b,v2.16b=0x4E224400 clang 汇编 5 条对拍）。
     * 编码 0QU001110 size 1 Rm 010001 Rn Rd：门 & 0x9F20FC00==0x0E204400，
     * U=b29 选无/有符号，size=b23:22。D11 修复：按 size 元素宽度整体移位
     * （非逐字节），移位量取 Vm 对应元素最低有效字节的 int8 值：
     * m≥0 左移（m≥元素位宽 全 0），m<0 右移（USHL 逻辑/SSHL 算术，
     * −m≥位宽 时按符号全 0/全 F）。Q=0 高 64 位清零；.2d（size=11）仅 Q=1。 */
    DISP_50: dc_put(insn, 50);
    if ((insn & 0x9F20FC00u) == 0x0E204400u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
        int q = (insn >> 30) & 1;
        int u = (insn >> 29) & 1;
        int lb = 1 << ((insn >> 22) & 3);         /* 元素字节数 B/H/S/D */
        if (lb == 8 && !q) {                      /* .2d 形式仅 Q=1 合法 */
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        int nbytes = q ? 16 : 8;
        int n = nbytes / lb;
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        for (int i = 0; i < n; i++) {
            int m = (int8_t)e->fregs[rm][i * lb];  /* 元素低字节为有符号移位量 */
            uint64_t a = 0;
            memcpy(&a, e->fregs[rn] + i * lb, lb);
            uint64_t mask = lb == 8 ? ~0ull : ((1ull << (8 * lb)) - 1);
            uint64_t r;
            if (m >= 0) {
                /* 左移按无符号元素（有符号 n<<m 为 UB，截断语义等价） */
                r = (m < 8 * lb) ? ((a << m) & mask) : 0;
            } else if (-m < 8 * lb) {
                if (u) r = (a >> -m) & mask;
                else r = ((uint64_t)(sext(a, 8 * lb) >> -m)) & mask;
            } else {
                r = (!u && ((a >> (8 * lb - 1)) & 1)) ? mask : 0;
            }
            memcpy(tmp + i * lb, &r, lb);
        }
        /* D1 修复：Q=0 高 64 位清零 */
        memset(e->fregs[rd], 0, 16);
        memcpy(e->fregs[rd], tmp, nbytes);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD USHR/SSHR（向量移位立即数，bits15:10=000001）（r49：busybox
     * init 实测 ushr v1.16b,v0.16b,#3=0x6F0D0401 clang 汇编对拍）。
     * 编码 0QU0 1111 immh:immb(8) 000001 Rn Rd：immh:immb ∈ [esz,2*esz-1]，
     * shift = 2*esz - immh:immb（esz = 8<<size）；U=1 无符号右移、U=0 算术右移；
     * Q=0 高 64 位保持。SHL（bits15:10=010101）等其余移位形式未实现 --- */
    DISP_51: dc_put(insn, 51);
    if ((insn & 0x9F80FC00u) == 0x0F000400u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
        int q = (insn >> 30) & 1;
        int u = (insn >> 29) & 1;
        /* D8 修复：esize/shift 由 immh:immb（bits22:16）最高置位译出 */
        int imm = (insn >> 16) & 0x7F;
        if (imm == 0) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int hb = 31 - __builtin_clz((unsigned)imm);
        int k = hb >= 3 ? hb - 3 : 0;
        int esz = 8 << k;                        /* 8/16/32/64 */
        int shift = 2 * esz - imm;
        if (esz == 64 && !q) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        if (shift < 1 || shift > esz) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int lb = esz / 8;
        int nlanes = (q ? 16 : 8) / lb;
        uint8_t tmp[16]; memset(tmp, 0, 16);
        for (int i = 0; i < nlanes; i++) {
            uint64_t a = 0;
            memcpy(&a, e->fregs[rn] + i * lb, lb);
            uint64_t r;
            if (shift >= 8 * lb) {
                /* esz=64 且 shift=64：逻辑右移为 0，算术右移按符号填充。
                 * 必须特判，否则宿主 a>>64 为未定义行为（波41 差分实证）。 */
                int neg = ((a >> (8 * lb - 1)) & 1) != 0;
                r = (!u && neg) ? ~0ull : 0;
            } else if (u) {
                r = a >> shift;
            } else {
                int64_t s = (int64_t)(lb == 1 ? (int8_t)a : lb == 2 ? (int16_t)a :
                             lb == 4 ? (int32_t)a : (int64_t)a);
                r = (uint64_t)(s >> shift);
            }
            for (int k = 0; k < lb; k++) tmp[i * lb + k] = (uint8_t)(r >> (8 * k));
        }
        /* D1 修复：tmp 已清零，整寄存器回写（Q=0 高 64 位清零） */
        memcpy(e->fregs[rd], tmp, 16);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD SHL（向量左移立即数，bits15:10=010101、U=0）。波20：
     * linker 符号解析通过后 init 实测 `shl v19.2d,v19.2d,#57`
     * =0x4F795673 落 EL0 undef → SIGILL kill-init。编码同 USHR 族：
     * immh:immb(bits22:16) ∈ [esz,2*esz-1]，shift = imm - esz（左移）；
     * esz 由 imm 最高置位译出；Q=0 无 .1d 形式。SLI（U=1，移位并插入）
     * 语义不同，仍不认领，避免伪装覆盖。 */
    DISP_51b: dc_put(insn, 51);
    if ((insn & 0xBF80FC00u) == 0x0F005400u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
        int q = (insn >> 30) & 1;
        int imm = (insn >> 16) & 0x7F;
        if (imm == 0) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int hb = 31 - __builtin_clz((unsigned)imm);
        int k = hb >= 3 ? hb - 3 : 0;
        int esz = 8 << k;                        /* 8/16/32/64 */
        int shift = imm - esz;
        if (esz == 64 && !q) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        if (shift < 1 || shift > esz) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int lb = esz / 8;
        int nlanes = (q ? 16 : 8) / lb;
        uint8_t tmp[16]; memset(tmp, 0, 16);
        uint64_t mask = esz == 64 ? ~0ull : ((1ull << esz) - 1);
        for (int i = 0; i < nlanes; i++) {
            uint64_t a = 0;
            memcpy(&a, e->fregs[rn] + i * lb, lb);
            uint64_t r = esz == 64 ? (a << shift) : ((a << shift) & mask);
            for (int j = 0; j < lb; j++) tmp[i * lb + j] = (uint8_t)(r >> (8 * j));
        }
        memcpy(e->fregs[rd], tmp, 16);
        e->pc = next; return 0;
    }

    DISP_52: dc_put(insn, 52);
    if ((insn & 0x1F000000u) == 0x10000000u) {
        /* --- ADR / ADRP（PC 相对页寻址） --- */
        uint64_t immlo = fld(insn, 30, 29);
        uint64_t immhi = fld(insn, 23, 5);
        int64_t imm = sext((immhi << 2) | immlo, 21);
        uint32_t rd = insn & 31;
        if ((insn >> 31) & 1) /* ADRP */
            rd_w(e, rd, ((e->pc & ~0xFFFULL) + (uint64_t)(imm << 12)));
        else                  /* ADR */
            rd_w(e, rd, (uint64_t)((int64_t)e->pc + imm));
        e->pc = next; return 0;
    }

    /* --- 位计数/字节序：CLZ/REV/RBIT（clang 实测 clz x9,x9=0xDAC01129，top11=0x6D6） --- */
    DISP_53: dc_put(insn, 53);
    if (((insn >> 21) & 0x7FF) == 0x6D6 || ((insn >> 21) & 0x7FF) == 0x2D6) {
        int op6 = (insn >> 10) & 0x3F;
        if (op6 > 4) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        uint32_t rn = fld(insn, 9, 5), rd = insn & 31;
        int w = is64 ? 64 : 32;
        uint64_t a = rd_r(e, rn) & mask, res = 0;
        if (op6 == 4) {                                  /* CLZ */
            for (int i = w - 1; i >= 0; i--) {
                if (a & (1ull << i)) break;
                res++;
            }
        } else if (op6 == 3 || (op6 == 2 && !is64)) {    /* REV：32 位时该编码落在 REV32 槽（内核 fdt_check_header 实测） */
            for (int i = 0; i < w; i += 8)
                res |= ((a >> i) & 0xFF) << (w - 8 - i);
        } else if (op6 == 2) {                           /* REV32（64 位）：两个 32 位 lane 各自字节翻转 */
            for (int lane = 0; lane < 2; lane++) {
                uint64_t x = (a >> (lane * 32)) & 0xFFFFFFFFu;
                res |= ((x & 0xFF) << 24 | (x & 0xFF00) << 8 |
                        (x & 0xFF0000) >> 8 | (x & 0xFF000000) >> 24) << (lane * 32);
            }
        } else if (op6 == 1) {                           /* REV16：16 位 lane 内两字节互换 */
            for (int lane = 0; lane < w / 16; lane++) {
                uint64_t x = (a >> (lane * 16)) & 0xFFFF;
                res |= (((x & 0xFF) << 8) | (x >> 8)) << (lane * 16);
            }
        } else if (op6 == 0) {                           /* RBIT */
            for (int i = 0; i < w; i++)
                if (a & (1ull << i)) res |= 1ull << (w - 1 - i);
        } else {
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        rd_w(e, rd, res & mask);
        e->pc = next; return 0;
    }

    /* --- 条件比较：CCMP/CCMN（clang 实测 ccmp x5,#0,#0,eq=0xFA4008A0、
     *     ccmp x5,x6,#0,eq=0xFA4600A0：bit30=CCMP/CCMN，bit11=立即数/寄存器，nzcv=bits[3:0]）
     * 组识别只锁 bits29-24=111010；bit30 是 CCMN/CCMP 操作位（内核 ccmn w11,#8,#0,eq
     * =0x3A480960，put_dec 算链），旧掩码 &0x7E 错误地要求 bit30=1 致全组 CCMN 漏匹配 --- */
    DISP_54: dc_put(insn, 54);
    if (((insn >> 24) & 0x3F) == 0x3A && (((insn >> 10) & 1) == 0)) {
        int is_n = ((insn >> 30) & 1) == 0;
        int is_imm = ((insn >> 11) & 1) == 1;
        uint32_t rm = fld(insn, 20, 16);
        uint32_t cond = (insn >> 12) & 0xF;
        uint32_t nzcv = insn & 0xF;
        uint32_t rn = fld(insn, 9, 5);
        if (!cond_ok(e->nzcv, cond)) {
            e->nzcv = nzcv;
        } else {
            uint64_t a = rd_r(e, rn) & mask;
            uint64_t b = is_imm ? fld(insn, 20, 16) : (rd_r(e, rm) & mask);
            uint64_t res;
            int carry, ovf;
            if (is_n) {   /* ADDS 语义 */
                res = a + b;
                /* 32 位时进位是 bit32（64 位加法不回绕，需显式取和的第 32 位） */
                carry = is64 ? (res < a) : (int)((res >> 32) & 1);
                ovf = ((((a ^ ~b) & (a ^ res)) >> (is64 ? 63 : 31)) & 1);
            } else {      /* SUBS 语义 */
                res = a - b;
                carry = (a >= b);
                ovf = ((((a ^ b) & (a ^ res)) >> (is64 ? 63 : 31)) & 1);
            }
            set_flags(e, res & mask, carry, ovf, is64);
        }
        e->pc = next; return 0;
    }

    /* --- 可变移位：LSLV/LSRV/ASRV/RORV（clang 实测 lsr x1,x1,x6=0x9AC62421，bits[15:10]=001001） --- */
    DISP_55: dc_put(insn, 55);
    if (((insn >> 21) & 0x7FF) == 0x4D6 || ((insn >> 21) & 0x7FF) == 0xD6) {
        if (((insn >> 10) & 0x3F) >= 8 && ((insn >> 10) & 0x3F) < 12) {
        int op = (insn >> 10) & 3;
        uint32_t rm = fld(insn, 20, 16), rn = fld(insn, 9, 5), rd = insn & 31;
        int w = is64 ? 64 : 32;
        uint64_t a = rd_r(e, rn) & mask;
        uint64_t amt = rd_r(e, rm) & (uint64_t)(w - 1);
        uint64_t res;
        switch (op) {
            case 0: res = a << amt; break;                                /* LSLV */
            case 1: res = a >> amt; break;                                /* LSRV */
            case 2: {                                                     /* ASRV */
                int64_t sa = (int64_t)(a << (64 - w)) >> (64 - w);
                res = (uint64_t)(sa >> amt);
                if (!is64) res &= 0xFFFFFFFFull;
                break;
            }
            default: res = amt ? ((a >> amt) | (a << (w - amt))) : a; break; /* RORV */
        }
        rd_w(e, rd, res & mask);
        e->pc = next; return 0;
        }
    }

    /* --- 条件选择：CSEL/CSINC/CSINV/CSNEG（含 CSET/CSETM/CINV/CNEG 别名） ---
     * 匹配位：固定 bits28-21=11010100，放开 bit31（sf）与 bits30-29（opc）。
     * clang 实测：csinv w0,w1,w2,lt=0x5A82B020、csneg w1,w1,w2,lt=0x5A82B421——
     * opc=10（bit30）表示取反类（CSINV/CSNEG），bits11-10=00 直取/01 加一；
     * 即 CSINV=取反、CSNEG=取反加一（=求负），CSEL/CSINC 不取反。
     * 内核 csinv w19,w19,wzr,ge（0x5A9FA273，put_dec 算链）实测此前漏匹配
     * （旧掩码 0x7FE00000 锁死 bit30）。bits9-8 属 Rn 字段不得参与匹配。 */
    DISP_56: dc_put(insn, 56);
    if ((insn & 0x1FE00000u) == 0x1A800000u) {
        int op = (insn >> 10) & 1;
        int inv = (insn >> 30) & 1;
        uint32_t rm = fld(insn, 20, 16), rn = fld(insn, 9, 5), rd = insn & 31;
        uint32_t cond = (insn >> 12) & 0xF;
        int taken = cond_ok(e->nzcv, cond);
        uint64_t b = rd_r(e, rm) & mask;
        uint64_t res;
        if (inv) b = (~b) & mask;        /* CSINV/CSNEG：非 taken 路径先取反 */
        if (op == 0) res = (taken ? rd_r(e, rn) : b) & mask;        /* CSEL / CSINV */
        else         res = taken ? (rd_r(e, rn) & mask) : (b + 1);  /* CSINC / CSNEG */
        rd_w(e, rd, res & mask);
        e->pc = next; return 0;
    }

    /* --- SMADDL / UMADDL / SMSUBL / UMSUBL（32×32→64 乘加，64 位结果；clang 实测
     *     smaddl x6,w20,w25,x3=0x9B390E86、umaddl x7,w20,w25,x3=0x9BB90E87；
     *     bit23=U（无符号），bit15=1 为 SUB 变体 smsubl x20,w1,w2,x3=0x9B228C34。
     *     旧实现只加不减，把 SMSUBL/UMSUBL 当 SMADDL/UMADDL 执行——波40 W 形审计
     *     Unicorn 差分命中（tools/w_signed_diff.py）。 --- */
    /* SMADDL bits23-21=001、UMADDL=101：公共部分 bits22-21=01，U=bit23
     * （旧门 (insn>>21)&7==1 只匹配 SMADDL，UMADDL 漏匹配落入 MADD 块外报非法） */
    DISP_57: dc_put(insn, 57);
    if ((insn >> 24) == 0x9B && ((insn >> 21) & 3) == 1) {
        uint32_t rm = fld(insn, 20, 16), rn = fld(insn, 9, 5), rd = insn & 31;
        uint32_t ra = fld(insn, 14, 10);
        uint64_t a = rd_r(e, rn) & 0xFFFFFFFFu, b = rd_r(e, rm) & 0xFFFFFFFFu;
        uint64_t prod = ((insn >> 23) & 1)
            ? (a * b)                                    /* UMADDL/UMSUBL */
            : (uint64_t)((int64_t)(int32_t)a * (int64_t)(int32_t)b); /* SMADDL/SMSUBL */
        uint64_t res = ((insn >> 15) & 1) ? (rd_r(e, ra) - prod)
                                          : (rd_r(e, ra) + prod);
        rd_w(e, rd, res);
        e->pc = next; return 0;
    }

    /* --- MUL / MADD / MSUB / DIV --- */
    DISP_58: dc_put(insn, 58);
    if (((insn >> 21) & 0xFF) == 0xD8) {
        uint32_t rm = fld(insn, 20, 16), rn = fld(insn, 9, 5), rd = insn & 31;
        uint32_t ra = fld(insn, 14, 10);   /* Ra=bits14-10；bit15 是 MSUB op 位 */
        if (ra == 0x1F) { /* MUL / MNEG：bit15=MSUB 且 Ra=XZR 是 MNEG 别名 */
            uint64_t res = rd_r(e, rn) * rd_r(e, rm);
            if ((insn >> 15) & 1) res = (uint64_t)(0 - res);   /* MNEG：取负 */
            rd_w(e, rd, is64 ? res : (res & 0xFFFFFFFFu));
            e->pc = next; return 0;
        }
        /* MADD/MSUB：res = Ra ± Rn*Rm（MSUB 由 bit15=1 区分，vmlinux 实测） */
        uint64_t res = rd_r(e, ra);
        if ((insn >> 15) & 1) res -= rd_r(e, rn) * rd_r(e, rm);
        else                  res += rd_r(e, rn) * rd_r(e, rm);
        rd_w(e, rd, is64 ? res : (res & 0xFFFFFFFFu));
        e->pc = next; return 0;
    }
    /* --- UMULL / SMULL（32×32→64 扩展乘；bit21=L 区分于 MADD/MSUB） --- */
    DISP_59: dc_put(insn, 59);
    if (((insn >> 24) & 0x7F) == 0x1B && ((insn >> 21) & 7) == 5) {
        uint32_t rm = fld(insn, 20, 16), rn = fld(insn, 9, 5), rd = insn & 31;
        uint64_t a = rd_r(e, rn) & 0xFFFFFFFFu, b = rd_r(e, rm) & 0xFFFFFFFFu;
        uint64_t res;
        if ((insn >> 22) & 1) res = a * b; /* UMULL */
        else res = (uint64_t)((int64_t)(int32_t)a * (int64_t)(int32_t)b); /* SMULL */
        rd_w(e, rd, res);
        e->pc = next; return 0;
    }
    /* --- UMULH / SMULH（64 位乘积高半；bits23-21=110 区分于 UMULL/SMULL） --- */
    DISP_60: dc_put(insn, 60);
    if (((insn >> 24) & 0x7F) == 0x1B && ((insn >> 21) & 7) == 6) {
        uint32_t rm = fld(insn, 20, 16), rn = fld(insn, 9, 5), rd = insn & 31;
        uint64_t a = rd_r(e, rn), b = rd_r(e, rm);
        uint64_t res;
        if ((insn >> 22) & 1) /* UMULH */
            res = (uint64_t)(((unsigned __int128)a * b) >> 64);
        else /* SMULH */
            res = (uint64_t)(((signed __int128)(int64_t)a * (int64_t)b) >> 64);
        rd_w(e, rd, res);
        e->pc = next; return 0;
    }
    DISP_61: dc_put(insn, 61);
    if (((insn >> 21) & 0xFF) == 0xD6) { /* UDIV / SDIV */
        uint32_t rm = fld(insn, 20, 16), rn = fld(insn, 9, 5), rd = insn & 31;
        uint64_t a = is64 ? rd_r(e, rn) : (rd_r(e, rn) & 0xFFFFFFFFu);
        uint64_t b = is64 ? rd_r(e, rm) : (rd_r(e, rm) & 0xFFFFFFFFu);
        int sub_op = (insn >> 10) & 3;
        uint64_t res = 0;
        if (b != 0) {
            if (sub_op == 2)      res = a / b;                          /* UDIV */
            /* SDIV：W 形必须把两个 32 位操作数**符号扩展**后再相除。
             * 波39 L4b 实测：`mov w3,#-0x7fffffff` 得 0x80000001，旧实现
             * 零扩展为 +2147483649，`sdiv w24,w3,w2` 得 +214748364（应为
             * -214748364），使 Integer.parseInt 的溢出预检 `result < multmin`
             * 首迭代即成立 → 对 "1" 抛 NumberFormatException（zygote preload
             * BouncyCastle 死因为此）。商向零截断；INT_MIN/-1 按 ARM 语义
             * 得 INT_MIN（C 中有符号除法上溢是 UB，须显式收口）。 */
            else if (sub_op == 3) {
                if (is64) {
                    int64_t ia = (int64_t)a, ib = (int64_t)b;
                    res = (ia == INT64_MIN && ib == -1)
                              ? (uint64_t)INT64_MIN : (uint64_t)(ia / ib);
                } else {
                    int32_t ia = (int32_t)a, ib = (int32_t)b;
                    int32_t q = (ia == INT32_MIN && ib == -1) ? INT32_MIN : ia / ib;
                    res = (uint64_t)(int64_t)q;
                }
            }
            else { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        }
        rd_w(e, rd, is64 ? res : (res & 0xFFFFFFFFu));
        e->pc = next; return 0;
    }

    /* --- 独占加载/存储 + LSE 原子族：LDXR/LDAXR/STXR/STLXR、CAS/CASP、LDXP/STXP ---
     * r17：casa/caspal/ldxp/stlxp 此前落入本块被当单字 LDXR/STXR 静默错执行
     * （单核不报错），致内核 cmpxchg_double_slab（deactivate_slab）永不成功空转。
     * 编码位段（capstone 对拍标定）：
     *   CAS/CASA/CASAL : sz 001000 1 R 1 Rs Rn Rt（Rt=比较/旧值出，Rs=新值）
     *   CASP/CASPA/CASPAL: sz 001000 0 R 1 Rs Rn Rt，bits15:10 固定 111111，
     *                      Rt 为比较对首寄存器（与 Rt+1 成对），Rs 为新值对首寄存器
     *   LDXP           : sz 001000 0 1 1 11111 Rt2 Rn Rt（Rt/Rt2 双目标，Rt2=bits15:10）
     *   STXP/STLXP     : sz 001000 0 0 1 Rs Rn Rt2（Rt2=bits14:10，Rs=状态） */
    DISP_62: dc_put(insn, 62);
    if (((insn >> 24) & 0x3F) == 0x08) {
        uint32_t size = (insn >> 30) & 3;
        uint32_t L = (insn >> 22) & 1;
        uint32_t bit23 = (insn >> 23) & 1, bit21 = (insn >> 21) & 1;
        uint32_t rn = fld(insn, 9, 5), rt = insn & 31;
        uint64_t addr = base_r(e, rn);
        if (bit21 && !bit23 && ((insn >> 10) & 0x3F) == 0x3F) {
            /* CASP：比较交换对（pair cmpxchg）。单核：比较后无条件视为成功。
             * 元素宽度：bit30=1 → 64 位（0x48 前缀），=0 → 32 位（0x28）。 */
            int elem = (size & 1) ? 8 : 4;
            uint64_t old0 = 0, old1 = 0, c0 = rd_r(e, fld(insn, 20, 16));
            uint64_t n0 = rd_r(e, rt), n1 = rd_r(e, rt + 1);
            if (mem_read(e, addr, elem, &old0) != 0) return -1;
            if (mem_read(e, addr + elem, elem, &old1) != 0) return -1;
            if (old0 == c0 && old1 == rd_r(e, fld(insn, 20, 16) + 1)) {
                if (mem_write(e, addr, elem, n0) != 0) return -1;
                if (mem_write(e, addr + elem, elem, n1) != 0) return -1;
            }
            rd_w(e, fld(insn, 20, 16), old0);
            rd_w(e, fld(insn, 20, 16) + 1, old1);
            e->pc = next; return 0;
        }
        if (bit21 && !bit23) {
            /* LDXP（L=1，双目标独占加载）/ STXP/STLXP（L=0，独占对存储，单核恒成功）
             * 元素宽度：size=3 → 64 位（0xC8），size=2 → 32 位（0x88）。 */
            int elem = (size & 1) ? 8 : 4;
            if (L) {
                uint64_t v0 = 0, v1 = 0;
                uint32_t rt2 = fld(insn, 14, 10);  /* Rt2=bits15:10（capstone 对拍） */
                if (mem_read(e, addr, elem, &v0) != 0) return -1;
                if (mem_read(e, addr + elem, elem, &v1) != 0) return -1;
                rd_w(e, rt, v0); rd_w(e, rt2, v1);
                excl_set(e, addr, (uint32_t)(elem * 2));
            } else {
                uint32_t rs = fld(insn, 20, 16);
                uint32_t rt2 = fld(insn, 14, 10);
                /* STXP 仅在监视器有效且与 LDXP 同地址同尺寸时成功；
                 * 失败/成功都清除监视器（ARM 本地监视器语义）。 */
                int ok = !excl_en() ||
                         (e->excl_valid &&
                          e->excl_size == (uint32_t)(elem * 2) &&
                          e->excl_addr == excl_pa(e, addr));
                if (ok) {
                    if (mem_write(e, addr, elem, rd_r(e, rt)) != 0) return -1;
                    if (mem_write(e, addr + elem, elem, rd_r(e, rt2)) != 0) return -1;
                }
                e->excl_valid = 0;
                rd_w(e, rs, ok ? 0 : 1);
            }
            e->pc = next; return 0;
        }
        if (bit21 && bit23) {
            /* CAS/CASA/CASAL：单值比较交换。Rcmp=bits20:16（比较/旧值出），
             * Rnew=bits4:0（新值源）。内核 qspinlock 快路径（casa w3,w2,[x25]）。 */
            int bytes = 1 << size;
            uint32_t rcmp = fld(insn, 20, 16), rnew = insn & 31;
            uint64_t oldv = 0, cmpv = rd_r(e, rcmp);
            if (mem_read(e, addr, bytes, &oldv) != 0) return -1;
            if (bytes < 8) { oldv &= (1ull << (8 * bytes)) - 1; cmpv &= (1ull << (8 * bytes)) - 1; }
            if (oldv == cmpv) {
                if (mem_write(e, addr, bytes, rd_r(e, rnew)) != 0) return -1;
            }
            rd_w(e, rcmp, oldv);
            e->pc = next; return 0;
        }
        int bytes = 1 << size;
        /* 同族编码中 bit23=1 的是 LDAR/STLR/LDTR 等获取/释放访存，
         * 不是独占对：必须按普通 load/store 执行（不得走监视器语义，
         * 否则 STLRB 之类会被误判独占失败而跳过，锁释放丢失）。 */
        int is_exclusive = !bit23;
        if (L) {
            uint64_t v = 0;
            if (mem_read(e, addr, bytes, &v) != 0) return -1;
            rd_w(e, rt, v);
            if (is_exclusive) excl_set(e, addr, (uint32_t)bytes);
        } else if (!is_exclusive) {
            if (mem_write(e, addr, bytes, rd_r(e, rt)) != 0) return -1;
        } else {
            uint32_t rm = fld(insn, 20, 16);
            int ok = !excl_en() ||
                     (e->excl_valid && e->excl_size == (uint32_t)bytes &&
                      e->excl_addr == excl_pa(e, addr));
            if (ok) {
                if (mem_write(e, addr, bytes, rd_r(e, rt)) != 0) return -1;
            }
            e->excl_valid = 0;
            rd_w(e, rm, ok ? 0 : 1); /* STXR 状态：0=独占成功，1=失败 */
        }
        e->pc = next; return 0;
    }
    /* 波26：LSE 原子内存操作 LDADD/LDADDA/LDADDL/LDADDAL（opc=000000）。
     * 编码 size 111000 A L 1 opc(6) Rn Rt；A=bit23、L=bit22。
     * clang 基准：ldadd x0,x1,[x2]=0xf8200041、ldaddal=0xf8e00041、
     * w 形式=0xb8200041。Rt=旧值目的，Rs=bits20:16=相加源。
     * 单核无并发竞争，语义为旧值回写 + 内存加上 Rs（模 2^size）。 */
    if (((insn >> 24) & 0x3F) == 0x38 && (insn & 0x00200000u) &&
        fld(insn, 15, 10) == 0) {
        uint32_t sz = fld(insn, 31, 30);
        if (sz < 2) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int bytes = 1 << sz;                       /* 4 或 8 */
        uint32_t rs = fld(insn, 20, 16), rt = insn & 31;
        uint32_t rn = fld(insn, 9, 5);
        uint64_t addr = base_r(e, rn);
        uint64_t oldv = 0;
        if (mem_read(e, addr, bytes, &oldv) != 0) return -1;
        uint64_t sum = oldv + rd_r(e, rs);
        if (mem_write(e, addr, bytes, sum) != 0) { e->jit_fault = 1; return -1; }
        if (rt != 31) rd_w(e, rt, oldv);           /* Rt=31 为 STADD 别名 */
        e->pc = next; return 0;
    }

    /* --- LDR / STR（无符号立即数偏移） --- */
    DISP_63: dc_put(insn, 63);
    if (((insn >> 24) & 0x3F) == 0x39) {
        uint32_t size = (insn >> 30) & 3;
        uint32_t opc = (insn >> 22) & 3;
        uint32_t rn = fld(insn, 9, 5), rt = insn & 31;
        int bytes = (size == 0) ? 1 : (size == 1) ? 2 : (size == 2) ? 4 : 8;
        uint64_t addr = base_r(e, rn) + (fld(insn, 21, 10) * (uint32_t)bytes);
        if (opc == 1) { /* LDR */
            uint64_t v = 0;
            if (mem_read(e, addr, bytes, &v) != 0) return -1;
            if (size == 2) v &= 0xFFFFFFFFu;   /* 字加载零扩展 */
            rd_w(e, rt, v);
        } else if (opc == 0) { /* STR */
            uint64_t v = rd_r(e, rt);
            if (bytes < 8) v &= (1ull << (8 * bytes)) - 1;
            if (mem_write(e, addr, bytes, v) != 0) return -1;
        } else if (opc == 2 && size == 3) {
            /* PRFM：预取提示，无缓存模型，当作空操作 */
        } else if (opc == 3 || (opc == 2 && size < 3)) {
            /* 符号扩展加载：LDRSB/LDRSH/LDRSW（内核 vsnprintf 打横幅实测
             * ldrsh x0,[x1,#3]=0x79C00C20，size=01 opc=11；opc=2 目标 32 位，
             * opc=3 目标 64 位） */
            /* 符号扩展加载：LDRSB/LDRSH/LDRSW。正确映射（capstone 实证）：
             * opc=2 → Xt（64 位符号扩展，含 LDRSW size=10；size=11 时为 PRFM），
             * opc=3 → Wt（32 位目标，高 32 位清零）。r12 原实现把两者写反，
             * 因内核 32 位读回只见低半而未暴露。 */
            uint64_t v = 0;
            if (mem_read(e, addr, bytes, &v) != 0) return -1;
            uint64_t ext;                    /* 符号扩展到 64 位 */
            if (size == 0) ext = (uint64_t)(int64_t)(int8_t)v;
            else if (size == 1) ext = (uint64_t)(int64_t)(int16_t)v;
            else ext = (uint64_t)(int64_t)(int32_t)v;
            if (opc == 3) ext &= 0xFFFFFFFFu; /* Wt 目标：高 32 位清零 */
            rd_w(e, rt, ext);
        } else {
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        e->pc = next; return 0;
    }

    /* --- LDR / STR（寄存器偏移：[Xn, Xm{, LSL #S}]，clang 实测 str x12,[x0,x10,lsl#3]=0xF82A780C、
     *     ldr x5,[x5,x6,lsl#3]=0xF86678A5、ldrb w0,[x19,x0]=0x38606A60） --- */
    /* 掩码含 V 位（bit26）排除：0x39200C00 漏 V 使 SIMD regoff（0x3C 域）被本块
     * 静默错执行成整数符号扩展加载（r44 busybox memset x0 清零根因，探针实证） */
    DISP_64: dc_put(insn, 64);
    if ((insn & 0x3D200C00u) == 0x38200800u) { /* size/opc 可变，下方分派 */
        uint32_t size = (insn >> 30) & 3;
        uint32_t opc = (insn >> 22) & 3;
        uint32_t rm = fld(insn, 20, 16);
        uint32_t option = (insn >> 13) & 7, sbit = (insn >> 12) & 1;
        uint32_t rn = fld(insn, 9, 5), rt = insn & 31;
        /* opc=3 仅 size<2 合法（ldrsb/ldrsh Wt，内核 vmstat ldrsb w0,[x3,x1]=0x38E16860 实测）；
         * opc=3,size>=2 未定义；opc=2,size=3 为 PRFM（NOP，同 r20 imm9 形式）。 */
        if (opc == 3 && size >= 2) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int bytes = (size == 0) ? 1 : (size == 1) ? 2 : (size == 2) ? 4 : 8;
        int shamt = (size == 3) ? 3 : (size == 2) ? 2 : (size == 1) ? 1 : 0;
        /* 偏移寄存器的宽度由 option 字段决定（UXTX/SXTX 为 64 位），与指令 sf
         * 无关——32 位加载（ldrb w5,[x8,x1]）若用 sf 的 mask 截断 64 位偏移
         * （tpidr=0xffff7ffffa791000），地址错位、per-cpu cmpxchg 永不收敛
         * （r24 mod_node_state 空转 10.5 亿次根因）。 */
        uint64_t off = rd_r(e, rm);
        if (option == 3) {                       /* UXTX：64 位 */
            if (sbit) off <<= shamt;
        } else if (option == 2 || option == 6) { /* UXTW / SXTW（32 位宽度） */
            off = (uint32_t)off;
            if (option == 6 && (off & 0x80000000u)) off |= ~0ull << 32; /* 符号扩展 */
            if (sbit) off <<= shamt;
        } else if (option == 7) {                /* SXTX：64 位已符号 */
            if (sbit) off <<= shamt;
        } else if (option == 0 || option == 4) { /* UXTB / SXTB */
            off = (uint8_t)off;
            if (option == 4 && (off & 0x80u)) off |= ~0ull << 8;
            if (sbit) off <<= shamt;
        } else if (option == 1 || option == 5) { /* UXTH / SXTH */
            off = (uint16_t)off;
            if (option == 5 && (off & 0x8000u)) off |= ~0ull << 16;
            if (sbit) off <<= shamt;
        } else {
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        uint64_t addr = base_r(e, rn) + off;
        if (opc == 1) { /* LDR */
            uint64_t v = 0;
            if (mem_read(e, addr, bytes, &v) != 0) return -1;
            if (size == 2) v &= 0xFFFFFFFFu;
            rd_w(e, rt, v);
        } else if (opc == 2 && size == 3) { /* PRFM：NOP（capstone 对拍 prfm pldl1keep） */
            e->pc = next; return 0;
        } else if (opc == 2 || opc == 3) { /* LDRSB/LDRSH/LDRSW：opc=2→Xt 64 位，opc=3→Wt 32 位 */
            uint64_t v = 0;
            if (mem_read(e, addr, bytes, &v) != 0) return -1;
            uint64_t ext;
            if (size == 0) ext = (uint64_t)(int64_t)(int8_t)v;
            else if (size == 1) ext = (uint64_t)(int64_t)(int16_t)v;
            else ext = (uint64_t)(int64_t)(int32_t)v;
            if (opc == 3) ext &= 0xFFFFFFFFu; /* Wt 目标：高 32 位清零 */
            rd_w(e, rt, ext);
        } else if (opc == 0) {        /* STR */
            uint64_t v = rd_r(e, rt);
            if (bytes == 4) v &= 0xFFFFFFFFu;
            if (mem_write(e, addr, bytes, v) != 0) return -1;
        }
        e->pc = next; return 0;
    }

    /* --- LDR / STR（imm9：pre/post-index 与 unscaled；mode=10 未实现） ---
     * bit21 必须为 0：bit21=1 的同域编码是 LSE 原子 LDADD/STADD 族，不得被本块吞掉（r17 教训） --- */
    DISP_65: dc_put(insn, 65);
    if (((insn >> 24) & 0x3F) == 0x38 && ((insn >> 26) & 1) == 0 && ((insn >> 21) & 1) == 0) {
        uint32_t size = (insn >> 30) & 3;
        uint32_t opc = (insn >> 22) & 3;
        uint32_t rn = fld(insn, 9, 5), rt = insn & 31;
        int64_t imm9 = sext(fld(insn, 20, 12), 9);
        uint32_t mode = (insn >> 10) & 3;    /* 00=unscaled(LDUR/STUR) 01=post 10=LDTR/STTR 11=pre */
        int bytes = (size == 0) ? 1 : (size == 1) ? 2 : (size == 2) ? 4 : 8;
        uint64_t addr = base_r(e, rn);
        if (mode == 3 || mode == 0 || mode == 2) addr += imm9; /* pre/unscaled/LDTR-STTR：基址+偏移（mode=2 无写回，r26） */
        uint64_t v = 0;
        int ok = 1;
        if (mode == 2) e->unpriv_access = 1;   /* LDTR/STTR：EL0 翻译域 */
        if (opc == 1) {
            ok = mem_read(e, addr, bytes, &v) == 0;
            if (ok && size == 2) v &= 0xFFFFFFFFu;
            if (ok) rd_w(e, rt, v);
        } else if (opc == 0) {
            v = rd_r(e, rt);
            if (bytes < 8) v &= (1ull << (8 * bytes)) - 1;
            ok = mem_write(e, addr, bytes, v) == 0;
        } else if (opc == 2 && size == 3) {
            /* PRFM（imm9）：预取提示，空操作 */
        } else if (opc == 3 || opc == 2) {
            /* 符号扩展加载 imm9 形式：LDRSB/LDRSH/LDRSW（内核 jump_label
             * jump_entry_target 实测 ldrsw x3,[x1,#4]!=0xB8405E43） */
            ok = mem_read(e, addr, bytes, &v) == 0;
            if (ok) {
                uint64_t ext;
                if (size == 0) ext = (uint64_t)(int64_t)(int8_t)v;
                else if (size == 1) ext = (uint64_t)(int64_t)(int16_t)v;
                else ext = (uint64_t)(int64_t)(int32_t)v;
                if (opc == 3) ext &= 0xFFFFFFFFu; /* Wt 目标：高 32 位清零（opc=2 Xt 保持 64 位符号扩展） */
                rd_w(e, rt, ext);
            }
        } else {
            e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1;
        }
        if (!ok) return -1;
        if (mode == 1) base_w(e, rn, base_r(e, rn) + imm9); /* post-index：写回旧基址+偏移 */
        else if (mode == 3) base_w(e, rn, addr);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD SMIN/UMAX/SMAX/UMIN（3-same opcode 01100/01101）---
     * 波24：Android init bionic 实测 `umin v0.2s,v0.2s,v1.2s`=0x2EA16C00，
     * 旧实现无此族 → EL0 undef 注入 → do_undefinstr/send_sig(SIGILL) →
     * init kill（build/w24-sigill.err 第一现场 insn=0x2ea16c00）。
     * 逐 lane 有/无符号最值：U=b29；opcode bits15:11=01100(MAX)/01101(MIN)；
     * size=b23:22（B/H/S；size=11 为 .2d，最值向量无此形式 → 显式非法）；
     * q 选 8/16 lane。clang 编码基准：
     *   umin .2s=0x2EA16C00、umax .4h=0x2E646462、smin .8b=0x0E276CC5、
     *   smax .16b=0x4E2A6528、smin .2s=0x0EB36E51。 */
    if ((insn & 0x9F20FC00u) == 0x0E206400u ||
        (insn & 0x9F20FC00u) == 0x0E206C00u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
        int q = (insn >> 30) & 1;
        int u = (insn >> 29) & 1;
        int is_min = ((insn >> 11) & 1) != 0;   /* 01101=MIN，01100=MAX */
        int lb = 1 << ((insn >> 22) & 3);
        if (lb == 8) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int nlanes = (q ? 16 : 8) / lb;
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        for (int i = 0; i < nlanes; i++) {
            uint64_t a = 0, b = 0;
            memcpy(&a, e->fregs[rn] + i * lb, lb);
            memcpy(&b, e->fregs[rm] + i * lb, lb);
            int take_b;
            if (u) {
                take_b = is_min ? (b < a) : (b > a);
            } else {
                int64_t sa = lb == 1 ? (int8_t)a : lb == 2 ? (int16_t)a
                           : lb == 4 ? (int32_t)a : (int64_t)a;
                int64_t sb = lb == 1 ? (int8_t)b : lb == 2 ? (int16_t)b
                           : lb == 4 ? (int32_t)b : (int64_t)b;
                take_b = is_min ? (sb < sa) : (sb > sa);
            }
            uint64_t r = take_b ? b : a;
            for (int k = 0; k < lb; k++)
                tmp[i * lb + k] = (uint8_t)(r >> (8 * k));
        }
        /* D1 修复：先整寄存器清零——Q=0 时 Vd 高 64 位必须写 0 */
        memset(e->fregs[rd], 0, 16);
        memcpy(e->fregs[rd], tmp, q ? 16 : 8);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD MVN/NOT（vector，2-reg misc；U=b29=1，仅 .8b/.16b）---
     * 波24 后续：init 自身 0x555565bf64（init-sys 文件偏移 0x10bf64）
     * `mvn v0.16b,v0.16b`=0x6E205800 → EL0 undef → SIGILL。
     * 与 CNT（U=0，同低 16 位 0x5800）由 b29 区分。 */
    if ((insn & 0xBFFFFC00u) == 0x2E205800u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
        int q = (insn >> 30) & 1;
        int n = q ? 16 : 8;
        uint8_t tmp[16];
        for (int i = 0; i < n; i++) tmp[i] = (uint8_t)~e->fregs[rn][i];
        memset(e->fregs[rd], 0, 16);       /* Q=0 高 64 位清零 */
        memcpy(e->fregs[rd], tmp, n);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD XTN/XTN2（vector narrowing，2-reg misc，U=0）---
     * 紧随 MVN 之后实测 `xtn v0.4h,v0.4s`=0x0E612800；Q=0=XTN 写低半并
     * 清零高半，Q=1=XTN2 写高半、低半保持不变（Unicorn 对拍）。
     * size=b23:22 为**目的** lane 宽度指数（00=B/01=H/10=S；11 未分配），
     * 源 lane 宽度=2×目的。clang 基准：xtn .8b,.8h=0x0E212800、
     * xtn2 .16b,.8h=0x4E212800、xtn .4h,.4s=0x0E612800。 */
    if ((insn & 0xBF3FFC00u) == 0x0E212800u) {
        uint32_t rd = insn & 31, rn = (insn >> 5) & 31;
        int q = (insn >> 30) & 1;
        int size = (insn >> 22) & 3;
        if (size == 3) { e->last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1; }
        int lb = 1 << size;                /* 目的 lane 字节数 */
        int slb = lb * 2;                  /* 源 lane 字节数 */
        int nlanes = 8 / lb;
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        if (q) memcpy(tmp, e->fregs[rd], 8);   /* XTN2 低半保持 */
        for (int i = 0; i < nlanes; i++) {
            uint64_t v = 0;
            memcpy(&v, e->fregs[rn] + i * slb, lb);   /* 取源 lane 低 lb 字节 */
            memcpy(tmp + (q ? 8 : 0) + i * lb, &v, lb);
        }
        memcpy(e->fregs[rd], tmp, 16);
        e->pc = next; return 0;
    }

    /* --- AdvSIMD UCVTF/SCVTF（vector，整数 lane → fp32）---
     * 波51：preloadResources→preloadDrawables 实测 libhwui SkPaint::setColor
     * 命中 `ucvtf v0.4s,v0.4s`=0x6E21D800 → EL0 undef/SIGILL。
     * clang 基准：ucvtf .4s=0x6E21D800、scvtf .4s=0x4E21D800、
     * ucvtf .2s=0x2E21D800、scvtf .2s=0x0E21D800；Q=b30 选 .4s/.2s（fp32）。
     * 语义/舍入与标量 UCVTF/SCVTF 同口径（long double 精确表示后一次性
     * 转 fp32；不精确置 IXC）。Q=0 时高 64 位清零。 */
    if ((insn & 0x9FFFFC00u) == 0x0E21D800u) {
        int q = (insn >> 30) & 1;
        int unsign = (insn >> 29) & 1;
        uint32_t rn = (insn >> 5) & 31, rd = insn & 31;
        int nlanes = q ? 4 : 2;
        uint8_t tmp[16];
        memset(tmp, 0, sizeof tmp);
        uint32_t fl = 0;
        for (int i = 0; i < nlanes; i++) {
            uint32_t s;
            memcpy(&s, e->fregs[rn] + i * 4, 4);
            long double lv = unsign ? (long double)(uint32_t)s
                                    : (long double)(int32_t)s;
            volatile float vr = (float)lv;
            if ((long double)vr != lv) fl |= ARMEMU_FPSR_IXC;
            uint32_t r = fp_f32_u32(vr);
            memcpy(tmp + i * 4, &r, 4);
        }
        memset(e->fregs[rd], 0, 16);       /* Q=0 高 64 位清零 */
        memcpy(e->fregs[rd], tmp, q ? 16 : 8);
        e->fpsr |= fl;
        e->pc = next; return 0;
    }

    if (getenv("ARMEMU_TRACE_UNDEF"))
        fprintf(stderr, "[undef] cyc=%llu pc=%llx insn=%08x tid=%llx\n",
                (unsigned long long)e->cycles, (unsigned long long)e->pc,
                insn, (unsigned long long)e->tpidr_el0);
    DISP_66: dc_put(insn, 66);
    e->last_err = ARMEMU_ERR_ILLEGAL_INSN;
    return -1;
}

int emu64_set_bug_table(emu64 *e, const uint32_t *off, const uint16_t *flags, int n) {
    if (!e || !off || !flags || n <= 0) return -1;
    uint32_t *no = (uint32_t *)malloc((size_t)n * sizeof(uint32_t));
    uint16_t *nf = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
    if (!no || !nf) { free(no); free(nf); return -1; }
    memcpy(no, off, (size_t)n * sizeof(uint32_t));
    memcpy(nf, flags, (size_t)n * sizeof(uint16_t));
    free(e->bug_off); free(e->bug_flags);
    e->bug_off = no; e->bug_flags = nf; e->nbug = n;
    return 0;
}

/* 查 pc 是否为 __bug_table 记录的陷阱点：表项存 Image 内文件偏移，
 * pc 三种形式均可命中——内核 VA（0xffff800008000000+off，内核本体链接基址）、
 * PA（0x40000000+off，idmap/stub 段）、以及文件偏移原值（测试/低端地址，
 * 真实内核 pc 恒 ≥0x40000000，不会与偏移域冲突）。命中写回 flags 返回 1。 */
static int bug_lookup(emu64 *e, uint64_t pc, uint16_t *flags) {
    for (int i = 0; i < e->nbug; i++) {
        uint64_t off = e->bug_off[i];
        if (pc == off || pc == 0xFFFF800008000000ull + off ||
            pc == 0x40000000ull + off || pc == 0xFFFFFFC008000000ull + off) {
            if (flags) *flags = e->bug_flags[i];
            return 1;
        }
    }
    return 0;
}

/* ---------- 异常进入（L2 设备模型配套） ---------- */
/* SPSR.M[3:0] 架构编码：EL0t=0b0000、EL1h=0b0101、EL2h=0b1010。此前存裸 EL
 * 号（EL1 存 1），ERET 按 M[3:2] 解码把 EL1 误判成 EL0——timer_irq 差分暴露
 * （IRQ ERET 后内核态代码一直在 EL0 跑，靠旧 semihost 无视 EL 掩盖）。 */
static uint8_t spsr_m_of(int el) {
    static const uint8_t m_tab[4] = {0, 5, 0xA, 0};
    return m_tab[el & 3];
}

static void take_exception(emu64 *e, int is_irq) {
    int cur = e->el & 3;
    e->excl_valid = 0;              /* 波32：IRQ/FIQ 入口清除独占监视器 */
    uint64_t spsr = ((uint64_t)(e->nzcv & 0xF) << 28)
                  | ((uint64_t)((e->daif & 0xF)) << 6)
                  | (uint64_t)spsr_m_of(cur);
    /* 波16 根因修复：IRQ/FIQ 进入目标 EL1，返回地址与 PSTATE 必须存入
     * **目标 EL** 的 ELR_EL1/SPSR_EL1（架构只有每 EL 一个 ELR，不存在
     * ELR_EL0）。旧码按来源 EL 写 elr_el[0]/spsr_el[0]，而内核 eret
     * （在 EL1 执行）读 elr_el[1]/spsr_el[1]，拿到的是上一次同步异常
     * （如 EL0 缺页重试）残留的陈旧 ELR → eret 落回用户态指令中段，
     * 跳过函数序言、寄存器残留，最终 SIGSEGV（init!memset 内
     * x3 残留 0x10、stp [x3,#0x20]=0x20 触发 far=0x20 致命中止）。 */
    e->elr_el[1] = e->pc;
    e->spsr_el[1] = spsr;
    /* 目标 EL 与当前相同 -> 使用 VBAR + 向量偏移；否则从目标 EL 的 VBAR 起步 */
    uint64_t base;
    /* 目标 EL 固定 EL1；向量偏移按「来源 EL」选择：
     *   当前 EL（SPx）块 = +0x200/+0x280；来自更低 EL（A64）= +0x400/+0x480。
     * 旧实现恒取 +0x280：EL0 用户态来 IRQ 时进入 el1_irq 入口而非 el0_irq，
     * 现场保存/恢复错位（Debian 用户态启动后 hrtimer softirq 访存故障实证）。 */
    uint64_t vbase = (cur >= 2) ? e->vbar_el2 : e->vbar_el1;
    if (is_irq) {
        base = vbase + ((cur == 0) ? 0x480 : 0x280);
        e->el = 1;
    } else {
        base = vbase + ((cur == 0) ? 0x400 : 0x200);
        e->el = 1;
    }
    e->pc = base;
    if (is_irq) e->daif = (uint64_t)((e->daif & 0xF) | 0x2);  /* 屏蔽 IRQ */
    else        e->daif = (uint64_t)((e->daif & 0xF) | 0x1);  /* 屏蔽 FIQ */
}

int emu64_add_mmio(emu64 *e, uint64_t start, uint64_t end,
                   armemu_mmio_rd_fn rd, armemu_mmio_wr_fn wr, void *user) {
    if (!e || e->nregions >= ARMEMU_MAX_MMIO) return -1;
    struct armemu_mmio_region_impl *r = &e->regions[e->nregions++];
    r->start = start; r->end = end; r->rd = rd; r->wr = wr; r->user = user;
    if (end > e->mmio_end_max) e->mmio_end_max = end;   /* 波36：RAM 快路径上界 */
    return 0;
}

int emu64_raise_irq(emu64 *e) { e->irq_pending = 1; return 0; }
int emu64_raise_fiq(emu64 *e) { e->fiq_pending = 1; return 0; }

/* ---- L4A-02 异常/调试注入骨架 ---- */
int emu64_raise_serror(emu64 *e) { if (!e) return -1;
    e->serror_pending = 1; e->serror_iss = 0; return 0; }
int emu64_inject_serror(emu64 *e, uint32_t iss) { if (!e) return -1;
    e->serror_pending = 1; e->serror_iss = iss; return 0; }
int emu64_raise_debug(emu64 *e, int kind, uint32_t iss) { if (!e) return -1;
    if (kind < ARMEMU_DBG_BREAKPOINT || kind > ARMEMU_DBG_SOFTSTEP) return -1;
    e->debug_kind = kind; e->debug_iss = iss; return 0; }
int     emu64_set_mdscr_el1(emu64 *e, uint64_t v) { if (!e) return -1;
    e->mdscr_el1 = v; return 0; }
uint64_t emu64_get_mdscr_el1(const emu64 *e) { return e ? e->mdscr_el1 : 0; }
uint64_t emu64_esr_el1(const emu64 *e) { return e ? e->esr_el1 : 0; }
uint64_t emu64_elr_el1(const emu64 *e) { return e ? e->elr_el[1] : 0; }
uint64_t emu64_far_el1(const emu64 *e) { return e ? e->far_el1 : 0; }
uint64_t emu64_spsr_el1(const emu64 *e) { return e ? e->spsr_el[1] : 0; }
uint64_t emu64_par_el1(const emu64 *e) { return e ? e->par_el1 : 0; }
uint32_t emu64_el(const emu64 *e) { return e ? (uint32_t)(e->el & 3) : 0; }

uint64_t emu64_cycles(const emu64 *e) { return e->cycles; }
uint32_t emu64_daif(const emu64 *e) { return (uint32_t)(e->daif & 0xF); }
void emu64_set_step_hook(emu64 *e, void (*fn)(void *user), void *user) {
    e->step_hook = fn; e->step_hook_user = user;
}
void emu64_set_mem_hook(emu64 *e, armemu_mem_hook_fn fn, void *user) {
    e->mem_hook = fn; e->mem_hook_user = user;
}

int armemu_dbg_walk_dump(emu64 *e, uint64_t va, uint64_t desc[4]) {
    for (int i = 0; i < 4; i++) desc[i] = 0;
    struct mmu_walk_info wi;
    uint64_t tbl[4];
    int ntbl = 0;
    if (mmu_walk_full(e, va, &wi, tbl, &ntbl, 4) != 0) return -1;
    /* 重新逐级读取原始描述符供诊断打印（leaf/块描述符一并在末级）。 */
    uint64_t table = (wi.use_hi ? e->ttbr1_el1 : e->ttbr0_el1) & 0xFFFFFFFFF000ull;
    uint64_t t0sz = e->tcr_el1 & 0x3f;
    uint64_t t1sz = (e->tcr_el1 >> 16) & 0x3f;
    int top = (t0sz && t1sz) ? mmu_top_level(e->tcr_el1, wi.use_hi) : 0;
    uint64_t v = va;
    if (mmu_regime_tbi(e, va))
        v = ((va >> 55) & 1) ? (va | 0xFF80000000000000ull)
                             : (va & 0x00FFFFFFFFFFFFFFull);
    static const int shifts[4] = {39, 30, 21, 12};
    for (int lvl = top; lvl < 4; lvl++) {
        if (pa_read64(e, table + ((v >> shifts[lvl]) & 0x1FF) * 8, &desc[lvl]))
            return -1;
        if (!(desc[lvl] & 1)) return -1;
        if (lvl == 3 || !(desc[lvl] & 2)) return 0;
        table = desc[lvl] & 0x0000FFFFFFFFF000ull;
    }
    return 0;
}

/* 对外运行接口 */
int emu64_run(emu64 *e, uint64_t entry, uint64_t max_insns) {
    e->pc = entry;
    e->halted = 0;
    e->last_err = ARMEMU_OK;
    if (!g_st.init) st_probe_init();
    wp_cfg_once();   /* 波32：允许 armemu_watch_reset() 后重读 env 配置 */
    tp_cfg();        /* 波33：按 execve 路径追踪服务 syscall */
    sig_cfg();       /* 波33：致命信号/退出码日志 */
    base_cfg();      /* 波33：ELF 装载基址跟踪 */
    vh_cfg();        /* 波47：寄存器写历史（默认关闭） */
    sw_cfg();        /* 波47：按值监视存储（默认关闭） */
    tlb_diag_cfg();  /* 波47：ARMEMU_TLB_OFF 诊断开关 */
    g_st_active = g_st.on;
    g_st_svc_active = g_st.svc;
    /* 波5/6 JIT 切换点：开关在本次时间片内采样一次；默认关闭时仅一次分支。 */
    int jit_on = emu64_jit_enabled(e);
    uint64_t i = 0;
    while (i < max_insns) {
        if (e->halted) { st_probe_dump_coverage(); armemu_watch_dump(e); return 0; }  /* SYS_EXIT 停机 */
        /* 波32：watchpoint 命中异常值并请求停止——冻结第一现场后退出。 */
        if (g_wp_stop_flag) {
            fprintf(stderr, "[watch] STOP on anomaly cyc=%llu pc=%llx\n",
                    (unsigned long long)e->cycles, (unsigned long long)e->pc);
            armemu_watch_report_stop(e);
            st_probe_dump_coverage();
            armemu_watch_dump(e);
            return -1;
        }
        /* 时间片尾段（剩余预算 ≤ 单次派发最大链长）切回解释器逐条执行：
         * 块级派发只能整块退役，尾部若仍走 JIT 会越过 max_insns 边界，
         * 使同一预算下的快照与解释器基线不一致。JIT_CHAIN_BUDGET 个出口
         * 每口最多 JIT_INSN_MAX 条，故以此为守卫上界。 */
        if (jit_on && (max_insns - i) >
            (uint64_t)JIT_CHAIN_BUDGET * (uint64_t)JIT_INSN_MAX &&
            !(e->serror_pending | e->debug_kind | e->fiq_pending | e->irq_pending)) {
            void *ent = armemu_jit_lookup(e, e->pc, (uint32_t)(e->el & 3),
                                          (uint32_t)(e->daif & 0xF), e->nzcv);
            if (ent) {
                e->jit_chain_count = 0;
                e->jit_budget = JIT_CHAIN_BUDGET;
                e->jit_fault = 0;
                e->jit_smc = 0;
                e->jit_last_exit = -1;
                e->unpriv_access = 0;
                jit_call(e, (uint8_t *)ent);
                if (e->jit_fault) {
                    /* 访存 helper 已在出块前写好精确 pc，并只累计已退役前缀 */
                    if (e->exc_injected) {
                        e->exc_injected = 0;
                        if (e->step_hook) e->step_hook(e->step_hook_user);
                        continue;
                    }
                    if ((e->el & 3) == 0 && e->last_err == ARMEMU_ERR_ILLEGAL_INSN &&
                        (e->cur_insn & 0xFFE0001Fu) != 0xD4200000u) {
                        e->last_err = ARMEMU_ERR_NONE;
                        st_undef_note(e);
                        take_sync_exception(e, ARMEMU_EC_UNDEF,
                                            e->cur_insn & 0x1FFFFFFu, e->pc, 1);
                        /* r24b：与中止路径一致，注入后立刻回调取证 hook——
                         * 否则探针只能看到异常向量执行后的状态，cur_insn 已被
                         * 内核向量首指令覆盖，丢失故障编码（波23 SIGILL 教训）。 */
                        if (e->step_hook) e->step_hook(e->step_hook_user);
                        continue;
                    }
                    st_exit_ring_dump(e, "fatal-jit", 0);
                    st_probe_dump_coverage();
                    armemu_watch_dump(e);
                    return -1;
                }
                e->cycles += e->jit_chain_count;
                e->cntvct_el0 = e->cntpct_el0 = e->cycles;
                if (e->step_hook)
                    for (uint32_t k = 0; k < e->jit_chain_count; k++)
                        e->step_hook(e->step_hook_user);
                jit_link_last(e);
                i += e->jit_chain_count;
                continue;
            }
        }
        if (step(e) != 0) {
            /* r26：EL0 同步异常已注入（pc 已指向异常向量）→ 从向量续跑。
             * r48：续跑前补调 step_hook——否则取证探针在向量入口
             * （elr/far/esr 已写好、内核 mrs 之前）永远看不到中止事件。 */
            if (e->exc_injected) {
                e->exc_injected = 0;
                if (e->step_hook) e->step_hook(e->step_hook_user);
                i++;                         /* 基线 for 循环语义：异常注入计入预算 */
                continue;
            }
            /* L4A-02：EL0 执行未实现编码 → 注入 EL1 Undefined Instruction
             * 异常（EC=0x00, IL=1, ISS=指令编码），内核可走
             * do_undefinstr/send_sig(SIGILL)。BRK 不是未定义指令，保留旧
             * BUG/WARN 分流语义；EL1+ 非法编码仍按 fatal 停机处理。 */
            if ((e->el & 3) == 0 && e->last_err == ARMEMU_ERR_ILLEGAL_INSN &&
                (e->cur_insn & 0xFFE0001Fu) != 0xD4200000u) {
                e->last_err = ARMEMU_ERR_NONE;   /* 已转为异常，非模拟器错误 */
                st_undef_note(e);
                if (armemu_diag_on()) {
                    static int n_undef = 0;
                    if (n_undef < 64)
                        fprintf(stderr,
                                "[undef %d] pc=%llx insn=%08x tid=%llx "
                                "cyc=%llu\n",
                                n_undef, (unsigned long long)e->pc,
                                e->cur_insn,
                                (unsigned long long)e->tpidr_el0,
                                (unsigned long long)e->cycles);
                    n_undef++;
                }
                take_sync_exception(e, ARMEMU_EC_UNDEF,
                                    e->cur_insn & 0x1FFFFFFu, e->pc, 1);
                /* r24b：注入后立即回调，保留 ELR/ESR/cur_insn 第一现场 */
                if (e->step_hook) e->step_hook(e->step_hook_user);
                i++;                             /* 同上：异常注入计入预算 */
                continue;
            }
            if (armemu_diag_on())
                fprintf(stderr, "[fatal illegal] el=%d pc=%llx insn=%08x err=%d\n",
                        e->el & 3, (unsigned long long)e->pc, e->cur_insn,
                        e->last_err);
            st_exit_ring_dump(e, "fatal-illegal", 0);
            st_probe_dump_coverage();
            armemu_watch_dump(e);
            return -1;
        }
        e->cycles++;
        /* 架构计数器随执行推进：内核 __delay/udelay 空转轮询 cntvct_el0，
         * 计数值恒 0 会使延迟循环永不退出（r12 卡点实测） */
        e->cntvct_el0 = e->cntpct_el0 = e->cycles;
        if (e->step_hook) e->step_hook(e->step_hook_user);
        /* L4A-02：异步异常在指令边界采样。SError 由 DAIF.A(bit2) 屏蔽，
         * debug 异常由 DAIF.D(bit3) 屏蔽；被屏蔽时保持 pending 等待解除。
         * 波5 JIT-01：无 pending 时一次组合判断跳过全部采样分支。 */
        if (e->serror_pending | e->debug_kind | e->fiq_pending | e->irq_pending) {
            if (e->serror_pending && !((e->daif & 0xF) & 0x4)) {
                uint32_t iss = e->serror_iss;
                e->serror_pending = 0;
                take_async_serror(e, iss);
                i++;                         /* 投递消费一步预算（与基线 for 自增一致） */
                continue;
            }
            if (e->debug_kind && !((e->daif & 0xF) & 0x8)) {
                int kind = e->debug_kind;
                uint32_t iss = e->debug_iss;
                e->debug_kind = 0;
                take_debug_exception(e, kind, iss);
                i++;
                continue;
            }
            /* 中断采样：pending 且未被 DAIF 屏蔽则进入 EL1 IRQ 向量 */
            if (e->fiq_pending && !((e->daif & 0xF) & 0x1)) {
                e->fiq_pending = 0; take_exception(e, 0);
            } else if (e->irq_pending && !((e->daif & 0xF) & 0x2)) {
                e->irq_pending = 0; take_exception(e, 1);
            }
        }
        i++;
    }
    st_probe_dump_coverage();
    armemu_watch_dump(e);
    return 1;                                  /* 时间片耗尽 */
}
