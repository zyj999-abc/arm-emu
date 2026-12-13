// simd_ldst_ld1 — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x11, #0x3000
movz x1, #0x11
movk x1, #0x22, lsl #16
movk x1, #0x33, lsl #32
movk x1, #0x44, lsl #48
str x1, [x10]
movz x2, #0x55
movk x2, #0x66, lsl #16
movk x2, #0x77, lsl #32
movk x2, #0x88, lsl #48
str x2, [x10, #8]
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x4C40A141  // ld1 {v1.16b,v2.16b}, [x10]
.word 0x4C00A143  // st1 {v3.16b,v4.16b}, [x10]
.word 0x0C407145  // ld1 {v5.8b}, [x10]（Q=0，首块目的上半初始为 0）
.word 0x0C00214C  // st1 {v12.8b..v15.8b}, [x10]
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
