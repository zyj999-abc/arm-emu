/* undef_test.S — L4A-02 真实内核验收程序（静态裸 syscall，无 libc）
 *
 * 用途：由 Debian arm64 用户态 /init 以子进程方式执行。执行流程：
 *   dup3(0,1/2) 补齐 stdio → write "WAVE4A-UDF: before udf" → udf #0
 * 若模拟器正确注入 EL1 Undefined Instruction 异常，Linux 会经
 * el0_sync(el0t_64_sync) → do_undefinstr → send_sig(SIGILL) 杀死本进程；
 * 外壳BusyBox sh 的 $? = 128+4 = 132 即证据。若模拟器仍把非法编码当 fatal
 * 停机，整个 run 在 udf 处中断，串口不会再出现后续行。
 * 若意外生还（信号被捕获等），打印 SURVIVED 并 pause。
 */
    .text
    .globl _start
_start:
    mov     x0, #0
    mov     x1, #1
    mov     w8, #24          /* __NR_dup3 */
    svc     #0
    mov     x0, #0
    mov     x1, #2
    mov     w8, #24          /* __NR_dup3 */
    svc     #0

    mov     x0, #1
    adr     x1, msg1
    mov     x2, #msg1len
    mov     w8, #64          /* __NR_write */
    svc     #0

    udf     #0

    mov     x0, #1
    adr     x1, msg2
    mov     x2, #msg2len
    mov     w8, #64          /* __NR_write */
    svc     #0
1:  mov     w8, #34          /* __NR_pause */
    svc     #0
    b       1b

msg1:
    .ascii  "WAVE4A-UDF: before udf\n"
    .equ    msg1len, . - msg1
msg2:
    .ascii  "WAVE4A-UDF: survived udf (unexpected)\n"
    .equ    msg2len, . - msg2
