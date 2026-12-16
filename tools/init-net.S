/* init-net.S — 波10：裸 syscall 网络验收程序（作为 /init）
 *
 * 目的：绕开 busybox 中命中模拟器 FP/SIMD 覆盖缺口的 applet，
 * 用最小 arm64 汇编直接驱动 guest Linux 协议栈：
 *   1) UDP 数据报 → 10.0.2.2:9999（后端映射到宿主 127.0.0.1 echo）
 *   2) TCP connect   → 10.0.2.2:8080（后端映射到宿主 HTTP 服务）
 *      send HTTP GET，recv 响应并 hex dump
 * 输出全部经 write(1) 到 /dev/console；结束 pause() 保持 PID1。
 *
 * 单 .text 节（tools/mkinitelf.py 仅支持单节）；缓冲区用栈。
 */
    .text
    .globl _start

/* ---- 小工具：pr(ptr,len) / pr_dec(n) / pr_hex(ptr,n) ---- */
pr:                             /* x1=ptr x2=len */
    mov     x0, #1
    mov     w8, #64             /* __NR_write */
    svc     #0
    ret

pr_dec:                         /* x0 = value (< 1e9) */
    mov     x20, x0
    sub     sp, sp, #16
    mov     x21, sp
    add     x21, x21, #15
    mov     w24, #10
    cbz     x20, l_dec_zero
l_dec_loop:
    udiv    x22, x20, x24
    msub    x23, x22, x24, x20
    add     w23, w23, #48       /* '0' */
    sub     x21, x21, #1
    strb    w23, [x21]
    mov     x20, x22
    cbnz    x20, l_dec_loop
    b       l_dec_out
l_dec_zero:
    mov     w23, #48
    strb    w23, [x21]
l_dec_out:
    mov     x0, #1
    mov     x1, x21
    add     x2, sp, #16
    sub     x2, x2, x21
    mov     w8, #64
    svc     #0
    add     sp, sp, #16
    ret

pr_hex:                         /* x0=ptr x1=len */
    mov     x20, x0
    mov     x21, x1
l_hex_loop:
    cbz     x21, l_hex_done
    sub     sp, sp, #4
    ldrb    w22, [x20], #1
    and     w23, w22, #0xF
    lsr     w24, w22, #4
    adr     x25, hexdigits
    ldrb    w23, [x25, x23]
    ldrb    w24, [x25, x24]
    strb    w24, [sp]         /* 高 nibble 在前 */
    strb    w23, [sp, #1]
    mov     x0, #1
    mov     x1, sp
    mov     x2, #2
    mov     w8, #64
    svc     #0
    add     sp, sp, #4
    sub     x21, x21, #1
    b       l_hex_loop
l_hex_done:
    ret

_start:
    /* 内核只把 /dev/console 打开为 fd0；复制出 stdio */
    mov     x0, #0
    mov     x1, #1
    mov     w8, #24             /* __NR_dup3 */
    svc     #0
    mov     x0, #0
    mov     x1, #2
    mov     w8, #24
    svc     #0

    adr     x1, banner
    mov     x2, #banner_len
    bl      pr
    sub     sp, sp, #1024       /* rx 缓冲 */

    /* ---------- UDP：10.0.2.2:9999 ---------- */
    mov     x0, #2              /* AF_INET */
    mov     x1, #2              /* SOCK_DGRAM */
    mov     x2, #0
    mov     w8, #198            /* __NR_socket */
    svc     #0
    cmp     x0, #0
    b.lt    l_udp_fail
    mov     x19, x0
    adr     x1, lbl_step_sock
    mov     x2, #lbl_step_sock_len
    bl      pr
    mov     x0, x19
    adr     x1, udp_req
    mov     x2, #udp_req_len
    mov     x3, #0              /* flags */
    adr     x4, sa_udp
    mov     x5, #16
    mov     w8, #206            /* __NR_sendto */
    svc     #0
    cmp     x0, #0
    b.lt    l_udp_fail
    adr     x1, lbl_step_sent
    mov     x2, #lbl_step_sent_len
    bl      pr
    mov     x0, x19
    mov     x1, sp
    mov     x2, #512
    mov     x3, #0
    mov     x4, #0
    mov     x5, #0
    mov     w8, #207            /* __NR_recvfrom */
    svc     #0
    cmp     x0, #0
    b.lt    l_udp_fail
    mov     x20, x0             /* n */
    adr     x1, lbl_udp_ok
    mov     x2, #lbl_udp_ok_len
    bl      pr
    mov     x0, x20
    bl      pr_dec
    adr     x1, nl
    mov     x2, #1
    bl      pr
    mov     x0, sp
    mov     x1, x20
    bl      pr_hex
    adr     x1, nl
    mov     x2, #1
    bl      pr
    b       l_udp_end
l_udp_fail:
    adr     x1, lbl_udp_fail
    mov     x2, #lbl_udp_fail_len
    bl      pr
l_udp_end:

    /* ---------- TCP：connect 10.0.2.2:8080 ---------- */
    mov     x0, #2              /* AF_INET */
    mov     x1, #1              /* SOCK_STREAM */
    mov     x2, #0
    mov     w8, #198
    svc     #0
    cmp     x0, #0
    b.lt    l_tcp_fail
    mov     x19, x0
    mov     x0, x19
    adr     x1, sa_tcp
    mov     x2, #16
    mov     w8, #203            /* __NR_connect */
    svc     #0
    cmp     x0, #0
    b.lt    l_tcp_fail
    adr     x1, lbl_tcp_conn
    mov     x2, #lbl_tcp_conn_len
    bl      pr
    mov     x0, x19
    adr     x1, tcp_req
    mov     x2, #tcp_req_len
    mov     x3, #0
    mov     x4, #0
    mov     x5, #0
    mov     w8, #206            /* __NR_sendto == send */
    svc     #0
    mov     x21, #0             /* total rx */
    mov     x22, #0             /* rounds */
l_tcp_recv:
    mov     x0, x19
    add     x1, sp, x21
    mov     x2, #512
    mov     x3, #0
    mov     x4, #0
    mov     x5, #0
    mov     w8, #207
    svc     #0
    cmp     x0, #0
    b.le    l_tcp_report
    add     x21, x21, x0
    add     x22, x22, #1
    cmp     x22, #4
    b.lt    l_tcp_recv
l_tcp_report:
    adr     x1, lbl_tcp_recv
    mov     x2, #lbl_tcp_recv_len
    bl      pr
    mov     x0, x21
    bl      pr_dec
    adr     x1, nl
    mov     x2, #1
    bl      pr
    mov     x0, sp
    mov     x1, x21
    cmp     x1, #128
    b.le    l_hex_len
    mov     x1, #128
l_hex_len:
    bl      pr_hex
    adr     x1, nl
    mov     x2, #1
    bl      pr
    b       l_net_done
l_tcp_fail:
    adr     x1, lbl_tcp_fail
    mov     x2, #lbl_tcp_fail_len
    bl      pr
l_net_done:
    adr     x1, done_lbl
    mov     x2, #done_len
    bl      pr
    add     sp, sp, #1024
l_pause:
    mov     w8, #34             /* __NR_pause */
    svc     #0
    b       l_pause

    /* ---------------- 数据 ---------------- */
    .align 2
banner:
    .ascii "W10-NET: bare-syscall UDP+TCP test start\n"
    .equ banner_len, . - banner
nl:
    .ascii "\n"
lbl_udp_ok:
    .ascii "UDP: recv n="
    .equ lbl_udp_ok_len, . - lbl_udp_ok
lbl_step_sock:
    .ascii "UDP: socket ok\n"
    .equ lbl_step_sock_len, . - lbl_step_sock
lbl_step_sent:
    .ascii "UDP: sent\n"
    .equ lbl_step_sent_len, . - lbl_step_sent
lbl_udp_fail:
    .ascii "UDP: FAIL (socket/send/recv)\n"
    .equ lbl_udp_fail_len, . - lbl_udp_fail
lbl_tcp_conn:
    .ascii "TCP: connect 10.0.2.2:8080 OK\n"
    .equ lbl_tcp_conn_len, . - lbl_tcp_conn
lbl_tcp_recv:
    .ascii "TCP: recv n="
    .equ lbl_tcp_recv_len, . - lbl_tcp_recv
lbl_tcp_fail:
    .ascii "TCP: FAIL (socket/connect)\n"
    .equ lbl_tcp_fail_len, . - lbl_tcp_fail
done_lbl:
    .ascii "W10-NET: done\n"
    .equ done_len, . - done_lbl
hexdigits:
    .ascii "0123456789ABCDEF"
udp_req:
    .ascii "w10-udp-ping"
    .equ udp_req_len, . - udp_req
tcp_req:
    .ascii "GET / HTTP/1.0\r\nHost: gw\r\n\r\n"
    .equ tcp_req_len, . - tcp_req
    .align 2
sa_udp:
    .short 2                    /* AF_INET */
    .byte 0x27, 0x0F            /* 9999 = 0x270F，网络序 */
    .byte 0x0A, 0x00, 0x02, 0x02 /* 10.0.2.2 */
    .zero 8
sa_tcp:
    .short 2
    .byte 0x1F, 0x90            /* 8080 = 0x1F90，网络序 */
    .byte 0x0A, 0x00, 0x02, 0x02
    .zero 8
