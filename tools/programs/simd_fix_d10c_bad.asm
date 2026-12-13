// simd_fix_d10c_bad — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
.word 0x0EE08422  // add v2.1d, v1.1d, v0.1d（.1d Q=0 非法）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
