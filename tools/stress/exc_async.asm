// exc_async — 波7c 异常压力：异步 IRQ 在 JIT 运行中注入并与翻译缓存交织
//
// 宿主 step_hook 在 pc==main 时调 emu64_raise_irq 共 8 次。注意两种模式的
// hook 粒度不同：解释器逐条退役调用，JIT 在块返回后按 chain_count 批量调用，
// 因此「块正在执行时投递异步异常」的时刻在两条路径上不必逐拍相同；本用例断言
// 的是更强的收敛性质——8 次投递全部被 handler 正确处理、最终架构状态（寄存器/
// NZCV/PC/cycles/内存/输出）与解释器一致，且翻译缓存未受污染。handler 只用
// x12/x13（用户码不使用），避免把瞬时现场写进内存造成无谓差异。
.org 0x1000
    movz  x5, #0x1000
    msr   vbar_el1, x5
    movz  x22, #0           // 结果累加
    movz  x23, #0x4000      // 数据指针
    movz  x19, #0           // 迭代
main:
    add   x19, x19, #1
    cmp   x19, #40
    b.eq  finish
    ldr   x0, [x23]
    add   x0, x0, #1
    str   x0, [x23]
    add   x22, x22, x0
    // 故意制造短基本块，增加块边界与直链机会
    adr   x10, hop1
    br    x10
hop1:
    add   x22, x22, #1
    adr   x10, hop2
    br    x10
hop2:
    add   x22, x22, #1
    b     main
finish:
    movz  x10, #0x3000
    ldr   x11, [x10]        // handler 计数
    cmp   x11, #8
    b.ne  bad
    movz  x0, #0x7FF0
    str   x22, [x0]         // 结果
    movz  x0, #0x7FF8
    str   x11, [x0]         // IRQ 计数（期望 8）
    movz  x0, #4
    movz  x1, #0x2000
    svc   #0
    b     fin
bad:
    movz  x0, #0x7FF8
    movz  x1, #0xAA
    str   x1, [x0]
    movz  x0, #4
    movz  x1, #0x2010
    svc   #0
fin:
    movz  x0, #0x18
    svc   #0

// ---- IRQ 向量：VBAR+0x280 = 0x1280 ----
.org 0x1280
    b     irq_h
.org 0x1300
irq_h:
    movz  x12, #0x3000       // handler 计数（只用 x12/x13，不动用户寄存器）
    ldr   w13, [x12]
    add   w13, w13, #1
    str   w13, [x12]
    eret

.org 0x2000
.asciz "EXC ASYNC OK"
.org 0x2010
.asciz "EXC ASYNC BAD"
