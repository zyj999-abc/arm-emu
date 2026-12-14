// smc_selfmod — 波7c SMC 压力 ①：运行时改写自身代码页并立即执行新指令
//
// 每轮把一条新指令字写入代码页内的 slot（str w3,[slotptr]），随后**顺序落入**
// slot 执行；slot 首条被替换、其后 b after 保持不变。即「写代码页 -> 同一
// 块内失效 -> 下一拍取到新指令」。JIT 路径下该 store 经 helper 触发整体 flush
// 并 jit_smc 提前出块；解释器路径经 mem_write 位图 flush。
// 另在写前/写后穿插 IC IALLU/IVAU、DC CVAU/CIVAC、TLBI VAE1/VMALLE1、AT，
// 以及 dsb/isb，验证缓存维护与翻译缓存在同一代码页上反复失效-重建自洽。
.org 0x1000
    adr   x21, slot          // patch 目标地址
    adr   x22, code_tbl
    adr   x23, exp_tbl
    movz  x19, #0            // 迭代计数
    movz  x20, #0            // 校验通过计数
    movz  x24, #0            // 失败标志
loop:
    cmp   x19, #8
    b.eq  done
    add   x25, x19, x19      // i*2
    add   x25, x25, x25      // i*4（表项 4 字节）
    add   x26, x22, x25
    ldr   x3, [x26]          // 新指令字
    add   x26, x23, x25
    ldr   w4, [x26]          // 期望 x5
    // ---- 写前维护半套 ----
    adr   x6, slot
    .word 0xD50B7506       // ic ivau x6
    .word 0xD50B7E06       // dc civac x6
    .word 0xD5088706       // tlbi vae1 x6
    // ---- SMC：改写自身代码页 ----
    str   w3, [x21]
slot:
    movz  x5, #0             // 运行时被表格首条覆盖
    b     after
after:
    // ---- 写后维护半套 ----
    adr   x6, slot
    .word 0xD50B7B06       // dc cvau x6
    .word 0xD5087806       // at s1e1r x6
    .word 0xD508751F         // ic iallu
    .word 0xD508871F         // tlbi vmalle1
    .word 0xD5033F9F         // dsb sy
    .word 0xD5033FDF         // isb
    cmp   x5, x4
    b.ne  mismatch
    add   x20, x20, #1
    add   x19, x19, #1
    b     loop
mismatch:
    movz  x24, #1
done:
    movz  x0, #0x7FF0
    str   x20, [x0]          // marker0 = 校验通过数
    movz  x0, #0x7FF8
    str   x24, [x0]          // marker1 = 失败标志
    movz  x0, #0x8000
    str   x19, [x0]          // 迭代数（低 32 位）
    cmp   x20, #8
    b.ne  bad
    cmp   x24, #0
    b.ne  bad
    movz  x0, #4
    movz  x1, #0x2000
    svc   #0
    b     fin
bad:
    movz  x0, #4
    movz  x1, #0x2010
    svc   #0
fin:
    movz  x0, #0x18
    svc   #0

.org 0x2000
.asciz "SMC SELFMOD OK"
.org 0x2010
.asciz "SMC SELFMOD BAD"

.org 0x3000
code_tbl:
.word 0xD2822225   // movz x5,#0x1111
.word 0xD2844445   // movz x5,#0x2222
.word 0xD2800C85   // movz x5,#100（add-imm 的 Rn=31 是 SP 语义，不能用 xzr）
.word 0xD281FFE5   // movz x5,#4095
.word 0xAA1F03E5   // orr x5,xzr,xzr
.word 0xCA1F03E5   // eor x5,xzr,xzr
.word 0xD28FFFE5   // movz x5,#0x7fff
.word 0xD2886425   // movz x5,#0x4321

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
