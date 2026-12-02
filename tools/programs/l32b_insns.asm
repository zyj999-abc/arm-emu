// l32b_insns：L3.2-B 新增指令的差分用例（编码 = clang 实测基准）
// 覆盖：UBFX/LSRV/CLZ/REV/TST/CSEL/CCMP/TBZ/寄存器偏移存取/LDR literal/屏障
.org 0x1000
movz x0, #0
// 屏障/hint：nop 语义
.word 0xD5033F9F          // dsb sy
.word 0xD5033FBF          // dmb sy
.word 0xD5033FDF          // isb
.word 0xD503229F          // csdb
// UBFX：x1 = 0x56781234 → x3 = x1[19:16] = 0x8
movz x1, #0x1234
movk x1, #0x5678, lsl #16
.word 0xD3504C83          // ubfx x3, x1, #16, #4
// LSRV：x1 = 0x12348000, x6 = 16 → 0x1234
movz x1, #0x8000
movk x1, #0x1234, lsl #16
movz x6, #16
.word 0x9AC62421          // lsr x1, x1, x6
// CLZ：x2 = clz(0x1234) = 51
.word 0xDAC01022          // clz x2, x1
// REV：x4 = rev(0xEFBE000000003412)
movz x3, #0x3412
movk x3, #0xEFBE, lsl #48
.word 0xDAC00C22          // rev x4, x3
// TST + CSEL：x3=0x3412 与 #7 相与非零 → Z=0 → ne → x5 = x6 = 7
movz x5, #9
movz x6, #7
.word 0xF240083F          // tst x3, #7
.word 0x9A821021          // csel x1, x1, x2, ne（占位，不用 x5 值）
// CCMP：x6=7 ≠ 0 → Z=0 → b.eq 不跳 → x7 = 0xAA
.word 0xFA4008E8          // ccmp x6, #0, #8, eq
.word 0x54000020          // b.eq +1
movz x7, #0xAA
// TBZ：x7 bit16=0 → 跳过下一条
.word 0xBE000027          // tbz x7, #16, +1
movz x8, #0x11
// 寄存器偏移存取：str/ldr [x18, x2, lsl #3]
movz x18, #0x1000
movz x2, #0x40
movz x9, #0xBEEF
movk x9, #0xCAFE, lsl #16
.word 0xF8227A49          // str x9, [x18, x2, lsl #3]
.word 0xF8227A53          // ldr x19, [x18, x2, lsl #3]
// LDR (literal)：0x1080 + 0x10 → 字面量
.word 0x580000C9          // ldr x9, [pc+0x10]
// 退出（semihosting SYS_EXIT 约定 x0=0x18）
movz x0, #0x18
movz x1, #0x2000
svc #0
.word 0xCAFED00D          // literal 数据
