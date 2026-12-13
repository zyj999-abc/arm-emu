// simd_rev — TD-03 生成语料（编码见 tools/gen_simd_programs.py）
.org 0x1000
movz x20, #0x7FF0
movz x21, #0
str x21, [x20]
movz x10, #0x2000
.org 0x2000
.word 0x0807060504030201
.word 0x100F0E0D0C0B0A09
.word 0x4C407140  // ld1 {v0.16b}, [x10]
.word 0x4E201801  // rev16 v1.16b, v0.16b
.word 0x0E201802  // rev16 v2.8b, v0.8b
.word 0x6E200803  // rev32 v3.16b, v0.16b
.word 0x6E600804  // rev32 v4.8h, v0.8h
.word 0x2E200805  // rev32 v5.8b, v0.8b
.word 0x2E600806  // rev32 v6.4h, v0.4h
.word 0x4E200807  // rev64 v7.16b, v0.16b
.word 0x4E600808  // rev64 v8.8h, v0.8h
.word 0x4EA00809  // rev64 v9.4s, v0.4s
.word 0x0E20080A  // rev64 v10.8b, v0.8b
.word 0x0E60080B  // rev64 v11.4h, v0.4h
.word 0x0EA0080C  // rev64 v12.2s, v0.2s
movz x21, #1
str x21, [x20]
movz x0, #0x18
svc #0
