// dt_fib.asm — 差分对拍：递归 fib(10)（bl/ret/str/ldr/懒V b.lt）
.org 0x1000
movz x0, #10
movz x14, #0xF000
bl fib
cmp x0, #55
b.ne bad
movz x0, #0
svc #0x18
bad:
movz x0, #1
svc #0x18

fib:
cmp x0, #2
b.lt fib_end
sub x14, x14, #32
str x30, [x14]
str x0, [x14, #8]
sub x0, x0, #1
bl fib
str x0, [x14, #16]
ldr x0, [x14, #8]
sub x0, x0, #2
bl fib
ldr x1, [x14, #16]
add x0, x0, x1
ldr x30, [x14]
add x14, x14, #32
fib_end:
ret

bad2:
movz x0, #2
svc #0x18
