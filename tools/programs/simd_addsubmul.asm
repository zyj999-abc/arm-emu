// simd_addsubmul — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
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
.word 0x4E208422  // add v2.16b, v1.16b, v0.16b
.word 0x6E208423  // sub v3.16b, v1.16b, v0.16b
.word 0x4E209C24  // mul v4.16b, v1.16b, v0.16b
.word 0x4EE08425  // add v5.2d, v1.2d, v0.2d（.2d）
.word 0x6EE08426  // sub v6.2d, v1.2d, v0.2d（.2d）
.word 0x0E208427  // add v7.8b, v1.8b, v0.8b（Q=0）
.word 0x6E608428  // sub v8.8h, v1.8h, v0.8h
.word 0x4EA09C29  // mul v9.4s, v1.4s, v0.4s
.word 0x0E60842A  // add v10.4h, v1.4h, v0.4h（Q=0）
.word 0x0E609C2B  // mul v11.4h, v1.4h, v0.4h（Q=0）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
