/* boot_test.S — L3.1 引导协议层测试内核
 *
 * 仅使用解释内核已实现的指令子集（与 tools/enc_conformance.py 对拍过的编码）。
 * 由 clang(--target=aarch64) 汇编，tools/linkbin.py 完成重定位并产出裸 Image。
 * 链接基址 = ARMEMU_PHYS_BASE + Image 头 text_offset（linkbin 自动推导），
 * 与 boot.c 的装载地址严格一致。
 *
 * 验证链路：
 *   1. 以 EL2 启动（引导层设置）→ 经 ERET 完成 EL2→EL1 降落
 *   2. 通过 PL011 UART0 @0x09000000 轮询输出横幅与 CurrentEL
 *   3. x0 = DTB 物理地址、x1..x3=0（由 C 驱动端断言校验）
 *   4. 最后经 semihosting SYS_EXIT 停机
 */
    .section .text.boot
    .globl _start

/* ---- arm64 Linux Image 头（偏移 0x00..0x3F，供 boot.c 解析） ---- */
_start:
    b       real_entry                  /* 0x00 code0：跳过头部   */
    .long   0                           /* 0x04 对齐填充          */
    .long   0x00080000                  /* 0x08 text_offset lo（平坦 RAM 0 + 0x80000） */
    .long   0                           /* 0x0C text_offset hi    */
    .long   0                           /* 0x10 image_size（0=用文件大小，linkbin 回填） */
    .long   0                           /* 0x14 image_size hi     */
    .long   0                           /* 0x18 phys_offset lo    */
    .long   0                           /* 0x1C phys_offset hi    */
    .long   0                           /* 0x20                   */
    .long   0                           /* 0x24                   */
    .long   0                           /* 0x28                   */
    .long   0                           /* 0x2C                   */
    .long   0                           /* 0x30                   */
    .long   0                           /* 0x34                   */
    .byte   0x41, 0x52, 0x4D, 0x64      /* 0x38 magic "ARM\x64"  */
    .byte   0, 0, 0, 0                  /* 0x3C 版本/标志保留    */

real_entry:
    movz    x20, #0x0900, lsl #16       /* UART0 基址 0x09000000 */

    /* 打印 "BOOTTEST\n" */
    movz    x0, #:abs_g1_nc:msg_boot
    movk    x0, #:abs_g0_nc:msg_boot
    bl      puts

    /* 读 CurrentEL，应为 EL2（值 8） */
    mrs     x9, currentel
    cmp     x9, #8
    b.eq    drop_to_el1

    /* 不在 EL2：直接报错（引导层应始终以 EL2 启动） */
    movz    x0, #:abs_g1_nc:msg_badel
    movk    x0, #:abs_g0_nc:msg_badel
    bl      puts
    b       halt

drop_to_el1:
    /* EL2→EL1 降落：ELR_EL2=el1_start，SPSR_EL2.M=0b0101(EL1h)，ERET */
    movz    x9, #:abs_g1_nc:el1_start
    movk    x9, #:abs_g0_nc:el1_start
    msr     elr_el2, x9
    movz    x9, #5
    msr     spsr_el2, x9
    eret

el1_start:
    /* 已在 EL1：打印 "EL1 OK\n" */
    movz    x0, #:abs_g1_nc:msg_el1
    movk    x0, #:abs_g0_nc:msg_el1
    bl      puts

    /* CurrentEL 应为 EL1（值 4），输出 '1'+'\n' */
    mrs     x9, currentel
    cmp     x9, #4
    b.ne    halt
    movz    x22, #0x31                  /* '1' */
    str     w22, [x20]
    movz    x22, #0x0A                  /* '\n' */
    str     w22, [x20]

    /* DTB 传递标记输出（x0 的具体值由 C 驱动端断言） */
    movz    x0, #:abs_g1_nc:msg_dtb
    movk    x0, #:abs_g0_nc:msg_dtb
    bl      puts

halt:
    movz    x0, #0x18                   /* semihosting SYS_EXIT */
    svc     #0

/* puts: 打印 NUL 结尾字符串，x0=指针 */
puts:
    ldrb    w22, [x0]
    cbz     x22, puts_done
    str     w22, [x20]
    add     x0, x0, #1
    b       puts
puts_done:
    ret

    .section .rodata
msg_boot:       .ascii "BOOTTEST\n\0"
msg_badel:      .ascii "BAD EL\n\0"
msg_el1:        .ascii "EL2->EL1 DROP OK\n\0"
msg_dtb:        .ascii "DTB PTR OK\n\0"
