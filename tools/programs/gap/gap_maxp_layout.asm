// gap_maxp_layout — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #0x1111
movk x1, #0x1111, lsl #16
movk x1, #0x1111, lsl #32
movk x1, #0x1111, lsl #48
str x1, [x10, #0]
movz x2, #0x2222
movk x2, #0x2222, lsl #16
movk x2, #0x2222, lsl #32
movk x2, #0x2222, lsl #48
str x2, [x10, #8]
movz x1, #0x0
movk x1, #0x8000, lsl #16
movk x1, #0x0, lsl #32
movk x1, #0x8000, lsl #48
str x1, [x10, #16]
movz x2, #0xffff
movk x2, #0x7fff, lsl #16
movk x2, #0xffff, lsl #32
movk x2, #0x7fff, lsl #48
str x2, [x10, #24]
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x4C407141  // ld1 {v1.16b}, [x10,#16]
.word 0x4EA1A402  // smaxp v2.4s, v0.4s, v1.4s
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
