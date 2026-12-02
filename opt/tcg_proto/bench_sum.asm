// bench_sum.asm — 基准：外层 1000 次 × 内层求和 1..1000（热点循环）
.org 0x1000
movz x9, #0            // 总结果
movz x10, #1000        // 外层次数
outer:
movz x0, #0
movz x1, #0
inner:
cmp x1, #1000
b.eq idone
add x0, x0, x1
add x1, x1, #1
b inner
idone:
add x9, x9, x0
sub x10, x10, #1
cmp x10, #0
b.ne outer
movz x0, #0
svc #0x18
