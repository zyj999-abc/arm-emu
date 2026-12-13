// simd_dup — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #0x7788
movk x1, #0x5566, lsl #16
.word 0x0E010C01  // dup v0.16b, w1
.word 0x0E010C21  // dup v1.8b, w1
movz x2, #0xEF
movk x2, #0xCD, lsl #16
str x2, [x10]
movz x3, #0xAB
str x3, [x10, #8]
.word 0x4C407142  // ld1 {v2.16b}, [x10]
.word 0x4E0C0443  // dup v3.4s, v2.s[1]
.word 0x4E180444  // dup v4.2d, v2.d[1]
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
