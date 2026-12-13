// simd_addv — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #1
str x1, [x10, #0]
movz x1, #2
str x1, [x10, #4]
movz x1, #3
str x1, [x10, #8]
movz x1, #4
str x1, [x10, #12]
movz x1, #5
str x1, [x10, #16]
movz x1, #6
str x1, [x10, #20]
movz x1, #7
str x1, [x10, #24]
movz x1, #8
str x1, [x10, #28]
movz x1, #9
str x1, [x10, #32]
movz x1, #10
str x1, [x10, #36]
movz x1, #11
str x1, [x10, #40]
movz x1, #12
str x1, [x10, #44]
movz x1, #13
str x1, [x10, #48]
movz x1, #14
str x1, [x10, #52]
movz x1, #15
str x1, [x10, #56]
movz x1, #16
str x1, [x10, #60]
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x4E31B801  // addv b1, v0.16b
.word 0x4E71B802  // addv h2, v0.8h
.word 0x4EB1B803  // addv s3, v0.4s
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
