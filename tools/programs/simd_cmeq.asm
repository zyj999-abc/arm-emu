// simd_cmeq — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #0x05
movk x1, #0x00, lsl #16
movk x1, #0x05, lsl #32
movk x1, #0x00, lsl #48
str x1, [x10]
movz x2, #0x05
movk x2, #0x06, lsl #16
str x2, [x10, #8]
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x6E208C01  // cmeq v1.16b, v0.16b, v0.16b（小寄存器，内核门限内）
.word 0x2E208C02  // cmeq v2.8b, v0.8b, v0.8b（Q=0 目的初始 0）
.word 0x4E209803  // cmeq v3.16b, v0.16b, #0
.word 0x4E609804  // cmeq v4.8h, v0.8h, #0（cmeq#0 族支持 size=01）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
