/* machine.h — arm-emu 默认机器模型（L2）
 *
 * 地址映射（与 QEMU virt 惯例一致，便于复用现成 DTB）：
 *   0x0800_0000  GICD      (GICv2 distributor)
 *   0x0801_0000  GICC      (GICv2 CPU interface)
 *   0x0900_0000  PL011 UART0
 *   0x0A00_0000  SP804 定时器 0
 *   0x0A00_0100  SP804 定时器 1
 *
 * 中断号（自定义，配套 DTB 会写明）：
 *   UART0   = 33 (SPI 1)
 *   TIMER0  = 36 (SPI 4)
 */
#ifndef ARM_EMU_MACHINE_H
#define ARM_EMU_MACHINE_H

#include "arm64.h"

typedef struct {
    uint64_t uart_base;
    uint64_t timer_base;
    uint64_t gicd_base;
    uint64_t gicc_base;
} armemu_machine_cfg;

typedef struct armemu_machine armemu_machine;

enum { ARMEMU_IRQ_UART0 = 33, ARMEMU_IRQ_TIMER0 = 36 };

armemu_machine *armemu_machine_new(emu64 *e, const armemu_machine_cfg *cfg);
armemu_machine *armemu_machine_default(emu64 *e);   /* 使用默认地址映射 */
void            armemu_machine_free(armemu_machine *m);

/* 推进一拍设备模型（timer/GIC/UART 中断电平汇总）：
 * 诊断探针链式挂 step hook 时复用，替代机器内部注册的 step hook */
void            armemu_machine_tick(armemu_machine *m);

/* 宿主 -> 客户机串口输入（注入一个字符到 RX FIFO） */
int  armemu_uart_putc(armemu_machine *m, char ch);

/* 调试：读取内部状态，name 支持 t0.value/t0.control/t0.ris/t0.load、
 * gic.pending.N/gic.enable.N/gic.active.N/gic.ctlr/gic.pmr；成功返回 0 */
int  armemu_machine_dbg(armemu_machine *m, const char *name, uint64_t *out);

#endif
