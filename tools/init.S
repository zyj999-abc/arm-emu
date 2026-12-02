/* init.S — L3 收尾：initramfs 最小用户态 /init（PID 1）
 * 裸 syscall，无 libc（本机无 aarch64 链接器：clang -c 汇编 +
 * tools/mkinitelf.py 解析 .o 手工构造 ELF64 可执行）。
 * write(1, msg, len) 向 /dev/console 打印里程碑标记，然后 pause()
 * 永久挂起（PID 1 退出会触发内核 panic "Attempted to kill init"）。 */
    .text
    .globl _start
_start:
    /* 内核 console_on_rootfs() 只把 /dev/console 打开为 fd0；
     * dup3(0,1,0)/dup3(0,2,0) 补齐 stdio 后 write(1) 才有去处（r29 实测：
     * 直接 write(1) 得 EBADF，串口无输出） */
    mov     x0, #0
    mov     x1, #1
    mov     w8, #24          /* __NR_dup3 */
    svc     #0
    mov     x0, #0
    mov     x1, #2
    mov     w8, #24          /* __NR_dup3 */
    svc     #0
    /* write(1, msg, msglen) */
    mov     x0, #1
    adr     x1, msg
    mov     x2, #msglen
    mov     w8, #64          /* __NR_write */
    svc     #0
1:  /* pause() 挂起，保持 PID 1 存活 */
    mov     w8, #34          /* __NR_pause */
    svc     #0
    b       1b
msg:
    .ascii "L3-USERLAND: /init is running on arm-emu!\n"
    .equ msglen, . - msg
