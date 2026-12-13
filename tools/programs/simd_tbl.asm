// simd_tbl — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #0x11
movk x1, #0x11, lsl #16
str x1, [x10]
str x1, [x10, #8]
.word 0x4C407141  // ld1 {v1.16b}, [x10]（表 0x11）
movz x2, #0x22
movk x2, #0x22, lsl #16
str x2, [x10]
str x2, [x10, #8]
.word 0x4C407142  // ld1 {v2.16b}, [x10]（表 0x22）
movz x3, #0x03
movk x3, #0x07, lsl #16
movk x3, #0x1F, lsl #32
str x3, [x10]
movz x4, #0x10
str x4, [x10, #8]
.word 0x4C407144  // ld1 {v4.16b}, [x10]（索引含越界 0x1F）
.word 0x4E042025  // tbl v5.16b, {v1.16b,v2.16b}, v4.16b
.word 0x4E043025  // tbx v5.16b, {v1.16b,v2.16b}, v4.16b（v5 保留初值）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
