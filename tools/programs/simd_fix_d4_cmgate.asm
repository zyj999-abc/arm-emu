// simd_fix_d4_cmgate — 波3a D1–D9 修复回归语料（编码为 clang --target=aarch64 对拍结果）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
movz x1, #513
movk x1, #1027, lsl #16
movk x1, #1541, lsl #32
movk x1, #2055, lsl #48
movz x2, #2569
movk x2, #3083, lsl #16
movk x2, #3597, lsl #32
movk x2, #4111, lsl #48
str x1, [x10, #0]
str x2, [x10, #8]
movz x1, #513
movk x1, #1027, lsl #16
movk x1, #1541, lsl #32
movk x1, #2055, lsl #48
movz x2, #4369
movk x2, #4369, lsl #16
movk x2, #4369, lsl #32
movk x2, #4369, lsl #48
str x1, [x10, #16]
str x2, [x10, #24]
movz x1, #1800
movk x1, #1286, lsl #16
movk x1, #772, lsl #32
movk x1, #258, lsl #48
movz x2, #3856
movk x2, #3342, lsl #16
movk x2, #2828, lsl #32
movk x2, #2314, lsl #48
str x1, [x10, #32]
str x2, [x10, #40]
movz x1, #0
movz x2, #0
str x1, [x10, #48]
str x2, [x10, #56]
movz x1, #65535
movk x1, #65535, lsl #16
movk x1, #65535, lsl #32
movk x1, #65535, lsl #48
movz x2, #65535
movk x2, #65535, lsl #16
movk x2, #65535, lsl #32
movk x2, #65535, lsl #48
str x1, [x10, #64]
str x2, [x10, #72]
movz x1, #1
movk x1, #1, lsl #32
movz x2, #2
movk x2, #2, lsl #32
str x1, [x10, #80]
str x2, [x10, #88]
.word 0x3DC00540  // ldr q0, [x10, #0]
.word 0x3DC00541  // ldr q1, [x10, #16]
.word 0x3DC00548  // ldr q8, [x10, #32]
.word 0x3DC00549  // ldr q9, [x10, #48]
.word 0x3DC0054A  // ldr q10, [x10, #64]
.word 0x3DC0054F  // ldr q15, [x10, #80]
.word 0x6E288C02  // cmeq v2.16b,v0.16b,v8.16b（Rm=8）
.word 0x6E613C03  // cmhs v3.8h,v0.8h,v1.8h（size=01）
.word 0x2E298C04  // cmeq v4.8b,v0.8b,v9.8b（Q=0,Rm=9）
.word 0x6E2F3C05  // cmhs v5.16b,v0.16b,v15.16b（Rm=15）
.word 0x2E6A8C06  // cmeq v6.4h,v0.4h,v10.4h（size=01,Q=0,Rm=10）
.word 0x6EE88C07  // cmeq v7.2d,v0.2d,v8.2d（.2d 合法）
.word 0x6EE83C09  // cmhs v9.2d,v0.2d,v8.2d（.2d 合法）
.word 0x4EE0980A  // cmeq v10.2d,v0.2d,#0（.2d 合法）
.word 0x4EE0880B  // cmgt v11.2d,v0.2d,#0
.word 0x6EE0880C  // cmge v12.2d,v0.2d,#0
.word 0x4EE0A80D  // cmlt v13.2d,v0.2d,#0
.word 0x6EE0980E  // cmle v14.2d,v0.2d,#0
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
