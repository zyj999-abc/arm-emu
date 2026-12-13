// simd_fix_d8_shift — 波3a D1–D9 修复回归语料（编码为 clang --target=aarch64 对拍结果）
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
.word 0x6F1D0401  // ushr v1.8h,v0.8h,#3
.word 0x6F3B0402  // ushr v2.4s,v0.4s,#5
.word 0x4F1D0403  // sshr v3.8h,v0.8h,#3
.word 0x0F390404  // sshr v4.2s,v0.2s,#7（Q=0,S=32）
.word 0x6F770405  // ushr v5.2d,v0.2d,#9（.Q=1,D=64）
.word 0x0F1C8406  // shrn v6.4h,v0.4s,#4
.word 0x0F388407  // shrn v7.2s,v0.2d,#8（Q=0,S=32）
.word 0x0F0F8408  // shrn v8.8b,v0.8h,#1
.word 0x2F080409  // ushr v9.8b,v0.8b,#8（最大移位）
.word 0x2F10040A  // ushr v10.4h,v0.4h,#16（最大移位）
.word 0x2F20040B  // ushr v11.2s,v0.2s,#32（Q=0 边界）
.word 0x0F20040C  // sshr v12.2s,v0.2s,#32（Q=0 算术右移边界）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
