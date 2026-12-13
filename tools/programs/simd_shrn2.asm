// simd_shrn2 — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x11, #0x2020
.org 0x2000
.word 0x0807060504030201
.word 0x100F0E0D0C0B0A09
.org 0x2020
.word 0xF0F0F0F0F0F0F0F0
.word 0xF0F0F0F0F0F0F0F0
.word 0x4C407140  // ld1 {v0.16b}, [x10]（源）
.word 0x4C407161  // ld1 {v1.16b}, [x11]（目的预置 F0）
.word 0x4C407162  // ld1 {v2.16b}, [x11]（目的预置 F0）
.word 0x4C407163  // ld1 {v3.16b}, [x11]（目的预置 F0）
.word 0x4F0C8401  // shrn2 v1.8b, v0.8h, #4（低 64 位保持）
.word 0x4F1C8402  // shrn2 v2.4h, v0.4s, #4
.word 0x4F3C8403  // shrn2 v3.2s, v0.2d, #4
.word 0x4F0F8404  // shrn2 v4.8b, v0.8h, #1
.word 0x4F208405  // shrn2 v5.2s, v0.2d, #32（最大移位）
.word 0x0F1C8406  // shrn v6.4h, v0.4s, #4（q=0 高 64 清零）
.word 0x0F3C8407  // shrn v7.2s, v0.2d, #4（q=0 高 64 清零）
.word 0x4F0C8400  // shrn2 v0.8b, v0.8h, #4（rn==rd 就地）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
