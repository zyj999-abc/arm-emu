// exc_undef_el0 — 波7c 异常压力：EL0 未定义指令 -> EL1 注入 -> 恢复，与 JIT 交织
//
// EL1 入口构造 SPSR.M=EL0t、ELR=user_entry 后 ERET 降落 EL0（MMU 关闭、恒等
// 映射，JIT 可翻译用户码）。user 循环里反复执行热块（bl work_fn），每轮末尾
// 执行 UDF #0：解释器/JIT 均不翻译该编码，emu64_run 在指令边界按 L4A-02 注入
// EL1 同步 Undefined Instruction（VBAR+0x400）。handler 校验 EC、ELR+4 回跳
// 并计数；第 8 次（最终）异常时由 EL1 handler 直接做 semihost 输出并停机
// （EL0 无法直接 semihost：SVC 会被向量化到 EL1；且本模拟器 ERET 取当前 EL
// 的 SPSR/ELR，EL0 反向 ERET 到 EL1h 会取错 bank——记录为已知限制，见文档）。
// JIT 关/开双跑逐块比对寄存器/NZCV/内存/输出，验证异常注入与翻译缓存不冲突。
.org 0x1000
    movz  x5, #0x1000        // VBAR_EL1（2KB 对齐）
    msr   vbar_el1, x5
    movz  x0, #0             // SPSR_EL1.M = EL0t
    msr   spsr_el1, x0
    adr   x0, user_entry
    msr   elr_el1, x0
    eret

// ---- EL1 同步异常入口（VBAR+0x400 = 0x1400）----
.org 0x1400
    movz  x12, #0x3100       // 专用 scratch（x10/x11 保存）
    str   x10, [x12]
    str   x11, [x12, #8]
    mrs   x10, esr_el1
    mrs   x11, elr_el1
    // EC == 0（ESR < 2^30）检查；用连续翻倍构造 2^30
    movz  x13, #0x4000
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    add   x13, x13, x13
    cmp   x10, x13
    b.hs  bad_ec
    add   x11, x11, #4       // 跳过 UDF
    msr   elr_el1, x11
    movz  x10, #0x3000       // handler 计数
    ldr   w11, [x10]
    add   x11, x11, #1
    str   w11, [x10]
    cmp   w11, #8            // 第 8 次：由 handler 直接报告并停机
    b.eq  final_report
    ldr   x10, [x12]
    ldr   x11, [x12, #8]
    eret
final_report:
    movz  x12, #0x3200       // user 写下的 ok/bad 标志
    ldr   w13, [x12]
    cmp   w13, #0
    b.eq  report_ok
    b     report_bad
bad_ec:
    movz  x0, #0x7FF8
    movz  x1, #0xEE
    str   x1, [x0]
hang:
    b     hang

// ---- EL0 用户码 ----
.org 0x1800
user_entry:
    movz  x19, #0            // 外层计数
    movz  x20, #0            // 结果：7*(1+100)=707
outer:
    cmp   x19, #7
    b.eq  finish
    movz  x21, #500          // 内层热循环
hot:
    movz  x0, #0
    bl    work_fn
    sub   x21, x21, #1
    cbnz  x21, hot
    add   x20, x20, #1
    .word 0x00000000         // udf #0 -> EL1 handler，返回后跳过
    add   x20, x20, #100
    add   x19, x19, #1
    b     outer
finish:
    cmp   x20, #707
    b.ne  bad
    movz  x10, #0x3000
    ldr   x11, [x10]
    cmp   x11, #7            // 已处理 7 次，最终 UDF 是第 8 次
    b.ne  bad
    movz  x0, #0x7FF0
    str   x20, [x0]          // 期望 707
    movz  x0, #0x3200
    movz  x1, #0
    str   x1, [x0]           // ok 标志
    b     final_udf
bad:
    movz  x0, #0x7FF8
    movz  x1, #0xBB
    str   x1, [x0]
    movz  x0, #0x3200
    movz  x1, #1
    str   x1, [x0]           // bad 标志
final_udf:
    .word 0x00000000         // 第 8 次 UDF -> handler 计数满 -> 输出并停机

.org 0x1A00
report_ok:
    movz  x0, #0x7FF8
    movz  x1, #8
    str   x1, [x0]           // handler 计数落盘（期望 8）
    movz  x0, #4
    movz  x1, #0x2000
    svc   #0
    b     fin
report_bad:
    movz  x0, #4
    movz  x1, #0x2010
    svc   #0
fin:
    movz  x0, #0x18
    svc   #0

.org 0x1F00
work_fn:
    add   x0, x0, #7
    ret

.org 0x2000
.asciz "EXC UNDEF OK"
.org 0x2010
.asciz "EXC UNDEF BAD"
