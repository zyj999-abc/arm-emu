// w26_ldadd — 波26 LSE 原子加（LDADD/LDADDA/LDADDL/LDADDAL）差分语料。
// Unicorn 2.1.4 不支持 LSE（UC_ERR_EXCEPTION），故仅用于 core vs refmodel。
// 语法 LDADD <Rs>, <Rt>, [<Rn>]：Rs=相加源，Rt=旧值目的。
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]              // marker = 0
movz x10, #0x2000
movz x0, #0x22              // 相加源 Rs
.word 0xF820014B            // ldadd x0, x11, [x10]
str x11, [x20]              // 旧值
ldr x12, [x10]
str x12, [x20, #8]          // 新内存值
.word 0xF8E00141            // ldaddal x0, x1, [x10]
str x1, [x20, #16]
ldr x12, [x10]
str x12, [x20, #24]
movz x0, #0x99
.word 0xB8600141            // ldaddl w0, w1, [x10]（32 位回绕）
str x1, [x20, #32]
ldr w12, [x10]
str w12, [x20, #40]
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
.org 0x2000
.word 0x11
.word 0
.word 0
.word 0
