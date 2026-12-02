// fact_selfcheck：factorial(6) = 720
.org 0x1000
movz x0, #6
movz x1, #1
movz x2, #2
loop:
cmp x2, x0
b.gt done
mul x1, x1, x2
add x2, x2, #1
b loop
done:
movz x3, #720
cmp x1, x3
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
.asciz "FACT OK"
.org 0x2010
.asciz "FACT BAD"
