// branch_mix：循环 + cbz/cbnz/b.cond 组合，1..10 求和应为 55
.org 0x1000
movz x0, #1          // i
movz x1, #0          // sum
movz x9, #0          // 失败标记
loop:
cmp x0, #11
b.eq check
cbz x9, ok1          // x9==0 -> 走 ok1（cbz 命中）
b bad
ok1:
cbnz x9, bad         // x9!=0 -> bad（此处不应命中）
add x1, x1, x0
add x0, x0, #1
b loop
check:
cmp x1, #55
b.ne bad
cmp x9, #0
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
.asciz "BRANCH OK"
.org 0x2010
.asciz "BRANCH BAD"
