// simd_fix_d3_maxp — 波3a D1–D9 修复回归语料（编码为 clang --target=aarch64 对拍结果）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #2
movk x1, #1, lsl #32
movz x2, #65535
movk x2, #65535, lsl #16
movk x2, #5, lsl #32
str x1, [x10, #0]
str x2, [x10, #8]
movz x1, #3
movk x1, #4, lsl #32
movz x2, #1
movk x2, #65535, lsl #32
movk x2, #65535, lsl #48
str x1, [x10, #16]
str x2, [x10, #24]
movz x1, #65535
movk x1, #65535, lsl #16
movk x1, #65535, lsl #32
movk x1, #32767, lsl #48
movz x2, #0
movk x2, #32768, lsl #16
movk x2, #1, lsl #32
str x1, [x10, #32]
str x2, [x10, #40]
.word 0x3DC00540  // ldr q0, [x10, #0]
.word 0x3DC00541  // ldr q1, [x10, #16]
.word 0x3DC00546  // ldr q6, [x10, #32]
.word 0x4EA1A402  // smaxp v2.4s,v0.4s,v1.4s
.word 0x4EA1AC03  // sminp v3.4s,v0.4s,v1.4s
.word 0x6EA1A404  // umaxp v4.4s,v0.4s,v1.4s
.word 0x6EA1AC05  // uminp v5.4s,v0.4s,v1.4s
.word 0x0EA1A407  // smaxp v7.2s,v0.2s,v1.2s（Q=0）
.word 0x0EA0ACC8  // sminp v8.2s,v6.2s,v0.2s（极值边界）
.word 0x2EA0A4C9  // umaxp v9.2s,v6.2s,v0.2s（极值边界）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
