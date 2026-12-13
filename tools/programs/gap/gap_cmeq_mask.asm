// gap_cmeq_mask — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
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
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x6E288C02  // cmeq v2.16b, v0.16b, v8.16b（rm=8，内核门拒）
.word 0x6E613C03  // cmhs v3.8h, v0.8h, v1.8h（size=01，内核门拒）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
