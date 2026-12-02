// mem_pattern：向 0x3000 起存 16 个 dword（值=16*i+10），校验和应为 2080
.org 0x1000
movz x0, #0x3000
orr x5, xzr, x0      // 指针
movz x1, #0          // i
movz x2, #0          // checksum
loop:
cmp x1, #16
b.eq done
add x3, x1, x1       // 2i
add x3, x3, x3       // 4i
add x3, x3, x3       // 8i
add x3, x3, x3       // 16i
add x3, x3, #10
str x3, [x5]
ldr x4, [x5]
add x2, x2, x4
add x5, x5, #8
add x1, x1, #1
b loop
done:
movz x6, #2080
cmp x2, x6
b.ne bad
movz x0, #4
movz x1, #0x2000
svc #0
b fin
bad:
movz x0, #4
movz x1, #0x2010
svc #0
fin:
movz x0, #0x18
svc #0
.org 0x2000
.asciz "MEM OK"
.org 0x2010
.asciz "MEM BAD"
