// ldpstp：LDP/STP + ADR/ADRP 差分回归（三实现对拍）
.org 0x1000
movz x2, #0x10         // 基址 0x10（平坦内存低地址区）
movz x0, #0x1111
movk x0, #0x2, lsl #16
movz x1, #0x2222
movk x1, #0x3, lsl #16
stp x0, x1, [x2]       // 存对
ldp x3, x4, [x2]       // 读回应相等
add x2, x2, #0x10
stp x0, x1, [x2], #32   // 存到 [0x20]，x2 += 32
ldp x5, x6, [x2, #-32]  // 负偏移读回
adrp x8, tbl           // x8 = tbl 所在页
adr x9, tbl            // x9 = tbl 地址
ldr x10, [x9]          // 经 adr 取数
cmp x3, x0
b.ne bad
cmp x4, x1
b.ne bad
cmp x5, x0
b.ne bad
cmp x6, x1
b.ne bad
movz x11, #0x2000
cmp x8, x11            // tbl 在 0x2000 页
b.ne bad
ldr x12, [x8]          // 经 adrp 页基址取数
movz x13, #0xBEEF
cmp x12, x13
b.ne bad
movz x0, #4
movz x1, #0x3000
svc #0
b fin
bad:
movz x0, #4
movz x1, #0x3020
svc #0
fin:
movz x0, #0x18
svc #0
.org 0x2000
tbl:
.word 0xBEEF
.org 0x3000
.asciz "LDPSTP OK"
.org 0x3020
.asciz "LDPSTP BAD"
