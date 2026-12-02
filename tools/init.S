/* init.S — L3 收尾：initramfs 最小用户态 /init（PID 1）
 * 裸 syscall，无 libc（本机无 aarch64 链接器：clang -c 汇编 +
 * tools/mkinitelf.py 解析 .o 手工构造 ELF64 可执行）。
 * write(1, msg, len) 向 /dev/console 打印里程碑标记，然后 pause()
 * 永久挂起（PID 1 退出会触发内核 panic "Attempted to kill init"）。 */
    .text
    .globl _start
_start:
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
