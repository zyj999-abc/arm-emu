/* tcg_proto.h — A 线翻译层原型：公共结构与 API（自包含，不依赖主 core） */
#ifndef TCG_PROTO_H
#define TCG_PROTO_H

#include <stdint.h>
#include <stddef.h>

#define TCG_MAX_TB        8192
#define TCG_JMP_CACHE     1024
#define TCG_MAX_TB_INSNS  64
#define TCG_MAX_EXITS_TB  8
#define TCG_MAX_EXITS     (TCG_MAX_TB * 2)
#define TCG_CODE_CAP      (1u << 20)
#define TCG_MEMSZ         (1u << 20)

/* 最近一次置标志运算的类型（懒 V 重算用） */
enum { CC_NONE = 0, CC_ADD = 1, CC_SUB = 2 };

typedef struct TB TB;

typedef struct exit_rec {
    TB      *tb;
    uint64_t target;      /* 静态目标 guest pc（dyn=1 时无意义） */
    uint8_t *stub;        /* 桩起始（静态桩的第一条 pc 写入） */
    uint8_t *patch_at;    /* jmp rel32 的 rel 字段地址 */
    int      dyn;         /* 1 = 动态目标（ret/br），不可直链 */
    int      patched;
} exit_rec;

struct TB {
    uint64_t guest_pc;
    int      n_insn;      /* TB 内 guest 指令数（fallback 时按 1 计） */
    uint8_t *host;        /* 入口（含 prologue，3 字节） */
    int      fallback;    /* 首指令不被翻译层支持 → 走解释器 */
    int      exit_base;   /* 在 exits[] 的起始下标 */
    int      n_exits;
};

typedef struct tcg_cpu {
    /* —— guest 架构状态（解释/翻译共用） —— */
    uint64_t x[32];
    uint64_t pc;
    uint64_t sp;
    uint32_t nzcv;                 /* 解释器视图（4 位打包） */
    uint8_t  fN, fZ, fC;           /* 翻译层物化的 N/Z/C 位 */
    uint64_t cc_a, cc_b;           /* 最近置标志运算的操作数（懒 V） */
    uint8_t  cc_op, cc_wide;
    uint8_t *mem;
    size_t   memsz;
    int      halted;
    int      last_err;             /* 0=正常 1=非法指令 */

    /* —— 翻译层控制 —— */
    int      jit_on;               /* 0 = 纯解释器（对拍基线） */
    int      tb_insn_limit;        /* >0 时强制 TB ≤ limit 条（差分追踪） */
    int      no_link;              /* 1 = 禁用直链补丁（差分追踪用） */
    int      last_exit;            /* 执行链最后经过的出口号 */
    uint64_t insns;                /* 已执行指令数（解释器路径维护） */
    uint64_t n_translate;          /* 统计：实际翻译次数 */
    uint64_t n_linked;             /* 统计：直链补丁数 */

    /* —— JIT 内部 —— */
    void    *code;                 /* 可执行缓冲 */
    size_t   code_len;
    TB      *tbs[TCG_MAX_TB];
    int      ntbs;
    TB      *cache[TCG_JMP_CACHE]; /* 直接映射 jmp_cache */
    void    *ret_tramp;            /* code[0] 处的 ret 桩 */
    exit_rec exits[TCG_MAX_EXITS];
    int      n_exit_recs;

    /* 条件分支 taken 出口的带外桩（块体发射完后统一追加） */
    struct {
        uint8_t *jcc_patch;   /* jcc rel32 的 rel 字段地址 */
        uint64_t target;      /* taken 目标 guest pc */
    } pend[256];
    int      n_pend;
} tcg_cpu;

/* tcg_core.c */
tcg_cpu *tcg_cpu_new(void);
void     tcg_cpu_free(tcg_cpu *c);
void     tcg_load_bin(tcg_cpu *c, const uint8_t *bin, size_t len, uint64_t addr);
int      mini_step(tcg_cpu *c);                 /* 解释器单步，0=正常 */
int      mini_run(tcg_cpu *c, uint64_t entry, uint64_t max_insns);
int      cond_ok(uint32_t nzcv, uint32_t cond); /* 与 core/arm64.c 同语义 */
uint32_t tcg_nzcv(const tcg_cpu *c);            /* 翻译层懒标志物化为 nzcv */

/* —— host 代码调用的运行时 helpers（标准 C ABI） —— */
uint64_t tcg_ld(tcg_cpu *c, uint64_t addr, int bytes);
void     tcg_st(tcg_cpu *c, uint64_t addr, uint64_t val, int bytes);
void     tcg_svc(tcg_cpu *c, int num);
int      tcg_cond(tcg_cpu *c, int cond);
void     tcg_movz(tcg_cpu *c, int rt, int imm, int hw);
void     tcg_movk(tcg_cpu *c, int rt, int imm, int hw);

/* tcg_jit.c */
int      tcg_jit_init(tcg_cpu *c);              /* 分配代码缓冲 */
void     tcg_jit_free(tcg_cpu *c);
int      tcg_run(tcg_cpu *c, uint64_t entry, uint64_t max_insns); /* 返回同 emu64_run */

#endif
