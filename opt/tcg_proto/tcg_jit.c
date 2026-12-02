/* tcg_jit.c — A 线翻译层原型：解码→x86_64 发射→TB 缓存→直接块链接
 *
 * 执行骨架：TB 以函数形态被调用（ctx 经 rdi 进入，驻留 rbx），
 * 出口桩为 `mov [rbx+pc], target; mov [rbx+last_exit], idx; jmp ret_tramp`。
 * 直链时把桩里的 jmp rel32 回写为 `jmp 下一 TB(host+3)`，控制流不再回 dispatch。
 */
#include "tcg_proto.h"
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <unistd.h>
#include <sys/mman.h>

/* ---------------- 代码缓冲与发射器 ---------------- */

static void clear_cache(void *p, size_t n) { __builtin___clear_cache(p, (char *)p + n); }

typedef struct { uint8_t *b; size_t n, cap; } emit;

static void e8(emit *e, uint8_t x)  { assert(e->n + 1 <= e->cap); e->b[e->n++] = x; }
static void e32(emit *e, uint32_t x){ assert(e->n + 4 <= e->cap); memcpy(e->b + e->n, &x, 4); e->n += 4; }

/* mov dword [rbx+disp32], imm32 */
static void e_mov_ctx_imm32(emit *e, int disp, uint32_t imm) {
    e8(e, 0xC7); e8(e, 0x83); e32(e, (uint32_t)disp); e32(e, imm);
}
/* mov r64, [rbx+disp32]（r64=0 表示 rax） */
static void e_ld_ctx(emit *e, int rcode, int disp) {
    e8(e, 0x48); e8(e, 0x8B); e8(e, 0x83 | (rcode << 3)); e32(e, (uint32_t)disp);
}
static void e_st_ctx(emit *e, int rcode, int disp) {
    e8(e, 0x48); e8(e, 0x89); e8(e, 0x83 | (rcode << 3)); e32(e, (uint32_t)disp);
}
/* op rax, rcx（0x01 add / 0x29 sub / 0x21 and / 0x09 or / 0x31 xor，64 位） */
static void e_op_rr(emit *e, uint8_t op) {
    e8(e, 0x48); e8(e, op); e8(e, 0xC8);
}
/* movabs r10, imm64; call r10 */
static void e_call_abs(emit *e, void *fn) {
    e8(e, 0x49); e8(e, 0xBA);                       /* movabs r10, imm64 */
    uint64_t a = (uint64_t)fn; memcpy(e->b + e->n, &a, 8); e->n += 8;
    e8(e, 0x41); e8(e, 0xFF); e8(e, 0xD2);          /* call r10 */
}
/* setCC byte [rbx+disp] */
static void e_setcc_ctx(emit *e, uint8_t cc, int disp) {
    e8(e, 0x0F); e8(e, cc); e8(e, 0x83); e32(e, (uint32_t)disp);
}

/* ---------------- 偏移与编码常量 ---------------- */

#define OFF(field)    ((int)__builtin_offsetof(tcg_cpu, field))
#define OFFX(r)       ((int)__builtin_offsetof(tcg_cpu, x) + 8 * (r))

enum { SETS = 0x98, SETE = 0x94, SETC = 0x92, SETAE = 0x93, JNE = 0x85, JE = 0x84 };

/* ---------------- 翻译 ---------------- */

/* 出口桩：静态目标写死 pc；动态目标假设 pc 已在 rax */
static int emit_exit(tcg_cpu *c, TB *tb, emit *e, uint64_t target, int dyn) {
    if (c->n_exit_recs >= TCG_MAX_EXITS) return -1;
    int idx = c->n_exit_recs++;
    exit_rec *er = &c->exits[idx];
    er->tb = tb; er->target = target; er->dyn = dyn; er->patched = 0;
    if (!dyn) { er->stub = e->b + e->n; e_mov_ctx_imm32(e, OFF(pc), (uint32_t)target); }
    else er->stub = NULL;
    e_mov_ctx_imm32(e, OFF(last_exit), (uint32_t)idx);
    e8(e, 0xE9);                                     /* jmp rel32（可回写） */
    er->patch_at = e->b + e->n;                      /* rel32 字段地址 */
    int32_t rel = (int32_t)((uint8_t *)c->ret_tramp - (er->patch_at + 4));
    memcpy(e->b + e->n, &rel, 4); e->n += 4;
    tb->n_exits++;
    return idx;
}

/* 载入操作数2（寄存器带 lsl shift，或立即数）到 rcx */
static void e_load_op2(emit *e, uint32_t rm, uint32_t sh) {
    if (rm == 31) { e8(e, 0x48); e8(e, 0x31); e8(e, 0xC9); return; } /* xor rcx,rcx */
    e_ld_ctx(e, 1, OFFX(rm));                        /* mov rcx, [rbx+..] */
    if (sh) { e8(e, 0x48); e8(e, 0xC1); e8(e, 0xE1); e8(e, (uint8_t)sh); }
}

/* 置标志收尾：N/Z/C 物化 + 懒 V 操作数记录（sub 需取反 CF：AArch64 C=NOT 借位） */
static void e_flags_common(emit *e, int is64, uint8_t cc_op) {
    e_setcc_ctx(e, SETS, OFF(fN));
    e_setcc_ctx(e, SETE, OFF(fZ));
    e_setcc_ctx(e, cc_op == CC_SUB ? SETAE : SETC, OFF(fC));
    e_st_ctx(e, 0, OFF(cc_a));                       /* cc_a = rax */
    e_st_ctx(e, 1, OFF(cc_b));                       /* cc_b = rcx */
    e8(e, 0xC6); e8(e, 0x83); e32(e, OFF(cc_op)); e8(e, cc_op);
    e8(e, 0xC6); e8(e, 0x83); e32(e, OFF(cc_wide)); e8(e, (uint8_t)is64);
}

/* 访存公共序：地址入 rax → 写恢复点(next) → 调 helper → 失效检查 */
static void e_memop(emit *e, tcg_cpu *c, int is_load, int bytes,
                    uint32_t rt, uint32_t rn, uint32_t uimm, uint64_t next) {
    if (rn == 31) { e8(e, 0x48); e8(e, 0x31); e8(e, 0xC0); }       /* xor rax,rax */
    else          e_ld_ctx(e, 0, OFFX(rn));
    if (uimm) { e8(e, 0x48); e8(e, 0x05); e32(e, uimm); }          /* add rax, uimm */
    e_mov_ctx_imm32(e, OFF(pc), (uint32_t)next);                   /* �确 PC 恢复点 */
    e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);                         /* mov rdi, rbx */
    e8(e, 0x48); e8(e, 0x89); e8(e, 0xC6);                         /* mov rsi, rax (addr) */
    if (is_load) {
        e8(e, 0xBA); e32(e, (uint32_t)bytes);                      /* mov edx, bytes */
        e_call_abs(e, (void *)tcg_ld);
        e_st_ctx(e, 0, OFFX(rt));                                  /* x[rt] = rax */
    } else {
        if (rt == 31) { e8(e, 0x31); e8(e, 0xD2); }                /* xor edx,edx */
        else { e8(e, 0x48); e8(e, 0x8B); e8(e, 0x93); e32(e, OFFX(rt)); } /* mov rdx,[x_rt] */
        e8(e, 0xB9); e32(e, (uint32_t)bytes);                      /* mov ecx, bytes */
        e_call_abs(e, (void *)tcg_st);
    }
    /* 失效检查：if (halted) ret */
    e8(e, 0x80); e8(e, 0xBB); e32(e, OFF(halted)); e8(e, 0x00);    /* cmp byte [rbx+halted],0 */
    e8(e, 0x74); e8(e, 0x01);                                      /* je +1（跳过 ret） */
    e8(e, 0xC3);                                                   /* ret（halted 出口） */
    (void)c;
}

/* 单条 guest 指令发射。返回：0 继续块内 / 1 结束块 / -1 不支持 */
static int emit_insn(tcg_cpu *c, TB *tb, emit *e, uint64_t pc, uint32_t insn, uint64_t next) {
    uint32_t sf = (insn >> 31) & 1, rd, rn, rm, imm, sh;
    (void)sf;
    /* movz/movk（hw=0 的 movz 内联，其余走 helper） */
    if ((insn & 0x1F800000) == 0x12800000 || (insn & 0x1F800000) == 0x14800000) {
        imm = (insn >> 5) & 0xFFFF; sh = (insn >> 21) & 3; rd = insn & 31;
        int is_k = ((insn & 0x1F800000) == 0x14800000);
        if (!is_k) {
            /* movz 是 64 位寄存器写：低半字写入 + 高位清零（先写 imm 再清高 48 位） */
            if (sh == 0) {
                e_mov_ctx_imm32(e, OFFX(rd), imm);
                e_mov_ctx_imm32(e, OFFX(rd) + 4, 0);
            } else {
                e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);               /* mov rdi,rbx */
                e8(e, 0xBE); e32(e, rd);                              /* mov esi, rd */
                e8(e, 0xBA); e32(e, imm);                             /* mov edx, imm */
                e8(e, 0xB9); e32(e, sh);                              /* mov ecx, hw */
                e_call_abs(e, (void *)tcg_movz);
            }
            return 0;
        }
        e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);                   /* mov rdi,rbx */
        e8(e, 0xBE); e32(e, rd);                                  /* mov esi, rd */
        e8(e, 0xBA); e32(e, imm);                                 /* mov edx, imm */
        e8(e, 0xB9); e32(e, sh);                                  /* mov ecx, hw */
        e_call_abs(e, is_k ? (void *)tcg_movk : (void *)tcg_movz);
        return 0;
    }
    /* add/sub(imm)：0x11000000 组 */
    if ((insn & 0x1F000000) == 0x11000000) {
        if (!sf) return -1;
        int set = (insn >> 29) & 1, sub = (insn >> 30) & 1;
        imm = (insn >> 10) & 0xFFF; rd = insn & 31; rn = (insn >> 5) & 31;
        if (rn == 31) { e8(e, 0x48); e8(e, 0x31); e8(e, 0xC0); }
        else e_ld_ctx(e, 0, OFFX(rn));
        if (sub) { e8(e, 0x48); e8(e, 0x2D); e32(e, imm); }       /* sub rax, imm */
        else     { e8(e, 0x48); e8(e, 0x05); e32(e, imm); }       /* add rax, imm */
        if (set) {
            e8(e, 0xB9); e32(e, imm);                             /* mov ecx, imm（懒 V 操作数） */
            e_flags_common(e, 1, sub ? CC_SUB : CC_ADD);
            if (rd != 31) e_st_ctx(e, 0, OFFX(rd));
        } else if (rd != 31) e_st_ctx(e, 0, OFFX(rd));
        return 0;
    }
    /* add/sub(reg)：0x0B000000 组 */
    if ((insn & 0x1F000000) == 0x0B000000) {
        if (!sf) return -1;
        int set = (insn >> 29) & 1, sub = (insn >> 30) & 1;
        rm = (insn >> 16) & 31; sh = (insn >> 10) & 63; rd = insn & 31; rn = (insn >> 5) & 31;
        if ((insn >> 21) & 1) return -1;                          /* 扩展寄存器形式不支持 */
        if (rn == 31) { e8(e, 0x48); e8(e, 0x31); e8(e, 0xC0); }
        else e_ld_ctx(e, 0, OFFX(rn));
        e_load_op2(e, rm, sh);
        e_op_rr(e, sub ? 0x29 : 0x01);
        if (set) {
            e_flags_common(e, 1, sub ? CC_SUB : CC_ADD);
            if (rd != 31) e_st_ctx(e, 0, OFFX(rd));
        } else if (rd != 31) e_st_ctx(e, 0, OFFX(rd));
        return 0;
    }
    /* 逻辑(reg)：0x0A000000 组 and/orr/eor（ands→helper? 本原型 ands 走解释器） */
    if ((insn & 0x1F000000) == 0x0A000000) {
        if (!sf) return -1;
        uint32_t opc = (insn >> 29) & 3;
        if (opc == 3) return -1;                                  /* ands：兜底 */
        rm = (insn >> 16) & 31; sh = (insn >> 10) & 63; rd = insn & 31; rn = (insn >> 5) & 31;
        if (rn == 31) { e8(e, 0x48); e8(e, 0x31); e8(e, 0xC0); }
        else e_ld_ctx(e, 0, OFFX(rn));
        e_load_op2(e, rm, sh);
        e_op_rr(e, opc == 0 ? 0x21 : opc == 1 ? 0x09 : 0x31);
        if (rd != 31) e_st_ctx(e, 0, OFFX(rd));
        return 0;
    }
    /* b / bl */
    if ((insn & 0x7C000000) == 0x14000000) {
        int bl = (insn >> 31) & 1;
        int64_t off = (int32_t)((insn & 0x03FFFFFF) << 6) >> 6;
        if (bl) e_mov_ctx_imm32(e, OFFX(30), (uint32_t)next);
        emit_exit(c, tb, e, (uint64_t)((int64_t)pc + (off << 2)), 0);
        return 1;
    }
    /* b.cond */
    if ((insn & 0xFF000010) == 0x54000000) {
        uint32_t cond = insn & 0xF;
        int64_t off = ((int32_t)((insn & 0x00FFFFE0) << 8) >> 13) << 2;
        e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);                   /* mov rdi,rbx */
        e8(e, 0xBE); e32(e, cond);                                /* mov esi,cond */
        e_call_abs(e, (void *)tcg_cond);
        e8(e, 0x84); e8(e, 0xC0);                                 /* test al,al */
        uint8_t *patch = e->b + e->n;
        e8(e, 0x0F); e8(e, JNE); e32(e, 0);                       /* jne <taken> */
        c->pend[c->n_pend].jcc_patch = patch;
        c->pend[c->n_pend].target = (uint64_t)((int64_t)pc + off);
        c->n_pend++;
        return 0;
    }
    /* cbz/cbnz */
    if ((insn & 0x7E000000) == 0x34000000) {
        if (!sf) return -1;
        rd = insn & 31;
        int64_t off = ((int32_t)((insn & 0x00FFFFE0) << 8) >> 13) << 2;
        int nz = (insn >> 24) & 1;
        if (rd == 31) { e8(e, 0x48); e8(e, 0x31); e8(e, 0xC0); }
        else e_ld_ctx(e, 0, OFFX(rd));
        e8(e, 0x48); e8(e, 0x85); e8(e, 0xC0);                    /* test rax,rax */
        uint8_t *patch = e->b + e->n;
        e8(e, 0x0F); e8(e, nz ? JNE : JE); e32(e, 0);
        c->pend[c->n_pend].jcc_patch = patch;
        c->pend[c->n_pend].target = (uint64_t)((int64_t)pc + off);
        c->n_pend++;
        return 0;
    }
    /* ret / br（bits 15:10=111111；ret 与 br 差 bit18） */
    if ((insn & 0xFFFFFC00) == 0xD65F0000 || (insn & 0xFFFFFC00) == 0xD61F0000) {
        rn = (insn >> 5) & 31;
        e_ld_ctx(e, 0, OFFX(rn));                                 /* mov rax,[rn] */
        e_st_ctx(e, 0, OFF(pc));                                  /* mov [rbx+pc],rax */
        emit_exit(c, tb, e, 0, 1);                                /* 动态出口 */
        return 1;
    }
    /* ldr/str/ldrb/strb uimm：bit22=ld，须排除在掩码外 */
    if ((insn & 0x3F000000) == 0x39000000) {
        uint32_t size = (insn >> 30) & 3, ld = (insn >> 22) & 1;
        int bytes = size == 3 ? 8 : size == 2 ? 4 : size == 0 ? 1 : 0;
        if (bytes == 0) return -1;
        imm = (insn >> 10) & 0xFFF; rd = insn & 31; rn = (insn >> 5) & 31;
        uint32_t uimm = imm << (bytes == 8 ? 3 : bytes == 4 ? 2 : 0);
        e_memop(e, c, ld, bytes, rd, rn, uimm, next);
        return 0;
    }
    /* svc：helper 置 halted 后必须立即回 dispatcher——出口标记 dyn 不可直链，
     * 否则链式执行会跨过 svc 检查点形成死循环 */
    if ((insn & 0xFFE00000) == 0xD4000000) {
        uint32_t num = (insn >> 5) & 0xFFFF;
        e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);                   /* mov rdi,rbx */
        e8(e, 0xBE); e32(e, num);                                /* mov esi,num */
        e_call_abs(e, (void *)tcg_svc);
        e_mov_ctx_imm32(e, OFF(pc), (uint32_t)next);
        emit_exit(c, tb, e, 0, 1);
        return 1;
    }
    /* nop */
    if (insn == 0xD503201F) return 0;

    return -1;
}

/* ---------------- TB 翻译与缓存 ---------------- */

int tcg_jit_init(tcg_cpu *c) {
    if (c->code) return 0;
    c->code = mmap(NULL, TCG_CODE_CAP, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (c->code == MAP_FAILED) { c->code = NULL; return -1; }
    c->code_len = 0;
    /* ret 三ampoline：所有未链接出口的共同回返点 */
    c->ret_tramp = c->code;
    *(uint8_t *)c->code = 0xC3;
    c->code_len = 16;                                /* 跳过前 16 字节对齐 */
    clear_cache(c->code, 16);
    return 0;
}

void tcg_jit_free(tcg_cpu *c) {
    if (c && c->code) { munmap(c->code, TCG_CODE_CAP); c->code = NULL; }
    if (c) for (int i = 0; i < c->ntbs; i++) { free(c->tbs[i]); c->tbs[i] = NULL; }
    if (c) c->ntbs = 0;
}

static TB *translate(tcg_cpu *c, uint64_t pc) {
    if (c->ntbs >= TCG_MAX_TB) return NULL;
    TB *tb = calloc(1, sizeof(TB));
    if (!tb) return NULL;
    emit e = { .b = (uint8_t *)c->code, .n = c->code_len, .cap = TCG_CODE_CAP };
    c->n_pend = 0;
    tb->guest_pc = pc;
    tb->host = e.b + e.n;                            /* 入口 = 当前发射位置（非缓冲基址） */
    e8(&e, 0x48); e8(&e, 0x89); e8(&e, 0xFB);        /* mov rbx, rdi（ctx） */

    int limit = c->tb_insn_limit ? c->tb_insn_limit : TCG_MAX_TB_INSNS;
    uint64_t cur = pc;
    int count = 0, ended = 0;
    while (count < limit && cur + 4 <= c->memsz) {
        if (tb->n_exits >= TCG_MAX_EXITS_TB) break;
        uint32_t insn;
        memcpy(&insn, c->mem + cur, 4);
        uint64_t next = cur + 4;
        int r = emit_insn(c, tb, &e, cur, insn, next);
        if (r < 0) {                                  /* 不支持：块在此截断 */
            if (count == 0) tb->fallback = 1;
            break;
        }
        count++;
        cur = next;
        if (r == 1) { ended = 1; break; }             /* 控制流转移：块结束 */
    }
    if (count == 0) tb->fallback = 1;
    if (!ended)                                       /* 块上限/截断：补出口桩 */
        emit_exit(c, tb, &e, cur, 0);
    /* 带外追加条件分支的 taken 出口桩并回填 jcc
     * jcc_patch 指向 0F 8x 操作码：rel32 字段在 +2，下一条指令在 +6 */
    for (int i = 0; i < c->n_pend; i++) {
        int idx = emit_exit(c, tb, &e, c->pend[i].target, 0);
        if (idx < 0) break;
        uint8_t *stub_start = c->exits[idx].stub;
        int32_t r2 = (int32_t)(stub_start - (c->pend[i].jcc_patch + 6));
        memcpy(c->pend[i].jcc_patch + 2, &r2, 4);
    }
    c->n_pend = 0;
    if (count == 0) tb->fallback = 1;
    tb->n_insn = count > 0 ? count : 1;
    c->code_len = e.n;
    clear_cache(c->code, c->code_len);
    c->tbs[c->ntbs++] = tb;
    c->n_translate++;
    return tb;
}

static TB *tb_find(tcg_cpu *c, uint64_t pc) {
    uint64_t h = (pc ^ (pc >> 12)) & (TCG_JMP_CACHE - 1);
    TB *tb = c->cache[h];
    if (tb && tb->guest_pc == pc) return tb;
    for (int i = 0; i < c->ntbs; i++)
        if (c->tbs[i]->guest_pc == pc) { c->cache[h] = c->tbs[i]; return c->tbs[i]; }
    return translate(c, pc);
}

typedef void (*tb_entry)(void *ctx);

/* ---------------- 执行 ---------------- */

int tcg_run(tcg_cpu *c, uint64_t entry, uint64_t max_insns) {
    if (tcg_jit_init(c) != 0) return -1;
    c->pc = entry; c->halted = 0; c->last_err = 0; c->insns = 0;
    uint64_t done = 0;
    while (!c->halted && done < max_insns) {
        TB *tb = tb_find(c, c->pc);
        if (!tb) { c->last_err = 1; return -1; }
        if (tb->fallback) {                           /* 解释器兜底（单指令） */
            if (mini_step(c) != 0) return -1;
            done++; c->insns++;
            continue;
        }
        void *fn = tb->host;
        /* 声明 rbx 被 clobber：TB 内以 rbx 承载 ctx，不遵守调用方保存约定 */
        __asm__ volatile("movq %0, %%rdi\n\tcall *%1"
                         :
                         : "m"(c), "r"(fn)
                         : "memory", "rax", "rbx", "rcx", "rdx", "rsi", "rdi",
                           "r8", "r9", "r10", "r11");
        /* 直链：把最后经过的静态出口补丁为 jmp 下一 TB(host+3) */
        exit_rec *er = &c->exits[c->last_exit];
        if (!c->no_link && !er->dyn && !er->patched) {
            TB *t2 = tb_find(c, er->target);
            if (t2 && !t2->fallback) {
                int32_t rel = (int32_t)((uint8_t *)t2->host + 3 - (er->patch_at + 4));
                memcpy(er->patch_at, &rel, 4);
                clear_cache(er->patch_at, 4);
                er->patched = 1;
                c->n_linked++;
            }
        }
        done += (uint64_t)tb->n_insn;
        c->insns = done;
    }
    return c->halted ? 0 : 1;
}
