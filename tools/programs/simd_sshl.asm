// simd_sshl — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #0x81
movk x1, #0x02, lsl #16
movk x1, #0xFF, lsl #32
str x1, [x10]
movz x2, #0x02
movk x2, #0xFF, lsl #16
str x2, [x10, #8]
.word 0x4C407141  // ld1 {v1.16b}, [x10]
.word 0x4E224423  // sshl v3.16b, v1.16b, v2.16b
.word 0x6E224424  // ushl v4.16b, v1.16b, v2.16b
.word 0x0E224425  // sshl v5.8b, v1.8b, v2.8b（Q=0 目的初始 0）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
