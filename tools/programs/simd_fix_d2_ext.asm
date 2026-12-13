// simd_fix_d2_ext — 波3a D1–D9 修复回归语料（编码为 clang --target=aarch64 对拍结果）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #513
movk x1, #1027, lsl #16
movk x1, #1541, lsl #32
movk x1, #2055, lsl #48
movz x2, #2569
movk x2, #3083, lsl #16
movk x2, #3597, lsl #32
movk x2, #4111, lsl #48
str x1, [x10, #0]
str x2, [x10, #8]
movz x1, #62193
movk x1, #62707, lsl #16
movk x1, #63221, lsl #32
movk x1, #63735, lsl #48
movz x2, #65529
movk x2, #65535, lsl #16
movk x2, #65535, lsl #32
movk x2, #65535, lsl #48
str x1, [x10, #16]
str x2, [x10, #24]
.word 0x3DC00540  // ldr q0, [x10, #0]
.word 0x3DC00541  // ldr q1, [x10, #16]
.word 0x6E014002  // ext v2.16b,v0.16b,v1.16b,#8
.word 0x6E010003  // ext v3.16b,v0.16b,v1.16b,#0
.word 0x6E017804  // ext v4.16b,v0.16b,v1.16b,#15
.word 0x6E013805  // ext v5.16b,v0.16b,v1.16b,#7
.word 0x2E011806  // ext v6.8b,v0.8b,v1.8b,#3
.word 0x2E013807  // ext v7.8b,v0.8b,v1.8b,#7（Q=0 上界）
.word 0x2E010008  // ext v8.8b,v0.8b,v1.8b,#0
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
