// timer_irq：SP804 定时器 -> GICv2 -> EL1 IRQ 向量 -> IAR/EOIR -> ERET
// 期望在主循环观测到 marker == 36，并打印 "TIMER OK\n"
.org 0x1000
// ---- 提前屏蔽 IRQ，防止配置期间触发 ----
msr daifset, #2
// ---- VBAR_EL1 = 0x1200 ----
movz x5, #0x1200
msr vbar_el1, x5
// ---- 配置定时器：LOAD=200 周期模式 + 中断使能 ----
movz x0, #0x0A00, lsl #16     // 0x0A00_4000（波9 SP804 迁址）
movk x0, #0x4000, lsl #0
movz x1, #200
str x1, [x0]                  // LOAD
movz x1, #0xE0                // ENABLE|PERIOD|IRQENA
str w1, [x0, #8]              // CTRL
// ---- GICD：使能 SPI4（id 36）----
movz x2, #0x0800, lsl #16     // 0x08000000
movz x3, #0x10                // ISENABLER1 bit4
str w3, [x2, #0x104]
movz x3, #1
str w3, [x2]                  // GICD CTLR=1
// ---- GICC：PMR=0，CTLR=1 ----
movz x4, #0x0801, lsl #16     // 0x08010000
movz x5, #0
str w5, [x4, #4]              // PMR
movz x5, #1
str w5, [x4]                  // GICC CTLR=1
// ---- marker 清零 ----
movz x6, #0x3000
str wzr, [x6]
// ---- 解除 IRQ 屏蔽 ----
msr daifclr, #2
wait:
ldr w7, [x6]
cbz w7, wait
// ---- 校验 marker ----
ldr w7, [x6]
cmp w7, #36
b.ne bad
// 打印 "TIMER OK\n"
movz x0, #0x0900, lsl #16
movz w1, #84
str w1, [x0]
movz w1, #73
str w1, [x0]
movz w1, #77
str w1, [x0]
movz w1, #69
str w1, [x0]
movz w1, #82
str w1, [x0]
movz w1, #32
str w1, [x0]
movz w1, #79
str w1, [x0]
movz w1, #75
str w1, [x0]
movz w1, #10
str w1, [x0]
b fin
bad:
movz x0, #0x0900, lsl #16
movz w1, #66                  // 'B'
str w1, [x0]
movz w1, #65                  // 'A'
str w1, [x0]
movz w1, #68                  // 'D'
str w1, [x0]
movz w1, #10
str w1, [x0]
fin:
movz x0, #0x18
svc #0
// ---- IRQ 向量：VBAR+0x280 = 0x1480 ----
.org 0x1480
b irq_handler
.org 0x1300
irq_handler:
movz x10, #0x0801, lsl #16    // GICC
ldr w11, [x10, #0x0C]         // IAR
movz x12, #0x3000
str w11, [x12]                // marker = 中断号
str w11, [x10, #0x10]         // EOIR
movz x13, #0x0A00, lsl #16    // TIMER0 @0x0A00_4000
movk x13, #0x4000, lsl #0
movz w14, #1
str w14, [x13, #0x0C]         // INTCLR
eret
