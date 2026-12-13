// simd_fix_d9_regoff — 波3a D1–D9 修复回归语料（编码为 clang --target=aarch64 对拍结果）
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
movz x1, #4625
movk x1, #5139, lsl #16
movk x1, #5653, lsl #32
movk x1, #6167, lsl #48
movz x2, #6681
movk x2, #7195, lsl #16
movk x2, #7709, lsl #32
movk x2, #8223, lsl #48
str x1, [x10, #16]
str x2, [x10, #24]
movz x1, #8737
movk x1, #9251, lsl #16
movk x1, #9765, lsl #32
movk x1, #10279, lsl #48
movz x2, #10793
movk x2, #11307, lsl #16
movk x2, #11821, lsl #32
movk x2, #12335, lsl #48
str x1, [x10, #32]
str x2, [x10, #40]
movz x1, #12849
movk x1, #13363, lsl #16
movk x1, #13877, lsl #32
movk x1, #14391, lsl #48
movz x2, #14905
movk x2, #15419, lsl #16
movk x2, #15933, lsl #32
movk x2, #16447, lsl #48
str x1, [x10, #48]
str x2, [x10, #56]
movz x1, #16961
movk x1, #17475, lsl #16
movk x1, #17989, lsl #32
movk x1, #18503, lsl #48
movz x2, #19017
movk x2, #19531, lsl #16
movk x2, #20045, lsl #32
movk x2, #20559, lsl #48
str x1, [x10, #64]
str x2, [x10, #72]
.word 0x3DC00540  // ldr q0, [x10, #0]
.word 0x3DC00541  // ldr q1, [x10, #16]
movz x3, #8
.word 0x3CE3E940  // ldr q0,[x10,x3,sxtx]（opt=7）
.word 0x3CE3F940  // ldr q0,[x10,x3,sxtx #4]（SXTX+LSL#3）
.word 0xFC63E940  // ldr d0,[x10,x3,sxtx]
.word 0xBC63E940  // ldr s0,[x10,x3,sxtx]
.word 0x3C63E940  // ldr b0,[x10,x3,sxtx]
.word 0x7C63E940  // ldr h0,[x10,x3,sxtx]
.word 0x3CA3E941  // str q1,[x10,x3,sxtx]
movz x3, #65528
movk x3, #65535, lsl #16
movk x3, #65535, lsl #32
movk x3, #65535, lsl #48
.word 0x3CA3F941  // ldr q2,[x10,x3,sxtx #4]（Q 缩放指数 4）
.word 0x3CA3F941  // ldr d2,[x10,x3,lsl #3]
.word 0x3CA3F941  // ldr s2,[x10,x3,lsl #2]
.word 0x3CA3F941  // ldr h2,[x10,x3,lsl #1]
.word 0x3CA3F941  // str q1,[x10,x3,sxtx #4]
.word 0x3CE3E942  // ldr q2,[x10,x3,sxtx]（负偏移 -8）
.word 0x3CA3E943  // str q3,[x10,x3,sxtx]（负偏移存储）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
