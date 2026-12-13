// gap_tbl_q0 — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #0x201
movk x1, #0x403, lsl #16
movk x1, #0x605, lsl #32
movk x1, #0x807, lsl #48
str x1, [x10, #0]
movz x2, #0xf0f0
movk x2, #0xf0f0, lsl #16
movk x2, #0xf0f0, lsl #32
movk x2, #0xf0f0, lsl #48
str x2, [x10, #8]
.word 0x4C407142  // ld1 {v2.16b}, [x10]（目的预置脏上半）
.word 0x4C407140  // ld1 {v0.16b}, [x10]（表）
.word 0x4C007141  // ld1 {v1.8b}, [x10]（索引）
.word 0x0E010002  // tbl v2.8b, {v0.8b}, v1.8b（Q=0）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
