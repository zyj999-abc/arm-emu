// gap_sshl_h — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #0x8
movk x1, #0x7, lsl #16
movk x1, #0x6, lsl #32
movk x1, #0x5, lsl #48
str x1, [x10, #0]
movz x2, #0xfffe
movk x2, #0xffff, lsl #16
movk x2, #0xffff, lsl #32
movk x2, #0xffff, lsl #48
str x2, [x10, #8]
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x4C407141  // ld1 {v1.16b}, [x10]（Vm 半字：2,1,-1,-2）
.word 0x4E614402  // sshl v2.8h, v0.8h, v1.8h
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
