// gap_ld1_q0_multi — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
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
.word 0x4C407142  // ld1 {v2.16b}, [x10]（预置脏 v2）
.word 0x4C407143  // ld1 {v3.16b}, [x10]（预置脏 v3）
.word 0x0C40A142  // ld1 {v2.8b,v3.8b}, [x10]（Q=0 多寄存器）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
