// simd_fix_d10e_bad — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
.word 0x0E601801  // rev16 size=01 非法（0x0E601801）
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
