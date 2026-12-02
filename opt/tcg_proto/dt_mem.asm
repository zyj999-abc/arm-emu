// dt_mem.asm — 差分对拍：ldr/str/ldrb/strb/arrays
.org 0x1000
movz x0, #0          // 校验和
movz x2, #0x4000     // src
movz x1, #8, lsl #16 // dst = 0x80000
movz x3, #0          // i
movz x4, #64
wloop:
cmp x3, #64
b.eq wdone
ldr x5, [x2]
str x5, [x1]
add x0, x0, x5
add x2, x2, #8
add x1, x1, #8
add x3, x3, #1
b wloop
wdone:
// 字节扫描 dst
movz x1, #8, lsl #16
movz x3, #0
bloop:
cmp x3, #512
b.eq bdone
ldrb x5, [x1]
add x0, x0, x5
strb x5, [x1, #1]
add x1, x1, #1
add x3, x3, #1
b bloop
bdone:
cmp x0, #2016
b.ne bad
movz x0, #0
svc #0x18
bad:
movz x0, #1
svc #0x18
