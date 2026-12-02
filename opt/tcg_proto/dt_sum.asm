// dt_sum.asm — 差分对拍：循环求和 1..100（cmp/add/b）
.org 0x1000
movz x0, #0
movz x1, #0
loop:
cmp x1, #100
b.eq done
add x0, x0, x1
add x1, x1, #1
b loop
done:
cmp x0, #4950
b.ne bad
movz x0, #0
svc #0x18
bad:
movz x0, #1
svc #0x18
