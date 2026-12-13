// simd_zip — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
.org 0x2000
.word 0x0807060504030201
.word 0x100F0E0D0C0B0A09
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x4C407141  // ld1 {v1.16b}, [x10,#16]
.word 0x4E003822  // zip1 v2.16b, v1.16b, v0.16b
.word 0x4E007823  // zip2 v3.16b, v1.16b, v0.16b
.word 0x4E403824  // zip1 v4.8h, v1.8h, v0.8h
.word 0x0E407825  // zip2 v5.4h, v1.4h, v0.4h（Q=0）
.word 0x0E803826  // zip1 v6.2s, v1.2s, v0.2s（Q=0）
.word 0x4EC07827  // zip2 v7.2d, v1.2d, v0.2d（.2d）
.word 0x0E003828  // zip1 v8.8b, v1.8b, v0.8b（Q=0）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
