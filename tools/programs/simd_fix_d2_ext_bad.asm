// simd_fix_d2_ext_bad — 波3a D1–D9 修复回归语料（编码为 clang --target=aarch64 对拍结果）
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
.word 0x2E014002  // ext v2.8b,v0.8b,v1.8b,#8（非法）
movz x0, #0x18
svc #0
