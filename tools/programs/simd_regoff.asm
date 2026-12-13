// simd_regoff — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #0x7788
movk x1, #0x5566, lsl #16
movk x1, #0x3344, lsl #32
movk x1, #0x1122, lsl #48
str x1, [x10]
.word 0x3D800140  // str q0, [x10]（v0 初值 0）
.word 0x3DC00541  // ldr q1, [x10, #16]
movz x11, #0xDEAD
movk x11, #0xBEEF, lsl #16
.word 0x9E670162  // fmov d2, x11
.word 0x3C9F0142  // stur q2, [x10, #-16]
.word 0x3CDF0143  // ldur q3, [x10, #-16]
movz x3, #8
movz x12, #0xBABE
movk x12, #0xCAFE, lsl #16
.word 0x1E270184  // fmov s4, w12
.word 0xBC237944  // str s4, [x10, x3, lsl #2]
.word 0x3CE34945  // ldr q5, [x10, x3, uxtw]
movz x3, #0xFFF0
movk x3, #0xFFFF, lsl #16
.word 0x3CE3C946  // ldr q6, [x10, x3, sxtw]（32 位符号扩展负偏移）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
