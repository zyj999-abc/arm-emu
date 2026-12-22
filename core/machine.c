/* machine.c — arm-emu 默认机器模型（L2）：PL011 UART / SP804 定时器 / GICv2
 *
 * 设计要点：
 *  - 计时基准使用内核的「步数周期」（e->cycles），与执行严格同步、可重放；
 *  - 所有设备状态都在 MMIO 读写或每步 hook 中推进，行为在 C 与 Python
 *    参考模型中保持逐拍一致（差分测试保证）；
 *  - 中断线采用「电平保持 + 上升沿触发内核 pending」：pending 由内核
 *    DAIF/向量逻辑消费，设备只负责拉高/拉低。
 */
#include "arm64_internal.h"
#include "machine.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* ---------------- PL011 UART ---------------- */
#define UART_DR   0x00
#define UART_FR   0x18
#define UART_IBRD 0x24
#define UART_FBRD 0x28
#define UART_LCRH 0x2C
#define UART_CR   0x30
#define UART_IMSC 0x38
#define UART_RIS  0x3C
#define UART_MIS  0x40
#define UART_ICR  0x44
/* PrimeCell 外设 ID / 组件 ID（r29）：amba 总线枚举时从 0xFE0..0xFFF 读 periphid，
 * 读到 0 则 amba_device_add 静默失败 → pl011 驱动不 probe → ttyAMA0 不注册 →
 * /dev/console(5:1) 打不开 → init 的 write 无处可写（r29 实测根因链）。
 * PL011 标准值：periphid=0x00041011，cid=0xB105F00D。 */
#define UART_PID0 0xFE0
#define UART_CID0 0xFF0

static const uint8_t uart_pid[8] = {0x11, 0x10, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00};
static const uint8_t uart_cid[4] = {0x0D, 0xF0, 0x05, 0xB1};

/* 诊断 trace：ARMEMU_DIAG 非空（或旧开关 ARMEMU_UART_TRACE）时输出 UART
 * MMIO 读写流水，用于观测内核 tty 层是否写 DR、是否使能 TXIM（探针证据通道）。
 * 环境变量一次性读取并缓存，默认静默。 */
static int uart_trace_on(void) {
    static int on = -1;
    if (on < 0)
        on = (getenv("ARMEMU_DIAG") || getenv("ARMEMU_UART_TRACE")) ? 1 : 0;
    return on;
}
static void uart_trace(const char *op, uint64_t off, uint64_t val) {
    if (!uart_trace_on()) return;
    if (off == UART_DR)
        fprintf(stderr, "[uart %s DR] %llx '%c'\n", op, (unsigned long long)off,
                (val >= 0x20 && val < 0x7F) ? (int)val : '.');
    else
        fprintf(stderr, "[uart %s 0x%03llx] %llx\n", op, (unsigned long long)off,
                (unsigned long long)val);
}

struct pl011 {
    emu64 *e;
    char   rx[256];
    int    rx_head, rx_tail;
    uint32_t imsc, cr, ris;
};

static int uart_rd(uint64_t off, int bytes, uint64_t *val, void *user) {
    struct pl011 *u = (struct pl011 *)user;
    (void)bytes;
    switch (off) {
        case UART_DR:
            *val = (u->rx_head != u->rx_tail) ? (uint8_t)u->rx[u->rx_tail++ % 256] : 0;
            if (u->rx_head == u->rx_tail) u->ris &= ~0x1u;   /* FIFO 空：清 RX RIS */
            break;
        case UART_FR: *val = (u->rx_head == u->rx_tail) ? 0x10u : 0; break; /* RXFE/TXFF */
        case UART_CR: *val = u->cr; break;
        case UART_IMSC: *val = u->imsc; break;
        case UART_RIS: *val = u->ris; break;
        case UART_MIS: *val = u->ris & u->imsc; break;
        default:
            if (off >= UART_PID0 && off < UART_CID0 && (off & 3) == 0)
                *val = uart_pid[(off - UART_PID0) >> 2];
            else if (off >= UART_CID0 && off <= UART_CID0 + 0xC && (off & 3) == 0)
                *val = uart_cid[(off - UART_CID0) >> 2];
            else
                *val = 0;
            break;
    }
    uart_trace("rd", off, *val);
    return 0;
}

static int uart_wr(uint64_t off, int bytes, uint64_t val, void *user) {
    struct pl011 *u = (struct pl011 *)user;
    (void)bytes;
    switch (off) {
        case UART_DR: {
            char s[2] = {(char)val, 0};
            if (u->e->out_cb) u->e->out_cb(s, u->e->out_user);
            /* r30：TX 中断路径——模型 TX FIFO 立即排空，写 DR 即产生
             * TXRIS（FIFO 低于阈值）；内核 tty 层等本中断继续发送 */
            u->ris |= 0x20u;
            break;
        }
        case UART_CR: u->cr = (uint32_t)val; break;
        case UART_IMSC: u->imsc = (uint32_t)(val & 0x7FF); break;
        case UART_ICR: u->ris &= ~(uint32_t)(val & 0x7FF); break;
        default: break;
    }
    uart_trace("wr", off, val);
    return 0;
}

static void uart_pushto_rx(struct pl011 *u, char ch) {
    int next = (u->rx_head + 1) % 256;
    if (next == u->rx_tail) return;      /* 满则丢弃 */
    u->rx[u->rx_head] = ch;
    u->rx_head = next;
    u->ris |= 0x1u;
}

/* ---------------- SP804 定时器 ---------------- */
#define T_LOAD   0x00
#define T_VALUE  0x04
#define T_CTRL   0x08
#define T_INTCLR 0x0C
#define T_RIS    0x10
#define T_MIS    0x14
#define T_BGLOAD 0x18

#define TCTRL_ENABLE (1u << 7)
#define TCTRL_PERIOD (1u << 6)
#define TCTRL_IRQENA (1u << 5)

struct sp804 {
    emu64 *e;
    uint32_t load, value, control, bgload;
    uint64_t last_cycles;
    uint8_t  expired;          /* 本帧到期标志（由 machine 层转成 RIS） */
};

static void timer_tick(struct sp804 *t, uint64_t now) {
    if (!(t->control & TCTRL_ENABLE)) { t->last_cycles = now; return; }
    uint64_t elapsed = now - t->last_cycles;
    t->last_cycles = now;
    if (t->value == 0 || elapsed == 0) return;
    if (elapsed < t->value) { t->value -= (uint32_t)elapsed; return; }
    /* 到期：周期模式重载，单次模式停止并清零 */
    if (t->control & TCTRL_PERIOD) {
        t->value = t->load ? t->load : 1;
    } else {
        t->value = 0;
        t->control &= ~TCTRL_ENABLE;
    }
    t->expired = 1;
}

/* ---------------- GICv2 ---------------- */
struct gicv2 {
    emu64 *e;
    uint32_t ctlr, pmr, bpr;
    uint32_t priority[128];
    uint32_t enable[4];          /* ISENABLER */
    uint32_t pending[4];         /* ISPENDR（也用于记录未决） */
    uint32_t active[4];
    uint32_t sgi_pend[4];
    int prev_line;
};

static void gic_signal(struct gicv2 *g) {
    int best = -1;
    for (int id = 0; id < 128; id++) {
        if (!((g->pending[id >> 5] >> (id & 31)) & 1)) continue;
        if (!((g->enable[id >> 5] >> (id & 31)) & 1)) continue;
        /* PMR 语义：仅投递 priority ≤ pmr 的中断（数值越小越紧急）。
         * 原实现写成 `<` 跳过，方向相反：内核设 pmr=0xF0、SPI 默认
         * priority=0xA0 时所有 SPI 被误屏蔽，真实内核下 IRQ 从不触发。 */
        if ((uint8_t)g->priority[id] > (uint8_t)g->pmr) continue;
        if (best < 0 || id < best) best = id;
    }
    int line = (best >= 0 && (g->ctlr & 1)) ? 1 : 0;
    if (line && !g->prev_line) emu64_raise_irq(g->e);
    g->prev_line = line;
    (void)g->sgi_pend;
}

/* 波36：电平语义下同一线每步重复 set/clear 是常态，gic_signal 的 128 线
 * 扫描应只在状态真正变化时执行——否则每条 guest 指令 3~5 次全表扫描
 * （Android 长跑实测为第一大非 MMU 开销）。*/
static void gic_set_pending(struct gicv2 *g, int id) {
    if (id < 0 || id >= 128) return;
    uint32_t bit = 1u << (id & 31);
    if (g->pending[id >> 5] & bit) return;      /* 已 pending：信号无变化 */
    g->pending[id >> 5] |= bit;
    gic_signal(g);
}
static void gic_clear_pending(struct gicv2 *g, int id) {
    if (id < 0 || id >= 128) return;
    uint32_t bit = 1u << (id & 31);
    if (!(g->pending[id >> 5] & bit)) return;   /* 未 pending：信号无变化 */
    g->pending[id >> 5] &= ~bit;
    gic_signal(g);
}

static int gicd_rd(uint64_t off, int bytes, uint64_t *val, void *user) {
    struct gicv2 *g = (struct gicv2 *)user;
    (void)bytes;
    if (off == 0x000) { *val = g->ctlr; return 0; }
    /* TYPER[4:0]=ITLinesNumber：本模型实现 128 根中断线（pending/enable
     * 各 4×u32）。原值 0x920 的 ITLinesNumber=0 → Linux 只映射 0..31，
     * SPI（UART33/timer36/virtio48）永不使能，真实内核下 IRQ 全丢。
     * 波10 实测 virtio RX 投递后 guest 不读 ISR 的根因即此。 */
    if (off == 0x004) { *val = (1u << 5) | 0x0903u; return 0; }  /* TYPER：波14 改为真实 128 线（ITLinesNumber=3）；旧值 0 使 SPI≥32 无 virq 映射 */
    if (off >= 0x400 && off < 0x500) { *val = g->priority[(off - 0x400) / 4]; return 0; }
    if (off >= 0x100 && off < 0x180) { *val = g->enable[(off - 0x100) / 4]; return 0; }
    if (off >= 0x200 && off < 0x280) { *val = g->pending[(off - 0x200) / 4]; return 0; }
    *val = 0; return 0;
}

static int gicd_wr(uint64_t off, int bytes, uint64_t val, void *user) {
    struct gicv2 *g = (struct gicv2 *)user;
    (void)bytes;
    if (off == 0x000) { g->ctlr = (uint32_t)val; gic_signal(g); return 0; }
    if (off >= 0x400 && off < 0x500) { g->priority[(off - 0x400) / 4] = (uint32_t)val; return 0; }
    if (off >= 0x100 && off < 0x180) { g->enable[(off - 0x100) / 4] |= (uint32_t)val; gic_signal(g); return 0; }
    if (off >= 0x180 && off < 0x200) { g->enable[(off - 0x180) / 4] &= ~(uint32_t)val; gic_signal(g); return 0; }
    if (off >= 0x280 && off < 0x300) { g->pending[(off - 0x280) / 4] &= ~(uint32_t)val; gic_signal(g); return 0; }
    return 0;
}

static int gicc_rd(uint64_t off, int bytes, uint64_t *val, void *user) {
    struct gicv2 *g = (struct gicv2 *)user;
    (void)bytes;
    switch (off) {
        case 0x00: *val = g->ctlr; break;
        case 0x04: *val = g->pmr; break;
        case 0x08: *val = g->bpr; break;
        case 0x0C: {   /* IAR：返回最高优先级已启用 pending 的中断号 */
            int best = -1;
            for (int id = 0; id < 128; id++)
                if (((g->pending[id >> 5] >> (id & 31)) & 1) &&
                    ((g->enable[id >> 5] >> (id & 31)) & 1) &&
                    (uint8_t)g->priority[id] <= (uint8_t)g->pmr &&
                    (best < 0 || id < best)) best = id;
            *val = (best < 0) ? 1023u : (uint32_t)best;   /* 1023 = spurious */
            if (best >= 0) g->active[best >> 5] |= (1u << (best & 31));
            break;
        }
        case 0x10: *val = 0; break;                       /* EOIR 读保留 */
        case 0x14: *val = 0; break;                       /* RPR */
        case 0x18: {                                      /* HPPIR */
            int best = -1;
            for (int id = 0; id < 128; id++)
                if (((g->pending[id >> 5] >> (id & 31)) & 1) &&
                    ((g->enable[id >> 5] >> (id & 31)) & 1) &&
                    (uint8_t)g->priority[id] <= (uint8_t)g->pmr &&
                    (best < 0 || id < best)) best = id;
            *val = (best < 0) ? 1023u : (uint32_t)best;
            break;
        }
        default: *val = 0; break;
    }
    return 0;
}

static int gicc_wr(uint64_t off, int bytes, uint64_t val, void *user) {
    struct gicv2 *g = (struct gicv2 *)user;
    (void)bytes;
    switch (off) {
        case 0x00: g->ctlr = (uint32_t)val; gic_signal(g); break;
        case 0x04: g->pmr = (uint32_t)(val & 0xFF); gic_signal(g); break;
        case 0x08: g->bpr = (uint32_t)(val & 7); break;
        case 0x10: {   /* EOIR：仅结束 active；pending 是电平源状态，由设备驱动 */
            uint32_t id = ((uint32_t)val) & 127u;
            g->active[id >> 5] &= ~(1u << (id & 31));
            gic_signal(g);
            break;
        }
        default: break;
    }
    return 0;
}

/* ---------------- framebuffer 寄存器骨架（DEV-05，M9） ----------------
 * 布局见 docs/design/devices.md §4.1：固定 1280x720 XRGB8888。
 * 扫描区是 DRAM 内的 guest 物理内存（默认 0x6F00_0000），MMIO 只暴露
 * 寄存器窗；guest 写扫描区即写 e->mem，宿主可读（零拷贝）。
 * M9 仅骨架：无 IRQ 注入、无双缓冲翻转时序、无 vsync 定时器。 */
#define FB_MAGIC_OFF   0x00
#define FB_VERSION_OFF 0x04
#define FB_STATUS_OFF  0x08
#define FB_WIDTH_OFF   0x0C
#define FB_HEIGHT_OFF  0x10
#define FB_FORMAT_OFF  0x14
#define FB_PANESTART_OFF 0x18
#define FB_VSYNC_OFF   0x20
#define FB_REG_SIZE    0x40
#define FB_MAGIC_VAL   0x46424D45ull   /* "FBME" */
#define FB_VERSION_VAL 1u
#define FB_FORMAT_XRGB8888 2u
#define FB_STATUS_READY    0x1u
#define FB_STATUS_VBLANK   0x2u

struct armemu_fb {
    emu64 *e;
    uint64_t reg_base, scan_base;
    uint32_t width, height, format;
    uint32_t status;            /* bit0 ready 恒 1；bit1 vblank_pending（W1C） */
    uint32_t vblank_count;      /* 仅计数：写 FB_VSYNC 递增（M9 不注入 IRQ） */
    uint64_t panstart;          /* guest 写的扫描区 GPA 回显 */
};

static int fb_rd(uint64_t off, int bytes, uint64_t *val, void *user) {
    struct armemu_fb *f = (struct armemu_fb *)user;
    (void)bytes;
    switch (off) {
        case FB_MAGIC_OFF:     *val = FB_MAGIC_VAL; break;
        case FB_VERSION_OFF:   *val = FB_VERSION_VAL; break;
        case FB_STATUS_OFF:    *val = f->status | FB_STATUS_READY; break;
        case FB_WIDTH_OFF:     *val = f->width; break;
        case FB_HEIGHT_OFF:    *val = f->height; break;
        case FB_FORMAT_OFF:    *val = f->format; break;
        case FB_PANESTART_OFF: *val = f->panstart; break;
        case FB_VSYNC_OFF:     *val = f->vblank_count; break;   /* 读回请求次数 */
        default:               *val = 0; break;
    }
    return 0;
}

static int fb_wr(uint64_t off, int bytes, uint64_t val, void *user) {
    struct armemu_fb *f = (struct armemu_fb *)user;
    (void)bytes;
    switch (off) {
        /* 状态/分辨率/格式为只读骨架；写忽略（除 W1C 的 vblank 位） */
        case FB_STATUS_OFF:
            if (val & FB_STATUS_VBLANK) f->status &= ~FB_STATUS_VBLANK;
            break;
        case FB_PANESTART_OFF:
            f->panstart = val;
            break;
        case FB_VSYNC_OFF:
            if (val & 1u) { f->vblank_count++; f->status |= FB_STATUS_VBLANK; }
            break;
        default: break;
    }
    return 0;
}

/* ---------------- 机器本体 ---------------- */
struct armemu_machine {
    emu64 *e;
    armemu_machine_cfg cfg;
    struct pl011 uart;
    struct sp804 t0, t1;
    struct gicv2 gic;
    struct armemu_fb fb;
    virtio_mmio *net;            /* 波10：virtio-net transport（NULL=禁用） */
    virtio_net_backend *net_be;  /* 波10：宿主 NIC/NAT 后端 */
    virtio_mmio *blk;            /* 波17：virtio-blk transport（NULL=禁用） */
    virtio_mmio *blk2;           /* 波22：第二 virtio-blk（vendor，vdb；NULL=禁用） */
    virtio_mmio *blk3;           /* 波44：第三 virtio-blk（userdata，vdc；懒创建，默认 NULL） */
    uint32_t t0_ris, t1_ris;
};

/* 波10：virtio 中断线回调 → GIC pending 电平 */
static void machine_irq_set(void *user, int irq, int level) {
    struct armemu_machine *m = (struct armemu_machine *)user;
    if (level) gic_set_pending(&m->gic, irq);
    else       gic_clear_pending(&m->gic, irq);
}

static int tim_rd(uint64_t off, int bytes, uint64_t *val, void *user) {
    struct sp804 *t = (struct sp804 *)user;
    (void)bytes;
    switch (off) {
        case T_LOAD: *val = t->load; break;
        case T_VALUE: *val = t->value; break;
        case T_CTRL: *val = t->control; break;
        case T_BGLOAD: *val = t->bgload; break;
        case T_RIS: *val = 0; break;               /* RIS/MIS 由 machine 汇总 */
        default: *val = 0; break;
    }
    return 0;
}

static int tim_wr(uint64_t off, int bytes, uint64_t val, void *user) {
    struct sp804 *t = (struct sp804 *)user;
    (void)bytes;
    switch (off) {
        case T_LOAD: t->load = (uint32_t)val; break;
        case T_VALUE: t->value = (uint32_t)val; break;
        case T_CTRL: t->control = (uint32_t)val;
                       t->last_cycles = t->e->cycles;
                       if ((val & TCTRL_ENABLE) && t->value == 0) t->value = t->load ? t->load : 1;
                       break;
        case T_BGLOAD: t->bgload = (uint32_t)val; break;
        case T_INTCLR: break;                       /* 清中断动作在 machine 层 */
        default: break;
    }
    return 0;
}

/* RIS 由 machine 维护，包一层：把 timer 结构挂到 machine 的 ris 上 */
struct timer_ctx { struct sp804 *t; uint32_t *ris; int irq_id; struct gicv2 *gic; };

static int tim_rd2(uint64_t off, int bytes, uint64_t *val, void *user) {
    struct timer_ctx *c = (struct timer_ctx *)user;
    if (off == T_RIS) { *val = *c->ris; return 0; }
    if (off == T_MIS) { *val = (*c->ris & (c->t->control & TCTRL_IRQENA ? 1u : 0)); return 0; }
    return tim_rd(off, bytes, val, c->t);
}
static int tim_wr2(uint64_t off, int bytes, uint64_t val, void *user) {
    struct timer_ctx *c = (struct timer_ctx *)user;
    if (off == T_INTCLR) {
        *c->ris = 0;
        gic_clear_pending(c->gic, c->irq_id);
        return 0;
    }
    return tim_wr(off, bytes, val, c->t);
}

static void machine_step(void *user) {
    struct armemu_machine *m = (struct armemu_machine *)user;
    uint64_t now = m->e->cycles;

    /* 波36：全部时钟源未启用且相应 GIC pending 线为空时，仅推进计时基准。
     * 否则维持原有逐步语义（到期/电平/网络轮询）。条件与下方各分支等价：
     * SP804 enable、arch timer ctl.enable、UART RX/TX 屏蔽、以及
     * 27/30/33/36/37 号 pending 位；1M 步网络轮询点强制走完整路径。 */
    if (!(m->t0.control & TCTRL_ENABLE) && !(m->t1.control & TCTRL_ENABLE) &&
        !(m->e->cntp_ctl & 1) && !(m->e->cntv_ctl & 1) &&
        (m->uart.rx_head == m->uart.rx_tail) && !(m->uart.imsc & 0x21) &&
        !((m->gic.pending[0] | m->gic.pending[1]) &
          ((1u << ARMEMU_IRQ_ARCH_TIMER_VIRT) | (1u << ARMEMU_IRQ_ARCH_TIMER_PHYS) |
           (1u << ARMEMU_IRQ_UART0) | (1u << ARMEMU_IRQ_TIMER0) |
           (1u << ARMEMU_IRQ_TIMER1))) &&
        !(m->net && ((now & 0xFFFFFull) == 0))) {
        m->t0.last_cycles = now;
        m->t1.last_cycles = now;
        return;
    }

    timer_tick(&m->t0, now);
    timer_tick(&m->t1, now);

    if (m->t0.expired) { m->t0.expired = 0; m->t0_ris = 1; }
    if (m->t1.expired) { m->t1.expired = 0; m->t1_ris = 1; }

    if ((m->t0.control & TCTRL_IRQENA) && m->t0_ris)
        gic_set_pending(&m->gic, ARMEMU_IRQ_TIMER0);

    /* 波14：ARM generic timer 比较器。内核 clockevents 切到 arch_timer 后
     * （clocksource: Switched to arch_sys_counter）依赖 CNTP/CNTV 到期中断
     * 驱动 jiffies；此前只存 CTL/CVAL 无比较逻辑，内核停在 Freeing unused
     * kernel memory/WFI 无 tick。电平语义：到期且未 IMASK 拉高 PPI，直到
     * 内核改写 CVAL/关定时器。 */
    {
        int phys = (m->e->cntp_ctl & 1) && !(m->e->cntp_ctl & 2) &&
                   (int64_t)(now - m->e->cntp_cval) >= 0;
        int virt = (m->e->cntv_ctl & 1) && !(m->e->cntv_ctl & 2) &&
                   (int64_t)(now - m->e->cntv_cval) >= 0;
        if (phys) gic_set_pending(&m->gic, ARMEMU_IRQ_ARCH_TIMER_PHYS);
        else      gic_clear_pending(&m->gic, ARMEMU_IRQ_ARCH_TIMER_PHYS);
        if (virt) gic_set_pending(&m->gic, ARMEMU_IRQ_ARCH_TIMER_VIRT);
        else      gic_clear_pending(&m->gic, ARMEMU_IRQ_ARCH_TIMER_VIRT);
    }
    /* r30：UART 中断 = RX（有数据且 RXIM）或 TX（TXRIS 且 TXIM），电平语义 */
    {
        int uart_irq = 0;
        if ((m->uart.rx_head != m->uart.rx_tail) && (m->uart.imsc & 0x1)) uart_irq = 1;
        if ((m->uart.imsc & 0x20) && (m->uart.ris & 0x20)) uart_irq = 1;
        if (uart_irq) gic_set_pending(&m->gic, ARMEMU_IRQ_UART0);
        else          gic_clear_pending(&m->gic, ARMEMU_IRQ_UART0);
    }
    /* 波10：virtio-net 后端 socket 轮询（约每 1M 步一拍；非阻塞） */
    if (m->net && (m->e->cycles & 0xFFFFFull) == 0) {
        if (m->net_be) virtio_net_backend_poll(m->net_be);
        virtio_mmio_tick(m->net);
    }
    /* ARMEMU_DIAG：每 64M 步打印一次网络计数（取证用） */
    if (m->net && armemu_diag_on() && (m->e->cycles & 0x3FFFFFFull) == 0) {
        uint64_t fi = 0, fo = 0, ar = 0, ai = 0, tx = 0, rx = 0, rp = 0;
        armemu_machine_dbg(m, "netbe.frames_in", &fi);
        armemu_machine_dbg(m, "netbe.arp_req", &ar);
        armemu_machine_dbg(m, "netbe.icmp_reply", &ai);
        armemu_machine_dbg(m, "net.tx_frames", &tx);
        armemu_machine_dbg(m, "net.rx_frames", &rx);
        armemu_machine_dbg(m, "net.rx_pending", &rp);
        armemu_machine_dbg(m, "netbe.frames_out", &fo);
        fprintf(stderr,
                "[netstats cyc=%llu] in=%llu out=%llu arp=%llu icmp=%llu "
                "tx=%llu rx=%llu pending=%llu\n",
                (unsigned long long)m->e->cycles,
                (unsigned long long)fi, (unsigned long long)fo,
                (unsigned long long)ar, (unsigned long long)ai,
                (unsigned long long)tx, (unsigned long long)rx,
                (unsigned long long)rp);
    }
}

armemu_machine *armemu_machine_new(emu64 *e, const armemu_machine_cfg *cfg) {
    struct armemu_machine *m = (struct armemu_machine *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->e = e;
    if (cfg) m->cfg = *cfg;
    else {
        m->cfg.uart_base  = 0x09000000ull;
        m->cfg.timer_base = 0x0A004000ull;   /* DEV-01：迁离 VIRT_MMIO 首槽 */
        m->cfg.gicd_base  = 0x08000000ull;
        m->cfg.gicc_base  = 0x08010000ull;
    }
    /* fb 字段为波9 新增：调用方只填旧 4 项时（fb_reg_base==0）补默认值，
     * 保持向后兼容；显式传 0 想禁用 fb 的场景本波不涉及。 */
    if (m->cfg.fb_reg_base == 0) {
        m->cfg.fb_reg_base  = 0x0A005000ull;
        m->cfg.fb_scan_base = 0x6F000000ull;
        m->cfg.fb_width     = 1280;
        m->cfg.fb_height    = 720;
    }
    m->uart.e = e;
    m->t0.e = e; m->t1.e = e; m->gic.e = e; m->fb.e = e;
    m->fb.reg_base  = m->cfg.fb_reg_base;
    m->fb.scan_base = m->cfg.fb_scan_base;
    m->fb.width     = m->cfg.fb_width;
    m->fb.height    = m->cfg.fb_height;
    m->fb.format    = FB_FORMAT_XRGB8888;
    m->fb.panstart  = m->cfg.fb_scan_base;
    m->t0.last_cycles = e->cycles; m->t1.last_cycles = e->cycles;

    /* 波10：virtio-net transport + 宿主用户态 NIC 后端。
     * base==0 视为「用默认 0x0A00_0000」；virtio_net_off 仅测试隔离用。 */
    if (!m->cfg.virtio_net_off) {
        if (m->cfg.virtio_net_base == 0)
            m->cfg.virtio_net_base = 0x0A000000ull;
        virtio_net_cfg ncfg;
        virtio_net_cfg_default(&ncfg);
        m->net = virtio_mmio_net_new(e, m->cfg.virtio_net_base,
                                     ARMEMU_IRQ_VIRTIO_NET,
                                     machine_irq_set, m);
        m->net_be = virtio_net_backend_new(&ncfg, m->net);
        if (m->net) {
            virtio_mmio_set_backend(m->net, m->net_be);
            virtio_mmio_net_set_config(m->net, ncfg.guest_mac, 1 /* LINK_UP */);
        }
    }

    /* 波17：virtio-blk transport（槽1 @默认 0x0A00_0200，IRQ SPI17=49）。
     * 默认无镜像（capacity=0）；经 armemu_machine_blk_attach 绑定 raw image。 */
    if (!m->cfg.virtio_blk_off) {
        if (m->cfg.virtio_blk_base == 0)
            m->cfg.virtio_blk_base = 0x0A000200ull;
        m->blk = virtio_mmio_blk_new(e, m->cfg.virtio_blk_base,
                                     ARMEMU_IRQ_VIRTIO_BLK,
                                     machine_irq_set, m, NULL);
    }

    /* 波22：第二 virtio-blk transport（槽3 @默认 0x0A00_0600，IRQ SPI19=51）。
     * 同样默认无镜像（capacity=0），经 armemu_machine_blk2_attach 绑定。 */
    if (!m->cfg.virtio_blk2_off) {
        if (m->cfg.virtio_blk2_base == 0)
            m->cfg.virtio_blk2_base = 0x0A000600ull;
        m->blk2 = virtio_mmio_blk_new(e, m->cfg.virtio_blk2_base,
                                      ARMEMU_IRQ_VIRTIO_BLK2,
                                      machine_irq_set, m, NULL);
    }

    emu64_add_mmio(e, m->cfg.uart_base, m->cfg.uart_base + 0x1000,
                   uart_rd, uart_wr, &m->uart);

    static struct timer_ctx c0, c1;   /* 静态：与 machine 同生命周期 */
    c0.t = &m->t0; c0.ris = &m->t0_ris; c0.irq_id = ARMEMU_IRQ_TIMER0; c0.gic = &m->gic;
    c1.t = &m->t1; c1.ris = &m->t1_ris; c1.irq_id = 37; c1.gic = &m->gic;
    emu64_add_mmio(e, m->cfg.timer_base, m->cfg.timer_base + 0x20,
                   tim_rd2, tim_wr2, &c0);
    /* 波14：SP804 双定时器布局 t0@+0x00、t1@+0x20（timer-sp.h TIMER_2_BASE=0x20），
     * 旧模型误放 +0x100，导致内核 clocksource（跑在 timer2）寄存器写丢失。 */
    emu64_add_mmio(e, m->cfg.timer_base + 0x20, m->cfg.timer_base + 0x40,
                   tim_rd2, tim_wr2, &c1);

    emu64_add_mmio(e, m->cfg.gicd_base, m->cfg.gicd_base + 0x1000,
                   gicd_rd, gicd_wr, &m->gic);
    emu64_add_mmio(e, m->cfg.gicc_base, m->cfg.gicc_base + 0x1000,
                   gicc_rd, gicc_wr, &m->gic);
    emu64_add_mmio(e, m->cfg.fb_reg_base, m->cfg.fb_reg_base + FB_REG_SIZE,
                   fb_rd, fb_wr, &m->fb);

    emu64_set_step_hook(e, machine_step, m);
    return m;
}

void armemu_machine_free(struct armemu_machine *m) {
    if (!m) return;
    if (m->net_be) virtio_net_backend_free(m->net_be);
    if (m->net)    virtio_mmio_free(m->net);
    if (m->blk)    virtio_mmio_free(m->blk);
    if (m->blk2)   virtio_mmio_free(m->blk2);
    if (m->blk3)   virtio_mmio_free(m->blk3);
    emu64_set_step_hook(m->e, NULL, NULL);
    free(m);
}

armemu_machine *armemu_machine_default(emu64 *e) {
    return armemu_machine_new(e, NULL);
}

int armemu_machine_map_ok(const armemu_machine *m) {
    if (!m) return -1;
    struct rgn { uint64_t s, e; } r[10];
    int n = 0;
    r[n].s = m->cfg.uart_base;          r[n].e = m->cfg.uart_base + 0x1000; n++;
    r[n].s = m->cfg.timer_base;         r[n].e = m->cfg.timer_base + 0x20; n++;
    r[n].s = m->cfg.timer_base + 0x20;  r[n].e = m->cfg.timer_base + 0x40; n++;
    r[n].s = m->cfg.gicd_base;          r[n].e = m->cfg.gicd_base + 0x1000; n++;
    r[n].s = m->cfg.gicc_base;          r[n].e = m->cfg.gicc_base + 0x1000; n++;
    r[n].s = m->cfg.fb_reg_base;        r[n].e = m->cfg.fb_reg_base + FB_REG_SIZE; n++;
    if (!m->cfg.virtio_net_off && m->cfg.virtio_net_base) {
        r[n].s = m->cfg.virtio_net_base;
        r[n].e = m->cfg.virtio_net_base + 0x200;
        n++;
    }
    if (!m->cfg.virtio_blk_off && m->cfg.virtio_blk_base) {
        r[n].s = m->cfg.virtio_blk_base;
        r[n].e = m->cfg.virtio_blk_base + 0x200;
        n++;
    }
    if (!m->cfg.virtio_blk2_off && m->cfg.virtio_blk2_base) {
        r[n].s = m->cfg.virtio_blk2_base;
        r[n].e = m->cfg.virtio_blk2_base + 0x200;
        n++;
    }
    /* 波44：blk3 懒创建，仅在 attach 后存在；r[10] 容量恰好容下。 */
    if (m->blk3) {
        r[n].s = m->cfg.virtio_blk3_base;
        r[n].e = m->cfg.virtio_blk3_base + 0x200;
        n++;
    }
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++)
            if (r[i].s < r[j].e && r[j].s < r[i].e)
                return -1;
    return 0;
}

void armemu_machine_net_attach(armemu_machine *m, virtio_net_backend *be) {
    if (!m || !be) return;
    m->net_be = be;
    if (m->net) virtio_mmio_set_backend(m->net, be);
}

int armemu_machine_blk_attach(armemu_machine *m, const char *path) {
    if (!m || !m->blk) return -1;
    return virtio_mmio_blk_set_backend(m->blk, path);
}

int armemu_machine_blk2_attach(armemu_machine *m, const char *path) {
    if (!m || !m->blk2) return -1;
    return virtio_mmio_blk_set_backend(m->blk2, path);
}

/* 波44：blk3 懒创建 + 绑定 userdata 镜像。 */
int armemu_machine_blk3_attach(armemu_machine *m, const char *path) {
    if (!m || m->cfg.virtio_blk3_off) return -1;
    if (!m->blk3) {
        if (m->cfg.virtio_blk3_base == 0)
            m->cfg.virtio_blk3_base = 0x0A000800ull;
        m->blk3 = virtio_mmio_blk_new(m->e, m->cfg.virtio_blk3_base,
                                      ARMEMU_IRQ_VIRTIO_BLK3,
                                      machine_irq_set, m, NULL);
        if (!m->blk3) return -1;
    }
    return virtio_mmio_blk_set_backend(m->blk3, path);
}

void armemu_machine_tick(armemu_machine *m) { machine_step(m); }

int armemu_uart_putc(struct armemu_machine *m, char ch) {
    uart_pushto_rx(&m->uart, ch);
    return 0;
}

int armemu_machine_dbg(struct armemu_machine *m, const char *name, uint64_t *out) {
    if (!m || !name || !out) return -1;
    if (!strcmp(name, "t0.value"))  { *out = m->t0.value; return 0; }
    if (!strcmp(name, "t0.control")){ *out = m->t0.control; return 0; }
    if (!strcmp(name, "t0.ris"))    { *out = m->t0_ris; return 0; }
    if (!strcmp(name, "t0.load"))   { *out = m->t0.load; return 0; }
    if (!strcmp(name, "t0.expired")){ *out = m->t0.expired; return 0; }
    /* 波14：t1（SP804 第二定时器 @timer_base+0x20）观测 */
    if (!strcmp(name, "t1.value"))  { *out = m->t1.value; return 0; }
    if (!strcmp(name, "t1.control")){ *out = m->t1.control; return 0; }
    if (!strcmp(name, "t1.ris"))    { *out = m->t1_ris; return 0; }
    if (!strcmp(name, "t1.load"))   { *out = m->t1.load; return 0; }
    if (!strcmp(name, "gic.ctlr"))  { *out = m->gic.ctlr; return 0; }
    if (!strcmp(name, "gic.pmr"))   { *out = m->gic.pmr; return 0; }
    if (!strncmp(name, "gic.pending.", 12)) { int i = atoi(name + 12); *out = (i<4)?m->gic.pending[i]:0; return 0; }
    if (!strncmp(name, "gic.enable.", 11))  { int i = atoi(name + 11); *out = (i<4)?m->gic.enable[i]:0; return 0; }
    if (!strncmp(name, "gic.active.", 11))  { int i = atoi(name + 11); *out = (i<4)?m->gic.active[i]:0; return 0; }
    if (!strcmp(name, "fb.magic"))    { *out = FB_MAGIC_VAL; return 0; }
    if (!strcmp(name, "fb.status"))   { *out = m->fb.status | FB_STATUS_READY; return 0; }
    if (!strcmp(name, "fb.panstart")) { *out = m->fb.panstart; return 0; }
    if (!strcmp(name, "fb.width"))    { *out = m->fb.width; return 0; }
    if (!strcmp(name, "fb.height"))   { *out = m->fb.height; return 0; }
    if (!strcmp(name, "fb.vblank_count")) { *out = m->fb.vblank_count; return 0; }
    if (!strcmp(name, "timer_base"))  { *out = m->cfg.timer_base; return 0; }
    if (!strcmp(name, "fb_reg_base")) { *out = m->cfg.fb_reg_base; return 0; }
    /* 波10：virtio-net transport/后端观测（net.* / netbe.*） */
    if (!strcmp(name, "net_base"))   { *out = m->cfg.virtio_net_base; return 0; }
    if (!strcmp(name, "blk_base"))   { *out = m->cfg.virtio_blk_base; return 0; }
    if (!strcmp(name, "blk2_base"))  { *out = m->cfg.virtio_blk2_base; return 0; }
    if (!strcmp(name, "blk3_base"))  {
        *out = m->blk3 ? m->cfg.virtio_blk3_base
                       : (m->cfg.virtio_blk3_base ? m->cfg.virtio_blk3_base
                                                  : 0x0A000800ull);
        return 0;
    }
    if (m->net && !strncmp(name, "net.", 4))
        return virtio_mmio_dbg(m->net, name + 4, out);
    if (m->net_be && !strncmp(name, "netbe.", 6))
        return virtio_net_backend_dbg(m->net_be, name + 6, out);
    if (m->blk && !strncmp(name, "blk.", 4))
        return virtio_mmio_dbg(m->blk, name + 4, out);
    if (m->blk2 && !strncmp(name, "blk2.", 5))
        return virtio_mmio_dbg(m->blk2, name + 5, out);
    if (m->blk3 && !strncmp(name, "blk3.", 5))
        return virtio_mmio_dbg(m->blk3, name + 5, out);
    return -1;
}
