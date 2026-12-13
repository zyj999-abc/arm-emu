// simd_fix_d4_cmgate_bad — 波3a D1–D9 修复回归语料（编码为 clang --target=aarch64 对拍结果）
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
.word 0x2EE88C02  // cmeq v2.2d,v0.2d,v8.2d（Q=0 的 .2d 未定义）
.word 0x2EE88C02  // cmeq v2.2d,v0.2d,v8.2d（Q=0 的 .2d 未定义）
.word 0x2EE88C02  // cmeq v2.2d,v0.2d,v8.2d（Q=0 的 .2d 未定义）
.word 0x2EE88C02  // cmeq v2.2d,v0.2d,v8.2d（Q=0 的 .2d 未定义）
.word 0x2EE88C02  // cmeq v2.2d,v0.2d,v8.2d（Q=0 的 .2d 未定义）
.word 0x2EE88C02  // cmeq v2.2d,v0.2d,v8.2d（Q=0 的 .2d 未定义）
.word 0x2EE88C02  // cmeq v2.2d,v0.2d,v8.2d（Q=0 的 .2d 未定义）
movz x0, #0x18
svc #0
