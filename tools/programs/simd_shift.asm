// simd_shift — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #0x81
movk x1, #0x7F, lsl #16
movk x1, #0xFF, lsl #32
movk x1, #0x08, lsl #48
str x1, [x10]
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x6F0D0401  // ushr v1.16b, v0.16b, #3
.word 0x4F0D0402  // sshr v2.16b, v0.16b, #3
.word 0x2F0F0403  // ushr v3.8b, v0.8b, #1（Q=0，目的上半为 0）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
