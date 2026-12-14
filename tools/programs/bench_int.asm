// bench_int.asm — 紧整数基准（波5 JIT-01 度量基线）
// 热点循环每条迭代 5 条指令：ADD×3、SUBS、B.NE（与 docs/research/arm64-emulation.md §1 口径一致）。
// 动态指令数 ≈ 5 × 内层迭代数；由外层 763 × 内层 65535 控制总量（≈2.5e8 条）。
.org 0x1000
movz x0, #0              // 累加器（防止被优化认知，语义无关）
movz x1, #763           // 外层次数
outer:
movz x2, #0xFFFF        // 内层 65535 次（movz 清零高位）
inner:
add x0, x0, #1
add x0, x0, #1
add x0, x0, #1
subs x2, x2, #1
b.ne inner
subs x1, x1, #1
b.ne outer
movz x0, #0x18           // SYS_EXIT
svc #0
