# TD-03：SIMD 独立参考模型差分（第一步交付）

日期：2026-12-13　范围：r34–r50 新增/修复的 AdvSIMD 编码族
波3b（2026-12-13）：实现 D10（ZIP1/ZIP2、REV16/32/64、ADD/SUB/MUL）与
D11（SSHL/USHL 非字节 lane），并实现 SHRN2（q=1）；见 §8。
约束遵守：未 git commit/push。

## 1. 方法与新工具

| 组件 | 路径 | 作用 |
| --- | --- | --- |
| 独立参考执行器 | `tools/simd_ref.py` | 按 ARMv8-A 架构语义实现 SIMD 族，供 `refmodel.py` 逐步调用；与 `core/arm64.c` 无共享代码 |
| 内核向量寄存器导出 | `tools/simd_shim.c` | 只新增 `emu64_simd_dump/fpcr/fpsr` 三个导出，随 `core/*.c` 编入 `build/libsimdshim.so`；`difftest.py` 用其替代 `libarmemu.so` |
| 差分器扩展 | `tools/difftest.py` | 比较 X0–X30、**V0–V31**、NZCV、PC、输出、内存哈希；双侧同判非法视为一致；程序在 `0x7FF0` 写进度标记用于定位 |
| 黄金语义校验 | `tools/simd_oracle_check.py` | refmodel vs Unicorn Engine 2.1.4（QEMU 派生）随机对拍，防止「参考模型自证」 |
| 绿语料生成 | `tools/gen_simd_programs.py` | 生成 `tools/programs/simd_*.asm`（编码公式与 `simd_ref.py` 解码互为对偶） |
| 缺陷探针 | `tools/programs/gap/*.asm` + `tools/simd_gap_probe.py` | 复现下文 D1–D9，只取证不改 core |

关键架构事实（决定了多数缺陷判定）：AArch64 向量数据加工指令在 **Q=0（结果≤64 位）时必须将 Vd 高 64 位置零**。已用 Unicorn 逐族验证（如 `cnt v0.8b` 预置脏上半 → 高 64 归零），非 AArch32 的「保留」。

## 2. 当次命令与日志

```
make diff                                  # 退出码 0；日志 build/simd_diff_final.log
python3 tools/simd_oracle_check.py         # 退出码 0；日志 build/simd_oracle.log
python3 tools/simd_gap_probe.py            # 退出码 0；日志 build/simd_gap.log（副本 build/simd_gap_final.log）
```

计数（原样摘录）：

- `---- 25/25 passed`（25 = 原 9 个整数程序 + 16 个 SIMD 程序）
- `---- 276/276 refmodel==unicorn`
- `---- 15 条探针，日志 build/simd_gap.log`（7 条 SEMANTIC-DIFF、8 条 CORE-REJECT、0 条未预期）

## 3. 覆盖矩阵（指令族 × 用例数 × 结果）

| 指令族 | 绿语料程序（向量操作数） | make diff | oracle | 备注 |
| --- | --- | --- | --- | --- |
| FMOV（GPR↔V 四向） | simd_fmov (4) | PASS | 12/12 随机 | 含 W→S 高 32 清零、D↔X 64 位 |
| CNT | simd_cnt (1) | PASS | 12/12 | Q=0 缺陷见 D1 |
| ADDV（B/H/S） | simd_addv (3) | PASS | 12/12 | |
| LD1/ST1 多结构（无写回） | simd_ldst_ld1 (4) | PASS | 12/12 | Q=0 多寄存器缺陷见 D6 |
| LD1/ST1 后变址（立即/寄存器） | simd_ldst_post (3) | PASS | 12/12 | 字节排列缺口见 D7 |
| CMEQ（寄存器版/#0） | simd_cmeq (4) | PASS | 24/24 | 寄存器版权掩码缺陷见 D4 |
| SHRN | simd_shrn (3) | PASS | 12/12 | 非字节 size 缺陷见 D8；含 rn==rd 就地 |
| BIT | simd_bit (2) | PASS | 12/12 | Q=0/Rn 缺陷见 D1/D5 |
| EXT | gap 探针（绿语料不含） | — | 12/12 | 内核 imm4 译码错位，见 D2 |
| CMHS | simd_cmhs (2) | PASS | 12/12 | 门掩码缺陷见 D4 |
| CMGT/CMGE/CMLT/CMLE #0 | simd_cmhs (2) | PASS | 12/12 | |
| MAXP/MINP | simd_maxp (5) | PASS | 12/12 | 多对布局缺陷见 D3 |
| USHR/SSHR | simd_shift (3) | PASS | 12/12 | 非字节 size 缺陷见 D8 |
| BIC | simd_bic (2) | PASS | 12/12 | Q=0 缺陷见 D1 |
| SIMD LDR/STR imm12、LDUR/STUR imm9、regoff | simd_regoff (8) | PASS | 24/24 | **历史缺陷点 r48/r50 已覆盖并确认修复** |
| DUP（scalar/element） | simd_dup (4) | PASS | 12/12 | 第二步；含 .4s/.2d 元素索引 |
| TBL/TBX | simd_tbl (2) | PASS | 12/12 | Q=0 上半缺陷同 D1 族 |
| SSHL/USHL（按元素宽度 B/H/S/D） | simd_sshl (3) + simd_sshl_h (8) | PASS | 40/40 | 非字节 lane 缺陷 D11 已修复 |
| ZIP1/ZIP2（含 .2d） | simd_zip (8) | PASS | 40/40 | 内核缺失 D10 已修复 |
| REV16/REV32/REV64（全合法排列） | simd_rev (12) | PASS | 40/40 | 内核缺失 D10 已修复 |
| ADD/SUB/MUL（含 .2d、Q=0） | simd_addsubmul (11) | PASS | 40/40 | 内核缺失 D10 已修复 |
| SHRN2（q=1） | simd_shrn2 (8) | PASS | 40/40 | 波3b 新实现；低 64 位保持 |
| SSHLL/SSHLL2/USHLL/USHLL2（B/H/S 源→加宽，Q 选源半区） | fpvec_diff case_neon_longshl (36) | PASS | 36/36 | 波19 新实现；目的排列占满 128 位，Q=0 为「2」后缀而非清零位；immh=0 让路 MOVI/MVNI |
| LD1R/LD2R/LD3R/LD4R（load and replicate，含后变址 imm/reg、Q=0） | fpvec_diff case_neon_ld1r (51) | PASS | 51/51 | 波19 新实现；架构无 ST1R；无写回 Rm!=0 保留编码判非法 |
| MLA/MLS（vector，B/H/S，Vd 累加器） | fpvec_diff case_neon_mla (12) | PASS | 12/12 | 波19 新实现；`.2d` 未分配编码判非法 |

绿语料仅使用内核已正确实现的编码子集；缺陷触发形式全部移到 gap 探针，避免把已知缺陷混入 `make diff`（不伪装通过）。

## 4. 发现的 core 真实缺陷（未修改，仅记录）

行号均为 `core/arm64.c` 当前行。

| 编号 | 位置 | 用例（gap 探针） | 期望（架构/参考模型） | 实际（core） |
| --- | --- | --- | --- | --- |
| D1✅已修复 | 1513（CNT）、1694–1708（BIT 逐 16 字节）、1773（CMxx#0）、1824（MAXP）、1837（BIC）、1924（USHR）；另 SSHL/USHL 同型 | `gap_cnt_q0`、`gap_bit_q0` | Q=0 时 Vd 高 64 位清零 | 保留目的寄存器脏高 64 位（BIT 还多写高 64） |
| D2✅已修复 | 1705 门 `BFE0FC00/2E004000`；1708 `index=(insn>>12)&0xF` | `gap_ext_index`（ext #8，数据 01..08/F0..） | index 取 bits14:11；#8 结果 `F0F0F0F0F0F0F0F0 0102030405060708` | 取 bits15:12 得 4，结果 `05060708F0F0F0F0F0F0F0F0 01020304`；且除 #8 外一律拒识 |
| D3✅已修复 | 1784–1824（成对结果写入 `tmp[2i]/tmp[2i+1]`） | `gap_maxp_layout`（smaxp .4s，两源不同） | 前半=Vn 成对、后半=Vm 成对 | 交错写 `r1,r2,r1,r2…` |
| D4✅已修复 | 1669 `BFFCFC00`、1723 `BFFCFC00` | `gap_cmeq_mask`（cmeq rm=8；cmhs .8h） | size=01/10 与 Rm≥8 合法 | 门强制 size=0 且 Rm<8 → 判非法指令（err=1） |
| D5✅已修复 | 1690 `BF00FF00` | `gap_bit_rn`（bit rn=8） | Rn 为 5 位操作数 | 掩码连 Rn 高两位一并固定 → Rn≥8 判非法 |
| D6✅已修复 | 1580 / 1613 `memcpy(e->fregs[rt], tmp, bytes)` | `gap_ld1_q0_multi`（ld1 {v2.8b,v3.8b}） | v2/v3 各载 8 字节、上半清零 | 16 字节连续 memcpy 进 v2，v3 不更新且 v2 上半含第二结构 |
| D7✅已修复 | 1589 门 `BF800C00/0C800C00` | `gap_post_byte`（ld1 {v1.8b},[x10],#8） | 官方编码 bits11:10=00（字节排列）合法 | 门要求 bits11:10=11 → 判非法（仅 dword 排列可用） |
| D8✅已修复 | 1642–1645（SHRN）、1902–1907（USHR/SSHR） | `gap_shift_size`（ushr .8h #3；shrn .4h #4） | esize/shift 由 immh:immb（bits23:16）最高置位译出 | 误用 bits23:22（恒 0）→ 仅字节 lane 正确，其余判非法/错位 |
| D9✅已修复 | 1392–1397（regoff opt 分支只认 3/2/6） | `gap_regoff_sxtx`（ldr q0,[x10,x3,sxtx]，opt=7） | SXTX 为合法 regoff 选项 | else 分支判非法指令 |
| D10✅已修复（波3b） | 新增 ZIP/REV/ADD-SUB-MUL 三块（`core/arm64.c` 约 1918–2008） | `gap_zip`/`gap_rev`/`gap_addsubmul` | 合法 NEON 主干 | 原一律判非法；现 gap 探针 SEMANTIC-DIFF 且差异明细为空（core==ref） |
| D11✅已修复（波3b） | SSHL/USHL 改按 `size` 元素宽度整体移位（约 2009–2046） | `gap_sshl_h`（sshl .8h，Vm 半字 2,1,-1,-2） | 元素整体移位、移位量取元素低字节 | 逐字节移位：core=`000080008000a000…`，架构=`000880038001a000…`；现 core==ref |

历史缺陷点复核（**已修复，绿语料 PASS**）：r48 的 S 位移位现已细化为 `amt = sh ? (Q?4:size) : 0`（Q 形式访问 16B → 指数 4），由 `str s0,[x0,x3,lsl #2]` 与 `ldr q,[x,#sx]` 覆盖；r50 的负偏移 64 位截断由 `stur/ldur #-16` 与 SXTW(`0xFFFFFFF0`) regoff 覆盖。见 `simd_regoff.asm`。

## 5. Skip 清单（不得伪装通过）

- SHRN2（q=1）：波3b 已实现（core+ref），结果写高 64 位且低 64 位保持 Vd 原值。
- USHR/SSHR 其它移位形式（SHL 等，bits15:10≠000001）：未建模。
- MOVI/DUP/TBL/SSHL/USHL、SIMD LDP/STP：第一步范围外（第二步部分接管）。
- LD1/ST1 单结构（single-structure）形式：未覆盖。
- FP 语义（FADD/FMUL/FCVT/舍入/NaN）：本轮明确 skip，理由是需要完整 IEEE-754 异常/舍入建模，避免未验证结论。

## 6. 第二步（PLAN-NEXT §4.6 P0 NEON 主干）进展

已在 `tools/simd_ref.py` 扩展并接入差分：

- **绿语料闭环**：DUP、TBL/TBX、SSHL/USHL（字节 lane）已有 `make diff` PASS 用例。
- **参考模型 + 黄金校验**：ZIP1/ZIP2、REV16/32/64、ADD/SUB/MUL 已实现并通过 Unicorn 随机对拍（波3a 合计 276/276）；当时内核缺失属 D10，波3b 已补齐，见 §8。
- **明确 skip**：FADD/FMUL/FCVT 本轮 skip——需完整 IEEE-754 舍入/NaN/异常建模，避免未验证结论；MOVI 的 MSL/.2d 移位形式、SIMD LDP/STP、单结构 LD1/ST1 亦未纳入。

## 7. 波3a：D1–D9 修复（2026-12-13，未 git commit/push）

范围：`core/arm64.c`、`tests/test_core.c`、`tools/simd_ref.py`、新增
`tools/programs/simd_fix_*.asm` 与 `tools/simd_targeted_oracle.py`；日志全部落 `build/`。

### 7.1 逐条修复要点（改动描述）

| 编号 | 修复 |
| --- | --- |
| D1 | CNT/BIT/MAXP/MINP/BIC/USHR/SSHR 及 CMxx#0/TBL/SSHL/USHL/EXT 统一为「Vd 先清零，仅写 n=q?16:8」；测试预置脏上半验证高 64 位归零。 |
| D2 | EXT 门改为 `0xBFE08400==0x2E000000`，`index=(insn>>11)&0xF`；`index>=len` 显式非法；Q=0 上半清零。 |
| D3 | MAXP/MINP 目的布局改为前半=Vn 成对结果、后半=Vm 成对结果（Unicorn 实证）。 |
| D4 | CMEQ/CMHS 门改为 `0xBF20FC00`（size/Rm 全自由）；并补 .2d 支持（仅 Q=1）。 |
| D5 | BIT 门收紧为 `0xBFE0FC00==0x2EA01C00`（bits23:21=101、U=1），Rn 全自由；旧门会误收 AND/EOR/BSL/BIF。 |
| D6 | LD1/ST1 多结构改逐寄存器搬运（per=q?16:8，reg=(rt+i)&31），加载整寄存器清零。 |
| D7 | 后变址门改为 `0xBF800000==0x0C800000`，不再固定 bits11:10=11，四种排列均合法。 |
| D8 | SHRN/USHR esize/shift 改由 imm=bits22:16 最高置位译出（k=max(0,hb−3)）；SHRN Q=0 仅产生 8/lb 个目的 lane、其余保持零；USHR esz=64 要求 Q=1。refmodel `_shrn` 同步修正越界扩展问题。 |
| D9 | regoff 增加 opt=7 SXTX（与 opt=3 同为 64 位左移）；另修 Q 形式缩放指数（Q=4，旧码取 size=0 致不移位）。 |

附加修正：
- SIMD regoff 的 S 位移位按访问宽度：Q=4、D=3、S=2、H=1、B=0。
- `tests/test_core.c` 中依赖旧缺陷语义的断言已更新：CNT Q=0 清零、ADDV 期望 0x38→0x40、MAXP 块布局、BIC/TBL/SSHL/CMLT 高 64 位清零；并纠正两个错误用例编码——未分配 BIT `0x6E001C22`→`0x6EA01C22`，Rm 字段错标的 EXT `0x6E104022`→`0x6E014022`。

### 7.2 验证命令与计数（原样摘录）

```
make check                 # RC=0；日志 build/check_final.log（test_core failures=0、memguard failures=0）
make diff                  # RC=0；日志 build/simd_diff_final.log；---- 38/38 passed
python3 tools/simd_oracle_check.py      # RC=0；日志 build/simd_oracle.log；---- 276/276 refmodel==unicorn
python3 tools/simd_targeted_oracle.py   # RC=0；日志 build/simd_targeted_oracle.log；---- 860/860 refmodel==unicorn
python3 tools/simd_gap_probe.py         # RC=0；日志 build/simd_gap.log；15 条探针
```

- 38 = 原 25 + 新增 13 个 `simd_fix_*` 回归程序（每个 D1–D9 均有正常+边界；含 4 个“两侧同判非法”边界）。
- 定向 oracle 覆盖 D1–D9 全部 clang 基准编码（含 .2d、负偏移、最大/最小移位）各 10 随机态。
- gap 探针：D1–D9 对应探针均变为 `SEMANTIC-DIFF` 且差异明细为空（即 core==ref）；D10 仍 CORE-REJECT，D11 仍残留 lane 宽度差异。

### 7.3 架构判定说明（不改/拒绝的依据）

- **CMEQ/CMHS/CMxx#0 的 .2d 是合法编码**：clang 可汇编，Unicorn 对 Q=1 执行并给出逐 64 位 lane 正确比较；Q=0 的 .2d 编码 Unicorn 返回 SIGILL。据此 ref/core 放开 Q=1、拒绝 Q=0。
- **BIT 旧门过松**：bits23:21/U 未固定会吞下 AND/EOR/BSL/BIF 等其它逻辑编码，故必须收紧到精确 BIT 编码而非只放 Rn。
- **`ushr .1d`（Q=0,esz=64）、`ext` Q=0 index≥len、`cmeq .2d` Q=0**：架构未定义/保留，core 与 ref 同判非法；其中 `cmeq .2d` Q=0 已由 Unicorn SIGILL 佐证。
- **SHRN immh=0 的字 `0x0F008401`**：capstone 反汇编为 `movi v1.4h,#0`，属 MOVI 编码空间（MOVI 块先于 SHRN 命中），不作为 SHRN 非法用例。
- **SHRN2（q=1）**：波3a 时 core/ref 同判非法；波3b 已实现（见 §8），低 64 位保持 Vd 原值经 Unicorn 实证。

### 7.4 仍待办

- D10/D11 已由波3b 完成（见 §8），SHRN2 已实现。
- SIMD LDP/STP、单结构 LD1/ST1、FP 语义继续 skip。
- 残留风险：MOVI 编码空间与 SHRN/SHRN2 的 immh=0 字重叠（如 `0x4F008420`）。
  内核 MOVI 块先于 SHRN 命中并按 MOVI 执行，而 refmodel 未实现 MOVI，
  两者对这类字的判定可能不一致；本波测试刻意避开该重叠区，留待后续统一
  MOVI/refmodel 后再闭合。

## 8. 波3b：D10/D11/SHRN2（2026-12-13，未 git commit/push）

范围：`core/arm64.c`、`tools/simd_ref.py`、`tools/gen_simd_programs.py`、
`tools/simd_oracle_check.py`、`tools/simd_targeted_oracle.py`、
`docs/research/simd-diff.md`、`README.md`；日志全部落 `build/`。

### 8.1 实现与语义校准

| 项 | 处理 |
| --- | --- |
| D10 ZIP1/ZIP2 | 内核新增块：门 `0xBF20FC00==0x0E003800/0x0E007800`，bit14 区分 ZIP1/2；`.2d`（size=11）仅 Q=1；lane 2e 取 Vn 第 e（ZIP1）或第 half+e（ZIP2）个元素，2e+1 取 Vm 同序号。 |
| D10 REV16/32/64 | 内核新增块：bit31=0、bits28:24=01110、bit21=1、bits20:16=0、op15:10=000110/000010；U+size 定形式（REV16 U=0/size=00，REV32 U=1/size<=01，REV64 U=0/size<=10）；语义为 block 内反转 nelem 个 esz 位元素。同时修正 ref `_rev` 只覆盖单一 size 的缺陷。 |
| D10 ADD/SUB/MUL | 内核新增块：门 `0x9F20FC00==0x0E208400`（ADD/SUB，U 选 SUB）/ `==0x0E209C00`（MUL，bit12 区分）；逐 lane 加/减/乘并按 lb 截断；`.2d` 仅 Q=1，MUL 无 `.2d`。 |
| D11 SSHL/USHL | 内核改为按 `size` 元素宽度整体移位：移位量取 Vm 对应元素最低有效字节的 int8；左移超宽全 0，右移区分 USHL 逻辑/SSHL 算术，负移位超宽按符号全 0/全 F；`.2d` 仅 Q=1。 |
| SHRN2（q=1） | core/ref 均实现：门扩展为 `0x0F008400`/`0x4F008400`；结果写高 64 位，**低 64 位保持 Vd 原值**（Unicorn 实证，非清零）；rn==rd 就地安全。 |

参考模型同步收紧/补齐：`_zip` 允许 Q=1 `.2d`；`_addsubmul` 拒绝 q=0 `.1d` 与 MUL `.2d`；`_sshl_ushl` 拒绝 q=0 `.1d`；`_rev` 重写为全排列严格解码；`_shrn` 支持 q=1 并保留低半。

### 8.2 验证命令与计数（原样摘录）

```
make check                 # RC=0；日志 build/check_final.log（test_core failures=0、memguard failures=0）
make diff                  # RC=0；日志 build/simd_diff_final.log；---- 49/49 passed
python3 tools/simd_oracle_check.py       # RC=0；---- 276/276 refmodel==unicorn（副本 build/simd_oracle_276.log）
PER_FAM=40 python3 tools/simd_oracle_check.py   # RC=0；build/simd_oracle.log；---- 920/920 refmodel==unicorn
python3 tools/simd_targeted_oracle.py    # RC=0；build/simd_targeted_oracle.log；---- 1340/1340 refmodel==unicorn
python3 tools/simd_gap_probe.py          # RC=0；build/simd_gap.log；15 条探针全部 SEMANTIC-DIFF 且差异明细为空
python3 tools/simd_rand_core_ref.py      # RC=0；build/simd_rand_core_ref.log；---- 880/880 core==ref
```

- 49 = 波3a 38 + 波3b 新增 11 个绿语料程序（simd_zip/simd_rev/simd_addsubmul/
  simd_sshl_h/simd_shrn2 与 6 个 `simd_fix_d10*_bad`/`simd_fix_d11_bad`）。
- 定向 oracle 在 D1–D9 基础上新增 ZIP/REV/ADD-SUB-MUL/SSHL-H/SHRN2 的 clang
  基准编码与非法边界（各 10 随机态），860→1340。
- `tools/simd_rand_core_ref.py`：随机寄存器/数据下 880/880 core==ref，覆盖
  rn==rm/rd 就地与非法边界（SEED 默认 31337，可复现）。

### 8.3 架构判定（Unicorn 实证）

- `zip1 v2.2d,...=0x4EC03822` 可汇编且 Unicorn 合法执行，故 ref 原先「ZIP 无 .2d」为错，已放开 Q=1。
- `add/sub v*.2d` 合法而 `.1d`（Q=0,size=11）Unicorn SIGILL；`mul .2d` 亦 SIGILL，均已在 core/ref 同判非法。
- `sshl/ushl .2d`（0x4EE14402/0x6EE14402）合法，`.1d` SIGILL。
- SHRN2 低 64 位为**保持**而非清零：Unicorn 对预置脏低半的 Vd 执行后低半不变，高半写入窄化结果；ref/core 按此对齐。
- REV32/REV64 的 size=00/01/10 排列语义不同（如 rev32 .16b 逐字节反转 4 字节、rev32 .8h 交换半字），已由 Unicorn 920/920 随机对拍固化。

### 8.4 仍待办

- MOVI 编码空间与 SHRN immh=0 的重叠（见 §7.4 残留风险）。
- SIMD LDP/STP、单结构 LD1/ST1、FP 语义继续 skip。

## 9. 波27：ARMv8 加密扩展（AES/SHA1/SHA256）（2026-12-19，未 git commit/push）

范围：`core/arm64.c`（NF_AES/NF_SHA1/NF_SHA256 门与执行体）、
`tools/simd_ref.py`（`_crypto` 独立模型）、`tools/crypto_diff.py`
（原 PMULL 差分脚本扩展）、`tools/crypto_qemu.py`（qemu-user 金标执行器）、
`tests/test_core.c::test_w27_crypto`；日志全部落 `build/`。

### 9.1 编码族（clang `-march=armv8-a+crypto` 基准，掩码经寄存器全组合扫描拟合）

| 族 | 指令 | 基字（Rd=Rn=Rm=0） | 门掩码 |
| --- | --- | --- | --- |
| AES | AESE/AESD/AESMC/AESIMC | 0x4E284800 / 0x4E285800 / 0x4E286800 / 0x4E287800 | 0xFFFFFC00（bits[20:16] 固定 0，第二源在 Rn） |
| SHA1 | SHA1C/P/M/SU0 | 0x5E000000 / 0x5E001000 / 0x5E002000 / 0x5E003000 | 0xFFE0FC00（Rm 自由） |
| SHA1 | SHA1H/SU1 | 0x5E280800 / 0x5E281800 | 0xFFFFFC00（无 Rm 域） |
| SHA256 | SHA256H/H2/SU1 | 0x5E004000 / 0x5E005000 / 0x5E006000 | 0xFFE0FC00 |
| SHA256 | SHA256SU0 | 0x5E282800 | 0xFFFFFC00 |

证据：`build/w27/enc.S`、`enc2.S`、`sweep.S/.o`（GNU as/clang 产物），
逐指令反汇编核对（capstone 5.0.7）。

### 9.2 语义与实现要点

- AESE = ShiftRows(SubBytes(Vd^Vn))；AESD = InvShiftRows(InvSubBytes(Vd^Vn))
  （SB/ISR 与 SR 逐字节可交换，顺序无关）；AESMC/AESIMC = Vd=MixColumns/
  InvMixColumns(**Vn**)——双操作数形式的第二源编码在 **Rn** 域，rd 可与 rn 不同
  （由 clang 编码 + QEMU `crypto_helper.c` 交叉确认，实测纠正过 rm 误读）。
- SHA1C/P/M 一次完成 4 轮并**回写 Vn.S[0]**（读改写副作用，QEMU
  `crypto_sha1_3reg`）；SHA1H/SU1/SHA256SU0 第二源同属 Rn 域。
- SHA256SU1 的 d2/d3 依赖**更新后**的 d0/d1（顺序敏感），已按 QEMU 伪代码逐行实现。

### 9.3 验证计数（当次命令与日志）

```
python3 tools/crypto_diff.py 80 > build/w27-crypto-diff.log
  PMULL/PMULL2: tested=160 refmodel_mismatch=0        （回归）
  AES/SHA1/SHA256: tested=1120 refmodel_mismatch=0   （随机/全零/全FF/单位置位/寄存器别名，含 rd≠rn）
  qemu 交叉验证: checked=0（本容器 qemu-user 执行前静默 exit(1)，见 §9.4）
  AES KAT (FIPS-197 + cryptography 随机): ok=83 fail=0
  SHA KAT (FIPS-180 长度组 0..1000 + 标准串): ok=35 fail=0
./build/test_core > build/w27-testcore.log   # failures = 0（含 test_w27_crypto）
```

KAT 组合口径：AES-128/192/256 ECB 加解密由 AESE/AESD/AESMC/AESIMC 语义逐轮
组合后与 `cryptography` 及 FIPS-197 Appendix C 已知答案对照；SHA1/SHA256 压缩
轮用 SHA1C/P/M、SHA256H 语义逐轮组合，消息调度独立展开，对拍 `hashlib` 与
FIPS-180 标准串，覆盖长度 0/1/55/56/57/63/64/65/119/120/127/128/1000。

### 9.4 金标准可得性（如实记录）

- Unicorn 2.1.4 对该族抛 `UC_ERR_EXCEPTION`（不支持加密指令），不可作金标准。
- qemu-aarch64-static 8.2.2 二进制可用（`-version`/`-cpu help` 正常），但
  加载任何 AArch64 ELF 后、翻译首个 TB 前静默 `exit_group(1)`，无 stderr
  （ptrace 追踪证据：`build/w27/qemu-blocked.txt`；`-d page` 日志止于
  `host mmap_min_addr`）。故 QEMU 侧只采用其**源码语义**
  （`target/arm/tcg/crypto_helper.c`，副本 `build/w27/qemu_crypto_helper.c`）
  作架构基准，运行期交叉验证记 skip，不以 refmodel 自证冒充。
- 端到端外部 KAT 由 Android 侧 `boringssl_self_test64`（经 libcrypto.so，
  静态扫描含 1000 条本族指令，见 `build/w27/libcrypto-scan.txt`）承担。

### 9.5 Skip / 残留

- SHA1SU0/SHA1SU1/SHA1H/SHA256SU0/SHA256SU1/SHA256H2 未做「OpenSSL 风格
  汇编调度序列」端到端复算（生成器循环的 f/K 分组语义存疑，未强行解释）；
  以随机差分 + QEMU 源码 + clang 编码支撑。
- qemu-user 运行期金标缺失（环境），已在 §9.4 留证。
- SM3/SM4/SHA512（ARMv8.2/8.4）未实现，保持显式非法。

### 9.6 真实 CE 代码闭环（本波关键纠正）

启用 `id_aa64isar0=0x1120` 让内核置 HWCAP 后，Android init 早期
`libcrypto` 自检实际执行 CE 路径并给出 KAT 失败（`SHA-1 KAT failed.`，
期望 `94 19 55 93 ...`），据此定位两处语义偏差并以真实机器码闭环：

| 项 | 原实现（据 QEMU helper 阅读） | 纠正后（真实 BoringSSL CE 数据流实测） |
| --- | --- | --- |
| SHA1SU0 | 仅更新 lane0/1：`o0=d1^d0^m0, o1=n0^d1^m1` | **四 lane**：`o_i = D_i ^ D_{i+2} ^ M_i`（D=Vd||Vn） |
| SHA1C/P/M | 回写 Vn.S[0] | **不回写 Vn**（BoringSSL/OpenSSL CE 用 sha1h 显式维护 E） |

验证工具 `tools/crypto_guest_kat.py`：把 GSI `libcrypto.so` 的
`sha1_block_armv8`(文件偏移 0x138c40) 与 `sha256_block_armv8`(0x139c80)
真实机器码提取到模拟器内存直跑，对拍 `hashlib`——两者均 **MATCH**
（`build/w27-guest-kat.log`）；同批还确认 AESE/AESD/AESMC/AESIMC、
SHA1H/SU1/H2/SU0/SU1 的真实用法。QEMU 源码 `crypto_helper.c` 的 SU0
只更新两 lane，与真实硬件/BoringSSL 行为不符；本波以真实 CE 代码为金标。

## 10. 波41：SIMD/标量指令全量差分审计（负载无关，2026-12-22）

范围：`core/arm64.c`、`tools/simd_shim.c`、`tests/test_core.c`、新增
`tools/w41_simd_diff.py`；日志 `build/w41/`。未 git commit/push，未改 GSI。

### 10.1 方法

- 工具 `tools/w41_simd_diff.py`：单指令程序（可选 `msr nzcv` 前置），
  经 `libsimd_shim.so` 注入 V0–V31/FPSR（新增 `emu64_simd_set`/
  `emu64_fpsr_set` 导出，不改 core），与 Unicorn 2.x 对照
  X1–X30、V0–V31、NZCV、FPSR、PC；双侧同判非法视为一致并单列。
- 编码器自检：125/125 与 clang `--target=aarch64-linux-gnu
  -march=armv8.2-a+fp16+crypto` 汇编基准逐字一致（`build/w41/enc_ref.S/o`）。
- 终审命令：`python3 tools/w41_simd_diff.py --rounds 120 --seed 4141`
  → `build/w41/audit-final.log`：**12458 例，0 分歧**（12337 语义一致 +
  121 双侧同判非法，日志行 `---- 12337/12458`）。
  每族 directed + 120 随机，全部 ≥120。

### 10.2 覆盖矩阵（用例数 × 分歧）

| 族 | 例数 | 分歧 | | 族 | 例数 | 分歧 |
| --- | --- | --- | --- | --- | --- | --- |
| add | 121 | 0 | | cmgt0 | 120 | 0 |
| sub | 120 | 0 | | cmge0 | 120 | 0 |
| mul | 120 | 0 | | cmlt0 | 120 | 0 |
| mla/mls | 120/120 | 0 | | cmle0 | 120 | 0 |
| and/bic/orr/orn/eor/bsl/bit3/bif | 各120 | 0 | | neg | 121 | 0 |
| cmeq_r/cmhs/cmhi/cmgt/cmge/cmtst | 各120 | 0 | | addv | 121 | 0 |
| smaxp/sminp/umaxp/uminp | 各120 | 0 | | saddlv/uaddlv/smaxv/umaxv/sminv/uminv | 各120 | 0 |
| addp | 120 | 0 | | saddlp/uaddlp/sadalp/uadalp | 各120 | 0 |
| fadd_v/fsub_v/fmul_v | 121/121/121 | 0 | | faddp/fmaxp/fminp | 121/120/120 | 0 |
| fcmeq_v/fcmgt_v/fcmge_v | 各120 | 0 | | fmaxnmp/fminnmp | 各120 | 0 |
| fcmeq0_v/fcmgt0_v/fcmge0_v | 各120 | 0 | | fmaxv/fminv | 121/120 | 0 |
| fabs_v/fneg_v | 各120 | 0 | | fmaxnmv/fminnmv | 各120 | 0 |
| ext | 120 | 0 | | fmov_imm/fmov_reg | 122/120 | 0 |
| zip1/zip2/uzp1/uzp2/trn1/trn2 | 各120 | 0 | | fadd_s/fsub_s/fmul_s/fdiv_s | 121/120/120/121 | 0 |
| uaddw | 121 | 0 | | fsqrt_s/fabs_s/fneg_s | 121/120/120 | 0 |
| smull/umlal/umull/umlal2 | 121/120/120/120 | 0 | | fconv_sd | 120 | 0 |
| pmull_byte/pmull_1q | 各120 | 0 | | scvtf/ucvtf | 125/125 | 0 |
| ushr/sshr | 132/132 | 0 | | scvtf_r/ucvtf_r | 各120 | 0 |
| shl | 126 | 0 | | fcvtz/fcvtz_r | 123/120 | 0 |
| shrn | 129 | 0 | | frint | 127 | 0 |
| sshll/ushll | 129/129 | 0 | | fcmp/fccmp | 121/121 | 0 |
| cmeq0 | 121 | 0 | | fmadd/fcsel/fmaxmin | 各121 | 0 |

合计 103 族 12458 例；语义分歧 0（其中 121 例双侧同判非法）。

### 10.3 修复的确定性缺陷（按编码定位）

| # | 位置（core/arm64.c 现行行） | 缺陷 | 最小复现（修复前→后） |
| --- | --- | --- | --- |
| W41-1 | 7416（ADDV 门 `0xBF3FB800`→`0xBF3FFC00`） | ADDV 门未固定 bits15:10，ADDP/成对族被截获按跨 lane 求和 | `addp v*.2s` core=跨 lane 和 → Unicorn=成对和；改门后一致 |
| W41-2 | 7680（long 乘 `src_off=q?n:0`→`8/lb`） | SMULL2/UMLAL2/UMULL2/UMLAL2 `-2` 形式源偏移越界读下一寄存器 | `smull2 .8h` 全 0 → 取高半字节乘积 |
| W41-3 | 7462–7469（fppat 屏蔽 bit23）+7511–7575 | FP pairwise/across 门漏 bit23：FMIN*/FMINNMP/FMINV* 被当 FMAX*；且累加/归约顺序不符 | fminv/fminnmp 100% 分歧 → 0 |
| W41-4 | 7480（size==3 放行 fp_across） | 标量 FP pairwise D 形态 size=11 被整数分支误拒 | fminp.d/fminnmp.d 判非法 → 正常 |
| W41-5 | 7495–7510（SADALP/UADALP 累加） | 旧实现按「饱和」语义；Unicorn/QEMU `neon_addl_*` 为模 2^(2esize) 环绕 | src=0xFF×8,dst=0xFF×8 → core=0xFFFF → 0x01FD |
| W41-6 | 7549–7575（Reduce 树） | 跨 lane max/min 用顺序折叠，SNaN 中间态被数值覆盖 | fmaxnmv [SNaN,SNaN,-0,SNaN] → core=-0 → quiet(SNaN) |
| W41-7 | 8053（ADDP `.1d` 拒绝） | Q=0,size=3（.1d）未分配却执行 | 该编码 core 接受 → 显式非法（与 Unicorn 一致） |
| W41-8 | 2728/2737（fp32/64_nan_result） | 双 QNaN 时取第二操作数（Rm）；Unicorn ARM pickNaN 规则取 Rn 优先 | FADD v9.4s 两 QNaN 位型错误 → Rn 位型 |
| W41-9 | 2815–2870（fp_maxmin32/64） | 新增 FP max/min 二元归约：SNaN 传播 quiet 位型、符号零规则、QNaN/数值选择 | 支撑 W41-3/6 |
| W41-10 | 2916–2960（fp_fma_nan32/64）+2865/2895 | FMA NaN 选择顺序不符（应按 c→a→b 的 sNaN/qNaN 优先级），且 o1/o0 取反须在选择前作用于操作数位型 | FNMSUB 负 SNaN 累加器位型错 → quiet(-SNaN) |
| W41-11 | 2991（fp_fcvtr） | 越界/无效转换同时置 IXC；Unicorn 仅 IOC | fcvtzu(-3.5) core=0x11 → 0x1 |
| W41-12 | 3341/3345（FCVTZS_R dest_wide） | SIMD&FP 目的 D 形仍按 32 位饱和 | fcvtzu d 大值低 8 字节截断 → 0xFFFFFFFFFFFFFFFF |
| W41-13 | 3204（FMOV 寄存器） | rd==rn 就地形式先清目的后拷源 → 恒 0 | fmov d3,d3=0 → 保持原值 |
| W41-14 | 4770/4782（向量 FCMxx） | FCMEQ 为 quiet（仅 SNaN 置 IOC），FCMGT/FCMGE 任一 NaN 置 IOC；旧码一律只查 SNaN | fcmgt QNaN fpsr=0 → 0x1 |
| W41-15 | 447/3458（FCCMP E 位 + 条件门控） | FCCMPE 对 QNaN 不置 IOC；条件不成立时仍比较并污染 FPSR | fccmpe qNaN fpsr=0 → 1；条件假 SNaN → FPSR/NZCV 均不写 |
| W41-16 | 8369（USHR/SSHR shift==esize） | esz=64 且 shift=64 走宿主 `>>64` UB | sshr .2d #64 结果不确定 → 符号填充 |
| W41-17 | 2468（cond_ok 默认分支） | cond=0xF（NV）返回假；Unicorn/QEMU `arm_test_cc` 映射 ALWAYS | CSEL/FCSEL cond=F 选边相反 → 与 Unicorn 一致 |

### 10.4 Skip / 覆盖缺口（不伪装通过）

- **部分已补齐（波42）**：向量 pairwise FP 三操作数、ABS/SQABS/SQNEG、
  FMULX、FMLA/FMLS 由 `tools/w42_simd_gap.py` 审计并对 Unicorn 对齐后实现
  （见 §11）；仍未覆盖：**FP16 全族**（Unicorn 2.1.4 亦不支持，无法作金标）、
  SIMD LDP/STP 等。core 对 FP16 保持显式非法，未计入「语义一致」。
  波41 轮次时这些为「未实现 → 显式非法」缺口。
- **未分配编码**：`.2d`/`.1d` Q=0 的比较/算术、SHL shift=esize（imm 碰撞不可表示）等；
  core 与 Unicorn 同判非法或未纳入随机域。121 例双侧同判非法单列。
- **金标边界**：Unicorn 不支持加密簇（波27 已用 clang+QEMU 源码+KAT 闭环）；
  本轮不含 FP16/DN/FTZ 非默认模式，FPCR 保持默认 0。
- **cond=0xF**：架构 NV 保留，按 Unicorn 实证映射 ALWAYS（已在 core 对齐并记录）。

### 10.5 双向单测与回归

- `tests/test_core.c::test_w41_simd_fp`：覆盖 ADDV/ADDP 歧义、SMULL2 高半偏移、
  UADALP 环绕、FMOV 就地、FCVTZU S/D 标志与饱和、FCCMP 条件门控、FCMEQ/FCMGT
  的 QNaN 标志差异、FNMSUB 负 SNaN、FADD Rn 优先、FMAXNMV 树形归约、
  SSHR .2d #64 符号填充；随 `make check` failures=0。
- 回归：见 `docs/android/L4B-STATUS.md` §41 与 `docs/HANDOFF.md` 波41；
  日志 `build/w41/reg-*.log`、`build/w41/audit-final.log`。

## 11. 波42：skip 族补齐（按元素 FP / ABS·SQABS·SQNEG / pairwise FP 3-same）

- **背景**：波40 zygote preload 第一现场为 `fmul v1.2s,v5.2s,v1.s[0]`
  =`0x0F8190A1` 落 EL0 undef → SIGILL（`build/w40/long-j0-w40.tee` L2710），
  与 §10.4 skip 的 FMULX/FMLA/FMLS 同属「按元素 FP」编码族。
- **新增工具**：`tools/w42_simd_gap.py`（复用 w41 shim/运行器/比较器；单指令
  程序 + Unicorn 对照 V0–V31/FPSR/PC）。终审 `--rounds 2000 --seed 4242`
  → `build/w42/audit-final.log`：**PASS=5036、BOTH-ILLEGAL=200、FAIL=0**
  （另有 ORACLE-ANOMALY=9、RESIDUAL-UFC=4，见下）。
- **实现（core/arm64.c，新增 NF_FELM/NF_ABS/NF_PWFP）**：
  - 按元素 FP 乘/加：FMUL/FMULX/FMLA/FMLS，向量 .2S/.4S/.2D 与标量 S/D；
    索引字段随 size 重排（H: M+2L+4H；S: L+2H；D: H），Rm 5 位跨 bit20。
    FMLS 等价 `fp_fma*(a,b,c,o1=0,o0=1)`；FMULX 与 FMUL 的 NaN 传播经
    Unicorn 逐组合一致（SNaN 优先 quiet，再取 Rn）。
  - ABS/SQABS/SQNEG（向量整数 B/H/S/D）：INT_MIN 的 SQABS/SQNEG 饱和为
    INT_MAX 且置 FPSR.QC；ABS 回绕。掩码收紧至 bits23:20，避免 ADDV 误吞。
  - pairwise FP 三操作数 FADDP/FMAXP/FMINP/FMAXNMP/FMINNMP（.2S/.4S/.2D）：
    目的低半=Vn 相邻对、高半=Vm 相邻对；NaN 规则复用 fp_maxmin/fp_raw。
- **已知金标异常/残余（单列，不计失败）**：
  - ORACLE-ANOMALY：Unicorn 的 FMULX 在 0×∞ 时返回 ±2.0 且不置 IOC
    （标量 fmulx s 亦如此）；ARM 架构为默认 NaN+IOC。本实现按架构处理，
    该类输入在审计中单列。FMUL 同输入两侧一致（默认 NaN+IOC）。
  - RESIDUAL-UFC：宿主 fmaf 对「精确值略低于最小正规数、校正量低于 long
    double 分辨率」不报 UE；core 已按 before-rounding tininess 用 long double
    补 UFC，边界残余仅差 FPSR.UFC 且数值完全一致，单列。
- **FP16（结构性缺口）**：size=00 的 by-element 形态保持显式非法；Unicorn
  2.1.4 本身对这些编码抛 UcError（无 FEAT_FP16 模型），无法作为金标，且
  core 无半精度算术/舍入模型。列缺口不伪装通过。
- **单测**：`test_w42_felm`（6 组）、`test_w42_gap`（ABS/SQABS/SQNEG/FADDP/
  FMINNMP 5 组）随 `make check` failures=0。
- **回归**：见 `docs/android/L4B-STATUS.md` §42、`docs/HANDOFF.md` 波42。
