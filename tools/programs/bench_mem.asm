// bench_mem.asm — 访存混合基准（波5 JIT-01 度量基线）
// 热点循环每条迭代 7 条指令：LDR、ADD、STR、ADD×2、SUBS、B.NE
// （每次迭代 2 次访存，与 docs/research/arm64-emulation.md §1 口径一致）。
// 固定地址 0x3000（RAM），避免指针推进引入额外依赖链。
.org 0x1000
movz x0, #0              // 累加器
movz x3, #0x3000         // 数据地址（RAM）
movz x4, #763            // 外层次数
outer:
movz x2, #0xFFFF        // 内层 65535 次（movz 清零高位）
inner:
ldr x1, [x3]
add x0, x0, x1
str x1, [x3]
add x0, x0, #1
add x0, x0, #1
subs x2, x2, #1
b.ne inner
subs x4, x4, #1
b.ne outer
movz x0, #0x18           // SYS_EXIT
svc #0
