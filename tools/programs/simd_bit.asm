// simd_bit — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #0xF0
movk x1, #0x0F, lsl #16
movk x1, #0xAA, lsl #32
movk x1, #0x55, lsl #48
str x1, [x10]
movz x2, #0xFF
movk x2, #0x00, lsl #16
movk x2, #0xCC, lsl #32
movk x2, #0x33, lsl #48
str x2, [x10, #8]
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x6EA01C01  // bit v1.16b, v0.16b, v0.16b（v1 初值 0）
.word 0x6EA01C02  // bit v2.16b, v0.16b, v0.16b
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
