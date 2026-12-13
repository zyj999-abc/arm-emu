// simd_fix_d7_postidx — 波3a D1–D9 修复回归语料（编码为 clang --target=aarch64 对拍结果）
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
str x1, [x10, #16]
str x2, [x10, #24]
str x1, [x10, #32]
str x2, [x10, #40]
str x1, [x10, #48]
str x2, [x10, #56]
str x1, [x10, #64]
str x2, [x10, #72]
str x1, [x10, #80]
str x2, [x10, #88]
movz x1, #4625
movk x1, #5139, lsl #16
movk x1, #5653, lsl #32
movk x1, #6167, lsl #48
movz x2, #6681
movk x2, #7195, lsl #16
movk x2, #7709, lsl #32
movk x2, #8223, lsl #48
str x1, [x10, #96]
str x2, [x10, #104]
str x1, [x10, #112]
str x2, [x10, #120]
str x1, [x10, #128]
str x2, [x10, #136]
str x1, [x10, #144]
str x2, [x10, #152]
str x1, [x10, #160]
str x2, [x10, #168]
str x1, [x10, #176]
str x2, [x10, #184]
movz x5, #8
.word 0x3DC00548  // ldr q8, [x10, #0]
.word 0x0CDF7141  // ld1 {v1.8b},[x10],#8（字节排列 bits11:10=00）
.word 0x0CDF7542  // ld1 {v2.4h},[x10],#8（bits11:10=01）
.word 0x0CDF7943  // ld1 {v3.2s},[x10],#8（bits11:10=10）
.word 0x0CDF7D44  // ld1 {v4.1d},[x10],#8（bits11:10=11,Q=0）
.word 0x4CDF7145  // ld1 {v5.16b},[x10],#16
.word 0x4CDF7D46  // ld1 {v6.2d},[x10],#16
.word 0x4CDF7547  // ld1 {v7.8h},[x10],#16
.word 0x0C9F7548  // st1 {v8.4h},[x10],#8（后变址存储）
.word 0x0CC57149  // ld1 {v9.8b},[x10],x5（寄存器后变址）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
