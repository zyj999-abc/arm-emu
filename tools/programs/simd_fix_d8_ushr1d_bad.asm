// simd_fix_d8_ushr1d_bad — 波3a D1–D9 修复回归语料（编码为 clang --target=aarch64 对拍结果）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #2312
movk x1, #2826, lsl #16
movk x1, #3340, lsl #32
movk x1, #33151, lsl #48
movz x2, #2312
movk x2, #2826, lsl #16
movk x2, #3340, lsl #32
movk x2, #3854, lsl #48
str x1, [x10, #0]
str x2, [x10, #8]
.word 0x3DC00540  // ldr q0, [x10, #0]
.word 0x2F7F0401  // ushr v1.1d,v0.1d,#1（非法）
movz x0, #0x18
svc #0
