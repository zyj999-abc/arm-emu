// simd_fix_d1_q0zero — 波3a D1–D9 修复回归语料（编码为 clang --target=aarch64 对拍结果）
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
movz x1, #771
movk x1, #771, lsl #16
movk x1, #771, lsl #32
movk x1, #771, lsl #48
movz x2, #65535
movk x2, #65535, lsl #16
movk x2, #65535, lsl #32
movk x2, #65535, lsl #48
str x1, [x10, #32]
str x2, [x10, #40]
movz x1, #256
movk x1, #770, lsl #16
movk x1, #1284, lsl #32
movk x1, #1798, lsl #48
movz x2, #2312
movk x2, #2826, lsl #16
movk x2, #3340, lsl #32
movk x2, #3854, lsl #48
str x1, [x10, #48]
str x2, [x10, #56]
movz x1, #61166
movk x1, #61166, lsl #16
movk x1, #61166, lsl #32
movk x1, #61166, lsl #48
movz x2, #61166
movk x2, #61166, lsl #16
movk x2, #61166, lsl #32
movk x2, #61166, lsl #48
str x1, [x10, #64]
str x2, [x10, #72]
.word 0x3DC00540  // ldr q0, [x10, #0]
.word 0x3DC00541  // ldr q1, [x10, #16]
.word 0x3DC00542  // ldr q2, [x10, #32]
.word 0x3DC00544  // ldr q4, [x10, #48]
.word 0x3DC0054A  // ldr q10, [x10, #64]
.word 0x3DC0054B  // ldr q11, [x10, #64]
.word 0x3DC0054C  // ldr q12, [x10, #64]
.word 0x3DC0054D  // ldr q13, [x10, #64]
.word 0x3DC0054E  // ldr q14, [x10, #64]
.word 0x3DC0054F  // ldr q15, [x10, #64]
.word 0x3DC00550  // ldr q16, [x10, #64]
.word 0x3DC00551  // ldr q17, [x10, #64]
.word 0x3DC00552  // ldr q18, [x10, #64]
.word 0x3DC00553  // ldr q19, [x10, #64]
.word 0x3DC00554  // ldr q20, [x10, #64]
.word 0x3DC00555  // ldr q21, [x10, #64]
.word 0x3DC00556  // ldr q22, [x10, #64]
.word 0x3DC00557  // ldr q23, [x10, #64]
.word 0x0E20580A  // cnt v10.8b, v0.8b
.word 0x4E205812  // cnt v18.16b, v0.16b
.word 0x2EA11C0B  // bit v11.8b, v0.8b, v1.8b
.word 0x6EA11C13  // bit v19.16b, v0.16b, v1.16b
.word 0x0EA1A40C  // smaxp v12.2s, v0.2s, v1.2s
.word 0x4E61A416  // smaxp v22.8h, v0.8h, v1.8h
.word 0x0E611C0D  // bic v13.8b, v0.8b, v1.8b
.word 0x4E611C14  // bic v20.16b, v0.16b, v1.16b
.word 0x2F1D040E  // ushr v14.4h, v0.4h, #3
.word 0x6F1D0415  // ushr v21.8h, v0.8h, #3
.word 0x0E20880F  // cmgt v15.8b, v0.8b, #0
.word 0x4E208817  // cmgt v23.16b, v0.16b, #0
.word 0x0E040010  // tbl v16.8b, {v0.16b}, v4.8b
.word 0x0E224411  // sshl v17.8b, v0.8b, v2.8b
.word 0x0E205800  // cnt v0.8b, v0.8b（rd==rn 就地）
.word 0x2EA11C00  // bit v0.8b, v0.8b, v1.8b（rd==rn 就地）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
