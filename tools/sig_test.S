/* sig_test.S — r50 ⑬：EL0 信号投递 sigframe/sigreturn 最小验收程序（裸 syscall）
 *
 * 流程（无 libc，直接 syscall）：
 *   1) 安装 SIGUSR1(10) handler：sa_flags=SA_RESTORER，restorer=rt_sigreturn
 *   2) 预设 v0/v4 标记值；getpid→kill(getpid(),10)
 *   3) handler 写 "SIG-HANDLER-RAN"，打印 v0 低字节字符，随后 movi v4.16b,#0
 *      （故意破坏被内核保存的 fpsimd），再 rt_sigreturn(139)
 *   4) main 在 kill 返回后写 "SIG-MAIN-AFTER"，打印 v4 低字节：
 *      若 sigframe 保存/恢复正确 → '5'；若 fpsimd 未恢复 → 0（NUL）
 * 判据：串口出现 SIG-HANDLER-RAN 且其后 SIG-MAIN-AFTER + '5'。
 */
    .text
    .globl _start
_start:
    /* ---- 构造 struct kernel_sigaction 到栈上 ---- */
    sub     sp, sp, #64             /* 初始 SP 已 16B 对齐 */
    /* r50 ⑬：先触碰 SP 下方 8KB 栈页——信号帧（含 fpsimd/SVE 上下文）
     * 可能落在尚未按需映射的栈页；内核 setup_rt_frame 经 STTR 写入不会
     * 触发栈扩展，这里主动把这些页 fault in，保证 round-trip 可测。 */
    mov     x0, sp
    sub     x0, x0, #0x2000
    mov     x1, #0
    mov     x2, #0x2000
1:  strb    w1, [x0], #1
    subs    x2, x2, #1
    b.ne    1b
    mov     x0, #0
    mov     x1, #32
    mov     x2, sp
1:  strb    w0, [x2], #1
    subs    x1, x1, #1
    b.ne    1b

    adr     x0, handler
    str     x0, [sp, #0]            /* sa_handler */
    mov     w0, #0x04000000         /* sa_flags = SA_RESTORER */
    str     w0, [sp, #8]
    adr     x0, restorer
    str     x0, [sp, #16]           /* sa_restorer */

    mov     x0, #10                 /* SIGUSR1 */
    mov     x1, sp                  /* act */
    mov     x2, #0                  /* oldact */
    mov     x3, #8                  /* sigsetsize */
    mov     w8, #134                /* __NR_rt_sigaction */
    svc     #0

    /* ---- 预设 v0/v4 = '5' (0x35) ×16（避免未实现的 INS 元素移动指令） ---- */
    mov     w0, #0x35
    dup     v0.16b, w0
    dup     v4.16b, w0

    /* ---- raise SIGUSR1 to self ---- */
    mov     w8, #172                /* __NR_getpid */
    svc     #0
    mov     x19, x0
    mov     x0, x19
    mov     x1, #10
    mov     w8, #129                /* __NR_kill */
    svc     #0

    /* ---- 信号处理并 sigreturn 后应回到这里 ---- */
    mov     x0, #1
    adr     x1, msg_after
    mov     x2, #msg_after_len
    mov     w8, #64
    svc     #0

    /* 打印 v4 低字节：期望 '5'（fpsimd 已恢复） */
    fmov    w2, s4                  /* v4 低字节应为 '5'（若 fpsimd 已恢复） */
    strb    w2, [sp, #48]
    mov     x0, #1
    mov     x1, sp
    add     x1, x1, #48
    mov     x2, #1
    mov     w8, #64
    svc     #0

    /* 正常退出（init 退出 → 内核 panic，可作结束标记） */
    mov     x0, #0
    mov     w8, #93                 /* __NR_exit */
    svc     #0
    b       .

handler:
    sub     sp, sp, #32
    str     q0, [sp, #0]            /* 保存现场向量（含内核 sigframe 之外） */
    mov     x0, #1
    adr     x1, msg_hit
    mov     x2, #msg_hit_len
    mov     w8, #64
    svc     #0
    /* 打印 v0 低字节字符（'5'） */
    fmov    w0, s0
    strb    w0, [sp, #16]
    mov     x0, #1
    mov     x1, sp
    add     x1, x1, #16
    mov     x2, #1
    mov     w8, #64
    svc     #0
    /* 故意破坏 v4，验证 sigreturn 是否恢复 fpsimd */
    movi    v4.16b, #0
    ldr     q0, [sp, #0]
    add     sp, sp, #32
    /* rt_sigreturn：x8=139，无返回 */
    mov     w8, #139
    svc     #0
    b       .

restorer:
    mov     w8, #139
    svc     #0
    b       .

msg_after:
    .ascii  "SIG-MAIN-AFTER\n"
    .equ    msg_after_len, . - msg_after
msg_hit:
    .ascii  "SIG-HANDLER-RAN\n"
    .equ    msg_hit_len, . - msg_hit
