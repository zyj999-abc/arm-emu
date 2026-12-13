// simd_maxp — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #0x0001
movk x1, #0x8000, lsl #16
movk x1, #0x7FFF, lsl #32
movk x1, #0xFFFF, lsl #48
str x1, [x10]
movz x2, #0xFFFF
movk x2, #0xFFFF, lsl #16
movk x2, #0x0002, lsl #32
movk x2, #0x0000, lsl #48
str x2, [x10, #8]
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x0EA0A401  // smaxp v1.2s, v0.2s, v0.2s
.word 0x0EA0AC02  // sminp v2.2s, v0.2s, v0.2s
.word 0x2EA0A403  // umaxp v3.2s, v0.2s, v0.2s
movz x3, #0x2121
movk x3, #0x2121, lsl #16
movk x3, #0x2121, lsl #32
movk x3, #0x2121, lsl #48
str x3, [x10, #16]
str x3, [x10, #24]
.word 0x3DC00546  // ldr q6, [x10, #16]（常量 0x21 向量）
.word 0x4E26A4C4  // smaxp v4.16b, v6.16b, v6.16b（常量）
.word 0x6E66ACC5  // uminp v5.8h, v6.8h, v6.8h（常量）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
