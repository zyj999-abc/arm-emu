// simd_shrn — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #17
str x1, [x10, #0]
movz x1, #34
str x1, [x10, #8]
movz x1, #51
str x1, [x10, #16]
movz x1, #68
str x1, [x10, #24]
movz x1, #85
str x1, [x10, #32]
movz x1, #102
str x1, [x10, #40]
movz x1, #119
str x1, [x10, #48]
movz x1, #136
str x1, [x10, #56]
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x0F0C8401  // shrn v1.8b, v0.8h, #4
.word 0x0F0F8402  // shrn v2.8b, v0.8h, #1
.word 0x0F088400  // shrn v0.8b, v0.8h, #8（rn==rd 就地）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
