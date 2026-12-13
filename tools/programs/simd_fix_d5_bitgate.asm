// simd_fix_d5_bitgate — 波3a D1–D9 修复回归语料（编码为 clang --target=aarch64 对拍结果）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #61680
movk x1, #61680, lsl #16
movk x1, #61680, lsl #32
movk x1, #61680, lsl #48
movz x2, #3855
movk x2, #3855, lsl #16
movk x2, #3855, lsl #32
movk x2, #3855, lsl #48
str x1, [x10, #0]
str x2, [x10, #8]
movz x1, #43690
movk x1, #43690, lsl #16
movk x1, #43690, lsl #32
movk x1, #43690, lsl #48
movz x2, #21845
movk x2, #21845, lsl #16
movk x2, #21845, lsl #32
movk x2, #21845, lsl #48
str x1, [x10, #16]
str x2, [x10, #24]
movz x1, #255
movk x1, #255, lsl #16
movk x1, #255, lsl #32
movk x1, #255, lsl #48
movz x2, #65280
movk x2, #65280, lsl #16
movk x2, #65280, lsl #32
movk x2, #65280, lsl #48
str x1, [x10, #32]
str x2, [x10, #40]
movz x1, #52428
movk x1, #52428, lsl #16
movk x1, #52428, lsl #32
movk x1, #52428, lsl #48
movz x2, #13107
movk x2, #13107, lsl #16
movk x2, #13107, lsl #32
movk x2, #13107, lsl #48
str x1, [x10, #48]
str x2, [x10, #56]
movz x1, #61455
movk x1, #61455, lsl #16
movk x1, #61455, lsl #32
movk x1, #61455, lsl #48
movz x2, #4080
movk x2, #4080, lsl #16
movk x2, #4080, lsl #32
movk x2, #4080, lsl #48
str x1, [x10, #64]
str x2, [x10, #72]
movz x1, #57072
movk x1, #39612, lsl #16
movk x1, #22136, lsl #32
movk x1, #4660, lsl #48
movz x2, #12816
movk x2, #30292, lsl #16
movk x2, #47768, lsl #32
movk x2, #65244, lsl #48
str x1, [x10, #80]
str x2, [x10, #88]
movz x1, #3855
movk x1, #3855, lsl #16
movk x1, #3855, lsl #32
movk x1, #3855, lsl #48
movz x2, #61680
movk x2, #61680, lsl #16
movk x2, #61680, lsl #32
movk x2, #61680, lsl #48
str x1, [x10, #96]
str x2, [x10, #104]
.word 0x3DC00540  // ldr q0, [x10, #0]
.word 0x3DC00541  // ldr q1, [x10, #16]
.word 0x3DC00547  // ldr q7, [x10, #32]
.word 0x3DC00548  // ldr q8, [x10, #48]
.word 0x3DC00549  // ldr q9, [x10, #64]
.word 0x3DC0054A  // ldr q10, [x10, #80]
.word 0x3DC0054F  // ldr q15, [x10, #96]
.word 0x6EA01D02  // bit v2.16b,v8.16b,v0.16b（Rn=8）
.word 0x2EAA1D23  // bit v3.8b,v9.8b,v10.8b（Q=0,Rn=9,Rm=10）
.word 0x6EA71DE4  // bit v4.16b,v15.16b,v7.16b（Rn=15）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
