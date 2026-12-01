/* arm64_internal.h — 内核私有结构定义（供 device model 复用，非对外 ABI） */
#ifndef ARM_EMU_ARM64_INTERNAL_H
#define ARM_EMU_ARM64_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "arm64.h"

#define ARMEMU_MAX_MMIO 8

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
    int      last_err;
    uint64_t cycles;             /* 已执行步数（设备计时基准） */

    int irq_pending, fiq_pending;

    void (*step_hook)(void *user);       /* 每步回调（设备模型计时/中断源） */
    void *step_hook_user;

    struct sysreg {
        const char *name;
        uint32_t mrs_pat;
        uint32_t msr_pat;
        uint64_t *storage;
    } sysregs[32];
    int nsysregs;

    uint64_t sctlr_el1, tcr_el1, ttbr0_el1, ttbr1_el1, mair_el1, vbar_el1;
    uint64_t vbar_el2;
    uint64_t cntfrq_el0, cntpct_el0, cntvct_el0;
    uint64_t sp_el0;
    uint64_t hcr_el2, sctlr_el2, vttbr_el2, cnthctl_el2;
    uint64_t elr_el[4], spsr_el[4];

    /* 只读标识/定时器寄存器（合理默认值，供内核早期探测） */
    uint64_t midr, mpidr, id_pfr0, id_isar0, id_mmfr0, ctr_el0;

    struct armemu_mmio_region_impl regions[ARMEMU_MAX_MMIO];
    int nregions;

    armemu_output_fn out_cb;
    void *out_user;
};

#endif
