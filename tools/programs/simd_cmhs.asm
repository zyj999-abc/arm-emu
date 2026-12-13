// simd_cmhs — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #0x80
movk x1, #0x7F, lsl #16
movk x1, #0xFF, lsl #32
movk x1, #0x00, lsl #48
str x1, [x10]
movz x2, #0x01
movk x2, #0x80, lsl #16
str x2, [x10, #8]
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x6E203C01  // cmhs v1.16b, v0.16b, v0.16b（小寄存器）
.word 0x2E203C02  // cmhs v2.8b, v0.8b, v0.8b（Q=0 目的初始 0）
.word 0x4E208803  // cmgt v3.16b, v0.16b, #0
.word 0x4E60A804  // cmlt v4.8h, v0.8h, #0（cmzero 族支持 size=01）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
