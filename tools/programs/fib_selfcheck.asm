// fib_selfcheck：迭代计算 fib，a 最终应为 55（fib(10)）
.org 0x1000
movz x0, #0
movz x1, #1
movz x2, #0
loop:
cmp x2, #10
b.eq done
add x3, x0, x1
orr x0, xzr, x1
orr x1, xzr, x3
add x2, x2, #1
b loop
done:
cmp x0, #55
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
.asciz "FIB OK"
.org 0x2010
.asciz "FIB BAD"
