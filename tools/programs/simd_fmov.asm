// simd_fmov — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x1, #0x1234
movk x1, #0xABCD, lsl #16
.word 0x9E670020  // fmov d0, x1
.word 0x9E660002  // fmov x2, d0
movz x3, #0x5566
movk x3, #0x1122, lsl #16
.word 0x1E270061  // fmov s1, w3
.word 0x1E260024  // fmov w4, s1
.word 0x9E670062  // fmov d2, x3
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
