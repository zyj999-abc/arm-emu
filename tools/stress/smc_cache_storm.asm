// smc_cache_storm — 波7c SMC 压力 ②：缓存维护风暴 + 高频块边界跳转/回填
//
// 每轮外层：8 次「改写代码页 slot 并顺序执行」（SMC），随后整组
// IC IVAU/CIVAC、DC CVAU、TLBI VAE1/VMALLE1、AT S1E1R、DSB/ISB，
// 再经 br x10 三级跳板（动态块链接）回到外层。256 轮外层 = 数千次整体
// flush/重翻译与数百次 jump-slot 回填，检查 JIT 与解释器逐输出/逐块等价。
.org 0x1000
    adr   x21, slot
    adr   x22, code_tbl
    adr   x23, exp_tbl
    movz  x19, #0            // 外层计数
    movz  x20, #0            // 校验通过计数
    movz  x24, #0            // 失败标志
    movz  x26, #0x4000       // 数据指针
outer:
    cmp   x19, #512
    b.eq  done
    add   x19, x19, #1
    movz  x18, #0
inner:
    cmp   x18, #8
    b.eq  inner_done
    add   x25, x18, x18
    add   x25, x25, x25      // i*4（表项 4 字节）
    add   x27, x22, x25
    ldr   x3, [x27]
    add   x27, x23, x25
    ldr   w4, [x27]
    str   w3, [x21]          // SMC：改写自身代码页
slot:
    movz  x5, #0             // 运行时被表格首条覆盖
    b     after
after:
    cmp   x5, x4
    b.ne  bad
    add   x20, x20, #1
    add   x18, x18, #1
    b     inner
inner_done:
    // ---- 缓存维护风暴 ----
    adr   x6, slot
    .word 0xD50B7506         // ic ivau x6
    .word 0xD50B7E06         // dc civac x6
    .word 0xD50B7B06         // dc cvau x6
    .word 0xD5088706         // tlbi vae1 x6
    .word 0xD5087806         // at s1e1r x6
    .word 0xD508751F         // ic iallu
    .word 0xD508871F         // tlbi vmalle1
    .word 0xD5033F9F         // dsb sy
    .word 0xD5033FDF         // isb
    // ---- 动态块链接跳板 ----
    adr   x10, hop1
    br    x10
hop1:
    add   x0, x0, #1
    adr   x10, hop2
    br    x10
hop2:
    ldr   x1, [x26]
    add   x1, x1, #2
    str   x1, [x26]
    adr   x10, hop3
    br    x10
hop3:
    b     outer
bad:
    movz  x24, #1
done:
    movz  x0, #0x7FF0
    str   x20, [x0]          // 校验通过数（应为 4096）
    movz  x0, #0x7FF8
    str   x24, [x0]          // 失败标志
    movz  x0, #0x8000
    str   x26, [x0]          // 数据区末值
    movz  x2, #4096        // imm12 上限 4095，4096 须走寄存器比较
    cmp   x20, x2
    b.ne  bad_out
    cmp   x24, #0
    b.ne  bad_out
    movz  x0, #4
    movz  x1, #0x2000
    svc   #0
    b     fin
bad_out:
    movz  x0, #4
    movz  x1, #0x2010
    svc   #0
fin:
    movz  x0, #0x18
    svc   #0

.org 0x2000
.asciz "SMC STORM OK"
.org 0x2010
.asciz "SMC STORM BAD"

.org 0x3000
code_tbl:
.word 0xD2822225
.word 0xD2844445
.word 0xD2800C85   // movz x5,#100（add-imm Rn=31 为 SP，不用 xzr）
.word 0xD281FFE5   // movz x5,#4095
.word 0xAA1F03E5
.word 0xCA1F03E5
.word 0xD28FFFE5
.word 0xD2886425

.org 0x3080
exp_tbl:
.word 0x00001111
.word 0x00002222
.word 0x00000064
.word 0x00000FFF
.word 0x00000000
.word 0x00000000
.word 0x00007FFF
.word 0x00004321
