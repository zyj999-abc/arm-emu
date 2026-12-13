// simd_fix_d6_ld1multi — 波3a D1–D9 修复回归语料（编码为 clang --target=aarch64 对拍结果）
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
movz x1, #4625
movk x1, #5139, lsl #16
movk x1, #5653, lsl #32
movk x1, #6167, lsl #48
movz x2, #6681
movk x2, #7195, lsl #16
movk x2, #7709, lsl #32
movk x2, #8223, lsl #48
str x1, [x10, #16]
str x2, [x10, #24]
movz x1, #61166
movk x1, #61166, lsl #16
movk x1, #61166, lsl #32
movk x1, #61166, lsl #48
movz x2, #61166
movk x2, #61166, lsl #16
movk x2, #61166, lsl #32
movk x2, #61166, lsl #48
str x1, [x10, #32]
str x2, [x10, #40]
.word 0x3DC00540  // ldr q0, [x10, #0]
.word 0x3DC00541  // ldr q1, [x10, #16]
.word 0x3DC00542  // ldr q2, [x10, #32]
.word 0x3DC00543  // ldr q3, [x10, #32]
.word 0x3DC00545  // ldr q5, [x10, #32]
.word 0x3DC00546  // ldr q6, [x10, #32]
.word 0x3DC00547  // ldr q7, [x10, #32]
.word 0x3DC00548  // ldr q8, [x10, #32]
.word 0x3DC00549  // ldr q9, [x10, #32]
.word 0x3DC0054A  // ldr q10, [x10, #32]
.word 0x3DC0054B  // ldr q11, [x10, #32]
.word 0x3DC0054C  // ldr q12, [x10, #32]
.word 0x0C40A142  // ld1 {v2.8b,v3.8b},[x10]（Q=0 多寄存器）
.word 0x0C402145  // ld1 {v5.8b,v6.8b,v7.8b,v8.8b},[x10]
.word 0x4C40A149  // ld1 {v9.16b,v10.16b},[x10]（Q=1）
.word 0x0C00A14B  // st1 {v11.8b,v12.8b},[x10]（Q=0 存低 8B）
.word 0x4C00A14D  // st1 {v9.16b,v10.16b},[x10]（Q=1 回存）
.word 0x0C40A15F  // ld1 {v31.8b,v0.8b},[x10]（寄存器号 mod 32 回绕）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
