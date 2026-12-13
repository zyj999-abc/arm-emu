// simd_sshl_h — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
.org 0x2000
.word 0x0807060504030201
.word 0x100F0E0D0C0B0A09
.org 0x2010
.word 0x00FE00FF00010002
.word 0x00FD00030080007F
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x4C407141  // ld1 {v1.16b}, [x10,#16]
.word 0x4E614402  // sshl v2.8h, v0.8h, v1.8h（元素整体移位）
.word 0x6E614403  // ushl v3.8h, v0.8h, v1.8h
.word 0x4EA14404  // sshl v4.4s, v0.4s, v1.4s
.word 0x6EA14405  // ushl v5.4s, v0.4s, v1.4s
.word 0x4EE14406  // sshl v6.2d, v0.2d, v1.2d（.2d）
.word 0x6EE14407  // ushl v7.2d, v0.2d, v1.2d（.2d）
.word 0x0E214408  // sshl v8.8b, v0.8b, v1.8b（Q=0 上半清零）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
