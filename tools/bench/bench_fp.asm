// 波7a FP/NEON 混合微基准（编码与 tools/fpvec_diff.py 用例同源，供 bench.py --suite fp）
// 循环体：8 条标量 FP + 4 条 NEON FP + 1 条整数向量，另加计数/比较/分支。
movz w2, #0x3F80
.word 0x4E040C40  // dup v0.4s, w2
movz w3, #0x3E80
.word 0x4E040C61  // dup v1.4s, w3
movz w4, #0x4000, lsl #16
.word 0x4E080C82  // dup v2.2d, x4
movz w5, #0x3FC0
.word 0x1E2700A0  // fmov s0, w5
movz w6, #0x4010, lsl #16
.word 0x1E2700C1  // fmov s1, w6
movz w7, #0x4040, lsl #16
.word 0x1E2700E2  // fmov s2, w7
movz x1, #0x8480
movk x1, #0x1e, lsl #16
movz x0, #0
loop:
.word 0x1E212803  // fadd s3, s0, s1
.word 0x1E203863  // fsub s3, s3, s0
.word 0x1E210863  // fmul s3, s3, s1
.word 0x1E211863  // fdiv s3, s3, s1
.word 0x1E21C063  // fsqrt s3, s3
.word 0x1E20C063  // fabs s3, s3
.word 0x1E214063  // fneg s3, s3
.word 0x1E202060  // fcmp s3, s0
.word 0x1A80C064  // fcsel s4, s3, s0, gt
.word 0x4E21D400  // fadd v0.4s, v0.4s, v1.4s
.word 0x6E21DC00  // fmul v0.4s, v0.4s, v1.4s
.word 0x4E62D442  // fadd v2.2d, v2.2d, v2.2d
.word 0x6E62DC42  // fmul v2.2d, v2.2d, v2.2d
.word 0x4EA08423  // add v3.4s, v1.4s, v0.4s
    add x0, x0, #1
    cmp x0, x1
    b.ne loop
    movz x0, #0x18           // SYS_EXIT
    svc #0
