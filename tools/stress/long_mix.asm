// long_mix — 波7c 长跑稳定性负载：计算 + 访存 + 分支混合，固定指令预算
//
// 外层 1000 × 内层 50000，每内层迭代 8 条指令（LDR/ADD/STR/ADD/ADD/CMP/B.EQ/SUB/CBNZ），
// 约 4e8 条指令。结果只依赖 guest 算术与内存初值，JIT 关/开应逐字节一致；
// 用于 N 轮退出码/_cycles/墙钟/RSS 对照与泄漏观测。
.org 0x1000
    movz  x0, #0            // 累加器
    movz  x22, #0           // 辅助计数
    movz  x23, #0x4000      // 数据指针
    movz  x19, #1000        // 外层
outer:
    movz  x20, #50000       // 内层
inner:
    ldr   x1, [x23]
    add   x1, x1, #1
    str   x1, [x23]
    add   x0, x0, x1
    add   x0, x0, #3
    cmp   x1, #7
    b.eq  skip1
    add   x22, x22, #1
skip1:
    sub   x20, x20, #1
    cbnz  x20, inner
    add   x22, x22, #1
    sub   x19, x19, #1
    cbnz  x19, outer
done:
    movz  x0, #0x7FF0
    str   x22, [x0]         // 辅助计数
    movz  x0, #0x7FF8
    ldr   x1, [x23]
    str   x1, [x0]          // 数据区末值
    movz  x0, #4
    movz  x1, #0x2000
    svc   #0
    movz  x0, #0x18
    svc   #0

.org 0x2000
.asciz "LONG MIX OK"
