// simd_ldst_post — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #0xAA
movk x1, #0xBB, lsl #16
movk x1, #0xCC, lsl #32
movk x1, #0xDD, lsl #48
str x1, [x10]
movz x2, #0x11
movk x2, #0x22, lsl #16
movk x2, #0x33, lsl #32
movk x2, #0x44, lsl #48
str x2, [x10, #8]
movz x5, #0x20
.word 0x4CDFAD40  // ld1 {v0.2d,v1.2d}, [x10], #32
.word 0x4C85AD42  // st1 {v2.2d,v3.2d}, [x10], x5
.word 0x0CDF7D44  // ld1 {v4.1d}, [x10], #8（Q=0 首块）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
