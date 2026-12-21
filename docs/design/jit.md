# JIT 设计（波5 线程化解释 + 波6 块级 TCG）

> 范围：JIT-01「线程化解释」+ JIT-02「块级 TCG：模板发射 / 直接块链接 / SMC 失效」。
> 日期：2026-12-14。依据：`docs/PLAN-NEXT.md` §4.5、§6.5；`docs/research/arm64-emulation.md` §2/§3/§7-Q2/Q4。
> 状态：波5 全量达标；波6 整数子集已交付，`make check` / `make diff` / `make boottest` 全绿，
> `ARMEMU_JIT=1` 下差分 51/51、fib 与 test_boot 串口逐字节一致，紧整数 **1218.7 M insn/s**。
> 波7a（标量 FP + 关键 NEON）已交付：共享语义层 + JIT helper 发射，差分 51/51 asm
> （解释器与 JIT 分别对拍参考模型）+ 842/842 逐指令 FP/NEON 用例，boottest 双模式日志一致；
> bench_fp 三模式 7 轮中位 9.88 / 9.38 / 10.12 M insn/s（jit-off/jit-old/jit-new，详见 §5）。

## 1. 结论与量化结果（波6）

口径：同一 guest 程序/entry/内存布局，仅计 `emu64_run()` 墙钟（CLOCK_MONOTONIC），
动态指令数取自内核精确计数 `emu64_cycles()`，多轮取中位数；编译选项与 Makefile 默认一致（`-O1`）。
同机同 runner，轮数均为 7；纯解释为 HEAD=`f7086c5` 源码另行构建的对照二进制。

| 基准 | 纯解释（M insn/s） | 线程化解释（M insn/s） | 块级 JIT（M insn/s） | JIT/线程化 | JIT/纯解释 | 阈值 |
|---|---|---|---|---|---|---|
| 紧整数 `bench_int` | 75.86 | 124.63 | **1218.74** | 9.78× | 16.06× | ≥300 ✅ |
| 访存混合 `bench_mem` | 47.87 | 85.30 | **231.18** | 2.71× | 4.83× | —（目标只设 int） |

命令与日志见 §5。未达标项分析：`bench_mem` 231 M insn/s 未及 300——其热点每条 LDR/STR
都走 helper 调用（`call r10` + `sub/add rsp,8` + 栈对齐约束，约 20 条宿主指令/次），
且 STR 后附带 SMC 位图检查与提前出块分支；访存基准的每指令宿主工作量远高于整数基准，
属预期瓶颈（ profiling 证据即 §5 的两组对照：同机同负载下 mem 仅为 int 的 19%）。

## 2. 波5 线程化解释（既有，保留）

`step()` 有序 if 链保持不动（语义单源），链首插 `DISP_<i>` 标签，取指后加一级
「解码结果缓存 + computed-goto」分派（键只有 `insn`，SMC 天然失效）；热路径小工具
`always_inline`；MMU 关闭时内联恒等取指。紧整数 75.6→131.5 M、访存 50.1→88.6 M。
详见本文件 git 历史版与 `build/bench-wave5-*.log`。

## 3. 波6 块级 TCG 实现（core/arm64.c）

### 3.1 总体结构与 guest 状态约定

- **guest 状态单份**：翻译块与解释器共用 `emu64` 内字段——`x[31]`、`sp[]`、`nzcv`、
  `pc`、`el`、`daif` 等；机器码用 `__builtin_offsetof` 直接寻址（`JX_(r)=x+8*r`）。
  没有影子寄存器拷贝，出块即回写，异常/中断在指令边界可精确观测。
- **宿主临时寄存器**：`rbx`=ctx（块入口 prologue `mov rbx,rdi`，直链跳 `host+3` 跳过），
  其余 `rax/rcx/rdx/rsi/rdi/r8-r10` 作临时；调用 helper 前后按 SysV ABI 补齐栈对齐
  （被调入口须 rsp≡8 mod 16：块入口 rsp≡8，`je_call_abs` 先 `sub rsp,8` 再 `call r10`）。
- **TB 键 = PC**：仅 MMU 关闭且 `mmu_boot_translate(pa)==pa`（恒等映射）时翻译；
  内核高半 VA / MMU 开启一律逐条解释器执行。

### 3.2 代码缓冲区与 W^X

- `armemu_codebuf_init()`：`mmap(2MB, RW)`；翻译期 RW，执行期 `mprotect(RX)` +
  `__builtin___clear_cache`；每次翻译前切回 RW，属「自管 W^X」，无 RWX 窗口。
- 头部 16..23 字节永久保留：`base[16]=0xC3`（ret_tramp，未链接出口的落点），
  17..23 清零；翻译区从偏移 24 起。flush 复位 `off=24`（不得覆盖跳板）。
- 容量上限：`JIT_CODE_BYTES=2MB`、`JIT_TB_MAX=4096`、`JIT_CACHE_SIZE=1024`（直接映射）、
  `JIT_EXIT_MAX=32768`、`JIT_INSN_MAX=64`、`JIT_CHAIN_BUDGET=64`。

### 3.3 TB 缓存与翻译循环

- `jit_cache_find/put`：`(pc>>2)%1024` 直接映射，单条目比较 `tbs[v-1].pc==pc`。
- `jit_translate(pc)`：从 `cb->off` 起发射；prologue 之后逐条取 guest 指令字，
  调 `jit_emit_insn()`；返回 0 继续 / 1 控制流结束 / -1 不支持。
- 首条即不支持 → 兜底 TB（`host=NULL, fallback=1`），缓存避免反复尝试，调度器走解释器。
- 段中不支持 → 已发射前缀整体有效，追加「顺序出块」跳到 `cur`，精确交还解释器。

### 3.4 出口、退役计数与时间片预算

每个出口桩固定序列：`add dword [ctx+jit_chain_count], nret` → 写 `pc` → 写
`jit_last_exit` → `sub dword [ctx+jit_budget],1` → 非零则 `jmp [slot]`，
为零 `ret` 回调度器。`nret` 是该出口**实际退役**的 guest 指令数：

- 分支/调用类出口：分支指令索引+1；
- 条件分支第二出口（taken 桩）：记录翻译时该分支的 `count+1`；
- 顺序出块：本块全部 `count` 条；
- 访存故障前缀：故障前已发射条数。

调度器在 `jit_call` 返回后 `i += jit_chain_count`（并同步 `cycles/cntpct`、逐条回调
`step_hook`、尝试直链），从而与解释器「每指令 1 步预算」同口径。
**尾部守卫**：剩余预算 ≤ `JIT_CHAIN_BUDGET*JIT_INSN_MAX`（4096）时不再进块，
改用解释器逐条执行到 `max_insns`——块级派发只能整块退役，否则会在预算边界越过，
快照无法与解释器基线对齐（此为差分 51/51 的关键修正）。

### 3.5 直接块链接（jump-slot）

- 槽位是**堆上 RW 指针数组** `j->slots[idx]`，初值 `ret_tramp`；代码段只读，
  链接只改数据，无需改权限/清 icache。
- 未知目标的出口先 `ret` 回调度器；调度器据 `e->pc` 查目标 TB，命中且非 fallback 时
  把 `slot` 指向 `target->host+3`（跳过 prologue），下一拍直接跳入。
- B/BL/B.cond/CBZ/CBNZ/TBZ/TBNZ 的双出口：fallthrough 与 taken 各一桩，
  条件跳转 rel32 在翻译末尾回填；BR/BLR/RET 用 `jmp [slot]`（rax=动态目标）。
- rn==rd：BLR/BL 先写 x30 再装载 rn，同寄存器正确；ARM64 无分支延迟槽，
  块边界即分支指令之后，PC 提交为目标地址。

### 3.6 SMC / IC 失效（首版整体 flush，正确优先）

- 翻译完成时把覆盖的物理页记入位图 `pbits`。
- guest 写命中已翻译页：`mem_write` 末尾置 `jit_flush()`（清空 cache/TB、复位全部
  slot 与 pbits、代码 `off=24` 并重置头部跳板）。
- 翻译块内 STR：helper 比较 `jit_seq` 感知失效，置 `jit_smc`，码内提前出块
  （旧 host 代码不可信）；随后由写路径统一 flush。
- IC/缓存维护：`step()` 捕获 `IC IALLU/IVAU`、TLBI、DC CVAU 等（CRn=7/8，DC ZVA 除外
  ——ZVA 是纯内存清零，由写路径位图负责）→ `jit_flush_if_on()`。
- `emu64_load()` 装载后同样 flush（旧翻译不可信）。

### 3.7 翻译覆盖矩阵（本波实现；未列出一律回退解释器）

| 类别 | 覆盖 |
|---|---|
| NOP | `0xD503201F` |
| MOV 立即数 | MOVZ/MOVK/MOVN（sf=0/1，hw=0..3；MOVN 取反；rd=31 丢弃） |
| ADD/SUB | 立即数（imm12<<sh、S、rn=31 为 SP、rd=31：S=1 仅标志 / S=0 写 SP）；寄存器 shifted（ext≠1 回退；LSL/LSR/ASR/ROR，含 CMP/CMN=S 且 rd=31） |
| 逻辑 | AND/ORR/EOR/ANDS（shifted-reg，含 BIC/MVN 的 inv 形式；TST=ANDS rd=31） |
| 分支 | B/BL；B.cond（EQ/NE/CS/CC/MI/PL/VS/VC/HI/LS/GE/LT/GT/LE，AL 恒跳、NV 恒不跳）；CBZ/CBNZ（32/64）；TBZ/TBNZ（32/64）；BR/BLR/RET |
| 访存 | LDR/STR 无符号立即数偏移，size=1/2/4/8（字/双字含零扩展；rn=31 为 SP；rt=31 为零寄存器） |
| 标量 FP（波7a） | FMOV(imm/reg, s/d)、FADD/FSUB/FMUL/FDIV、FABS/FNEG/FSQRT、FCVT(S↔D)、SCVTF/UCVTF(W/X→S/D)、FCVTZS/ZU(S/D→W/X)、FRINT\*(N/P/M/Z/A/X/I)、FCMP/FCMPE(#0)、FCCMP/FCCMPE；NZCV/FPSR 与解释器共享 `wave7a_exec` |
| NEON（波7a） | LD1/ST1(1–4 结构、无写回/后变址)、DUP(general/element)、MOVI/MVNI/ORR/BIC(imm)、ADD/SUB/MUL(B/H/S/D)、FADD/FSUB/FMUL、FABS/FNEG、FCMEQ/GE/GT(reg/#0)、CSEL/CSINC/CSINV/CSNEG |

回退纪律：未覆盖编码绝不猜语义——段中遇 `-1` 立即停止发射，前缀按已退役条数计数后
从 `cur` 交还解释器；首条不支持则整块走解释器。访存 fault 由 helper 置 `jit_fault` 并
写精确 PC/计数前缀，交解释器注入。

波7a 采用统一 helper call（复用块尾契约）：`mov rdi,rbx; mov esi,insn; mov edx,next;
call wave7a_exec`；成功写 `ctx.pc=next` 返回 0，失败置 `jit_fault` 走故障出口；ST1 触发
SMC 时按既有 SMC 出口提前出块。语义由解释器早期 hook 与 JIT helper 共用同一
`wave7a_exec`，杜绝两套实现漂移；`armemu_jit_wave7a_calls()` 统计已发射 helper 条数。
性能对照可用 `ARMEMU_JIT_FP=0` 让 JIT 保持开启但 FP/NEON 全部回退解释器（默认开）。

波7a 仍回退（交解释器，不猜语义）：标量 FCSEL、FCVT 定向舍入变体
（FCVTMS/MU/AS/AU/NS/NU/PS/PU）、FJCVTZS、FMLA/FMLS/FMADD/FNMLA、FRECPE/FRSQRTE、
向量 FMOV imm（cmode=0xF）；NEON 的 ZIP/EXT/REV/TBL/BLEND/INS/SMOV/UMOV、向量
FCVT/FRECPE/FRSQRTE 及其余未列族。块内任一回退即整块解释执行。

### 3.8 关键正确性修复记录（本波）

- `je_ld_ctx32` 对 r<8 误发 `0x00` 前缀（污染 guest 指令字）→ 仅 r≥8 发 REX.R。
- `je_store_ctx_imm` 对 guest PC/x 寄存器用 32 位 `C7` 写，高 4 字节残留旧值
  （MOVZ 语义破坏）→ 新增 `je_store_ctx_u64`（REX.W imm32 / movabs 两路，落满 8 字节）；
  `je_mov_ctx_imm32` 仅保留给真正的 32 位簿记字段 `jit_last_exit`。
- TBZ/TBNZ 的 `bt` 编码 `/reg` 由 7 改正为 4（`0F BA /4`，ModRM 0xE0）。
- `je_call_abs` 补 `sub/add rsp,8`，helper/回调入口满足 SysV 栈对齐（Python ctypes 崩溃根因）。
- `jit_flush` 复位 `off` 由 16 改正为 24（原会覆盖 ret_tramp 造成死循环）。
- 出口计数由「整块 count 回填」改为 per-exit `nret`（条件分支桩不多算）。
- 预算尾部守卫（§3.4），保证同预算快照与解释器一致。

## 4. 正确性验证

- `make check` RC=0：单元 **389 ok / failures=0**；差分 51/51；编码对拍 53/53；memguard failures=0。
- `make diff` RC=0（默认配置 51/51）；`ARMEMU_JIT=1 python3 tools/difftest.py` RC=0（**51/51**，
  含 bench_int/bench_mem/l32b_insns/SIMD 用例，日志 `build/diff_jit.log`）。
- `make boottest` RC=0：BOOTTEST PASS + PARSE-ONLY PASS。
- fib：`./build/armemu run build/fib.bin --regs` 双模式输出逐字节一致（`build/fib_int.log`/`fib_jit.log`）。
- 引导：`./build/test_boot build/test_kernel.bin build/board.dtb` 双模式串口一致
  （`build/boot_int.log`/`boot_jit.log`）。
- 单元新增 JIT 用例：基础设施/执行等价/分支/CBZ·TBZ/BLR/SMC/未覆盖回退（`tests/test_core.c`）。

## 5. 度量方法与复现

```bash
# 当前（三组均 7 轮中位数，日志入 build/）
ARMEMU_JIT=0 python3 tools/bench.py --rounds 7 --suite all --tag wave6-threaded
ARMEMU_JIT=1 python3 tools/bench.py --rounds 7 --suite all --tag wave6-jit
# 纯解释对照：git show HEAD:f7086c5 源码构建 build/pure/bench_runner_pure（命令见日志头）
# 波7a FP 微基准（同一二进制三模式各 7 轮中位，日志 build/bench-wave7a-final.log）
python3 tools/bench.py --rounds 7 --suite all --tag wave7a-final
# 结果（中位 M insn/s）：jit-off 9.88 / jit-old 9.38 / jit-new 10.12，新覆盖≈1.02×旧基线
```

- 采集器：`tools/bench_runner.c`（每轮新建 emu64、只计 `emu64_run` 墙钟、CSV+median、
  `emu64_cycles()` 精确指令数）；`tools/bench.py` 负责汇编/编译（与 Makefile `-O1` 对齐）/解析/日志。
- 程序：`bench_int.asm`（ADD×3/SUBS/B.NE，≈2.50e8 条）、`bench_mem.asm`
  （LDR/ADD/STR/ADD×2/SUBS/B.NE，≈3.50e8 条）、`tools/bench/bench_fp.asm`
  （每轮 ≈3.40e7 条：8 标量 FP + 4 NEON FP + 1 整数向量；JIT 三模式对比）。
- 日志：`build/bench-wave6-pure.log`、`build/bench-wave6-threaded.log`、`build/bench-wave6-jit.log`。
- 容器负载有波动，一切加速比以同会话多轮中位数为准。

## 6. 稳定性与压力测试（波7c）

目标：证明 JIT 在 SMC/缓存维护、异常/信号注入、长跑与真实 boot 下与解释器等价，
并量化代价。所有用例均为「同一程序双跑（JIT 关/开）逐块快照比对 + 最终内存哈希/
输出/周期比对」，快照含 pc/sp/el/daif/nzcv/err/cycles/x0..x30/内存 sha256/marker。

工具：`tools/stress.py`（ctypes 载 `build/libarmemu.so`，分块 lockstep，首差定位）、
`tools/boot_run.py`（复刻 CLI boot 调用序列，额外采 `_cycles`/墙钟/jit stats）、
`tools/boot_diff.py`（内核时间戳归一化后串口 diff）。

### 6.1 SMC / 缓存维护压力

- `tools/stress/smc_selfmod.asm`：改写自身代码页 slot 后立即顺序执行新指令；
  每轮写前 IVAU/CIVAC/TLBI VAE1、写后 CVAU/AT/IALLU/VMALLE1/DSB/ISB，共 8 次。
  结果：rc=0/0、cyc=240/240、内存哈希一致、输出 `SMC SELFMOD OK`；JIT hits=54/trans=54，
  墙钟 0.0012s/0.0015s（≈0.8×，小程序翻译开销占比高）。
- `tools/stress/smc_cache_storm.asm`：512×8=4096 次 SMC + 维护风暴 + 三级 `br x10`
  跳板动态回填。结果：rc=0/0、cyc=79386/79386、marker0=4096、输出 `SMC STORM OK`；
  JIT hits=23314/trans=23314（每次 SMC 触发整体 flush+重翻译），墙钟 0.003s/0.092s
  （≈0.03×）。结论：**语义完全等价，但全局 flush 在 SMC 高频场景代价极高**。
  优化建议：页粒度失效（按被写页清 TB/jump-slot）+ 页级 generation 计数，
  替代 `jit_flush()` 全量；pbits 已实现「写代码页即失效」的正确性底座，可在此上收紧。

### 6.2 异常与信号路径压力

- `tools/stress/exc_undef_el0.asm`：EL1 构造 SPSR_EL1.M=EL0t 降落 EL0；用户码热循环
  `bl work_fn` 后执行 UDF #0，`emu64_run` 在指令边界注入 EL1 同步 Undefined
  （VBAR+0x400），handler 校验 EC/ELR 并 ERET 回 EL0，共 8 次。结果：rc=0/0、
  cyc=21362/21362、marker0=707、marker1=8、输出 `EXC UNDEF OK`；hits=219/trans=22。
- `tools/stress/exc_async.asm`：主循环动态分支（hop1/hop2），宿主经 step_hook 注入 8 次
  IRQ（`emu64_raise_irq` 置 pending，指令边界采样进 VBAR+0x280），handler 计数后 ERET。
  结果：rc=0/0、cyc=616/616、IRQ=8、输出 `EXC ASYNC OK`；hits=111/trans=15。
- **注入粒度差异（已知限制）**：解释器 step_hook 逐条退役调用，JIT 在 `jit_call` 返回后
  按 `chain_count` 批量回调（同一最终 pc）。因此宿主注入点无法与解释器逐拍对齐，
  用例只断言「8 次全部处理 + 最终架构状态/内存收敛一致」，不追求同点投递。
  优化建议：给 JIT 增加翻译期 per-insn hook（仅调试构建开启），用于逐拍诊断。
- **JIT+MMU 页错误恢复不可达（结构性限制）**：JIT 翻译要求 `sctlr_el1.M==0` 且恒等映射
  （`jit_identity()`），而页错误注入要求 MMU 开 + EL0；二者前置条件互斥，故该组合只能由
  真实 boot 的解释器路径覆盖（见 6.4）。优化建议：`jit_identity()` 增加 VA==PA 的 PTE
  快速判定——若客户机当前映射恰为恒等，即使 M=1 也可安全翻译，这同时能打开真实
  userland 的 JIT 覆盖（Android/ART 前置缺口）。
- **ERET 当前 EL bank 限制（实测）**：ERET 取 `spsr_el[e->el&3]`/`elr_el[e->el&3]`
  （core/arm64.c:2987-3019），从 EL0 反向 ERET 回 EL1h 会读 bank0（未写→0）跳到 pc=0。
  本波未改核心，测试改为由 EL1 handler 计数满后直接报告停机来绕行。修复建议：异常入口
  按来源 EL 保存 ELR/SPSR，ERET 按 SPSR.M 选 bank。

### 6.3 长跑稳定性

负载 `tools/stress/long_mix.asm`：外层 1000 × 内层 50000，LDR/ADD/STR/ADD/ADD/CMP#7/
B.EQ/SUB/CBNZ，约 5.00e8 条。JIT 关/开各 3 轮（`--long --rounds 3`）：

- 6 轮全部 rc=0、cycles 恒 500004013、输出 `LONG MIX OK`、内存 sha256 一致；
- 中位 insn/s：JIT 关 36.8M（~13.6s）vs JIT 开 73.8M（~6.8s）≈ **2.0×**；
- RSS 19.4→37.6MB 后稳定，VmHWM ~39.6MB 三轮无增长（无无界泄漏迹象）。
- 日志：`build/wave7c-long.log`/`build/wave7c-long.json`。

### 6.4 真实 boot 端到端

命令：`python3 tools/boot_run.py --jit {0,1} --max 3000000000 --out build/wave7c-boot-{off,jit}.log`
（Image+DTB+busybox initramfs，1G+64M，复刻 CLI 调用序列）。

- 两轮均 rc=1（预算耗尽，非崩溃），`cycles` 完全相同 = 2999999541；
- 墙钟/insn/s：JIT 关 410.8s / 7.30M；JIT 开 425.6s / 7.05M（≈0.97×）；
- JIT 统计（3e9 全程）：lookups 2999995092 / hits **420** / translations **394** —— 即仅早期
  MMU 未开阶段翻译过少量块，之后全部回退解释器；两次独立运行的串口 sha256 完全一致。
- 串口 14392 字节、232 行，归一化 `[ ts]` 后 **逐字节一致**
  （`build/wave7c-boot-diff.txt`，sha256 相同）；未归一化 sha 不同仅因内核时间戳
  （machine timer 用宿主墙钟）；终止 PC 差 68 字节是异步 IRQ 采样点随预算耗尽时刻不同；
- 串口达 `L4-REAL-USERLAND: /init is running ...`，随后 2 次 applet SIGSEGV 与 wave4b 一致，
  内核 panic（Attempted to kill init），属既有用户态缺口，非本波引入。
- **差异来源**：内核 MMU 开后 `jit_identity()` 判 M=1 → 回退解释器，JIT 覆盖近乎为零；
  JIT 开还多出每块 lookup/派发开销，故端到端略慢。微基准对照（`build/bench-wave6-*.log`）：
  线程化解释 ~9.9M insn/s、JIT ~10.1M（bench_int 紧整数），而 bench_mem 231M、FP helper
  另有量级——boot 因几乎全解释执行（hits 420/3e9）且含大量系统寄存器/MMIO/屏障，落在 ~7M 量级。
- 结论：当前 JIT 对真实 boot **无可测端到端加速**，这是覆盖范围（MMU 路径未翻译）而非
  回归；突破点即 6.2 的 VA==PA PTE 快速判定。

### 6.5 测试脚手架修复（本波）

- `tools/asm.py`：ADD/SUB/CMP 立即数原静默截断 imm12，`cmp x20,#4096` 被编成 `#0`
  导致「marker 全过、自报 BAD」假 PASS；现超范围即 `AsmError`（防复发）。
- `tools/stress.py`：EXPECT 增加期望输出串校验，杜绝「marker 过但报告字符串走错分支」。
- `tools/stress/smc_cache_storm.asm`：4096 改寄存器比较（imm12 上限 4095）。

### 6.6 波7d：MMU/真实内核路径生效（VA→PA）

**目标**：让块级 TCG 不再要求 `SCTLR.M==0`/恒等映射，在内核真实页表（TTBR1、EL1）下取指。

- **取指判定 `jit_fetch_pa()`**：`M=0` 沿用 boot 线性回落；`M=1` 走真实
  `mmu_walk_core()`（4K granule、4 级、TTBR0/TTBR1 由 VA[63:48] 选择、EL 域与权限
  检查同解释器），逐条翻译每条指令前解析 PA，任一条不保守可取即收块回退；同时把本次
  遍历经过的页表页 PA 记入 `ptbits`（写命中即失效）。`pa+4>memsz` 一律拒绝。
- **TB 键**：缓存项带 `key0=TTBR0`、`key1=TTBR1^SCTLR.M`，映射切换后旧块直接不命中；
  仍保留整体 flush 作为 PTE/代码页变更的保守失效。
- **延迟合并失效**：连续写同一批页只置 `dirty`，调度器取指前合并 flush 一次；置脏时
  复位全部直链槽到 `ret_tramp` 并自增 `jit_seq`——否则当前 host 链会继续执行过期块，
  块内 store helper 也靠 `jit_seq` 置 `jit_smc` 在当前出口提前出块。
- **维护指令精确化**：TLBI/DC/AT 不失效（不改内存/PTE）；IC IALLU/IALLUIS 全失效；
  IC IVAU 仅当其 VA 命中已翻译代码物理页（pbits）才失效。实测消除了波7c 中约 14.1 万次
  无副作用维护导致的整体 flush（500M 内 flush 由 ~1e4 量级降到数百）。
- **MSR 触发条件**：TTBR/SCTLR/TCR 仅在值实际变化时失效；CONTEXTIDR 不影响本模型的
  VA→PA（遍历不使用 ASID），不再触发。
- **容量回收**：映射键漂移（任务切换）会让旧 TB 不可复用，ntbs 逼近上限时主动整体
  失效回收槽位，避免新键占满后所有翻译失败。
- **缓冲边界修复**：代码缓冲写满时 `off` 冻结而发射静默丢弃，分支桩 rel32 回写可能越过
  缓冲末尾；现在 `pend.patch+4 > base+size` 视为翻译失败回卷（曾表现为运行期 SIGSEGV/
  堆破坏）。

**度量**（Image+DTB+busybox initramfs，1G+64M， paired）：

- 500M：JIT 关 63.69s / 7.85M insn/s，hits 0；JIT 开 64.79s / 7.72M insn/s，
  lookups 269.9M / hits **92.96M** / translations 1.02M；串口 12734B，原始与归一化
  sha256 均一致（`build/wave7d-boot-500m-final.diff`，normalized identical=True）。
- 3e9（波7c 同预算复测）：JIT 关 395.25s / 7.59M insn/s；JIT 开 368.89s / 8.13M
  insn/s（同轮 **1.07×**）；lookups 2323.5M / hits **912.47M**（覆盖 39.3%）/
  translations 1.39M；rc=1（预算耗尽，非崩溃），终止 PC 差 8B（IRQ 采样点），串口
  14392B、归一化 sha256 一致（`build/wave7d-boot-3e9-final.diff`，normalized
  identical=True）。
- 对照波7c：hits 420/3e9 → 912.47M/3e9（同预算命中覆盖由 0 提升至 39.3%，端到端
  由 0.97× 变为 1.07×）；500M 下 hits 92.96M/269.9M。
- 压力：`tools/stress.py` 4/4 PASS（SMC 自修改与 cache storm 逐拍一致）；
  `make check` RC=0（asm 51/51、fpvec 842/842、enc 53/53、memguard 0 fail）；
  `make boottest` RC=0。

## 7. 剩余风险

- `bench_mem` 231 M insn/s（helper 调用与 SMC 检查开销），未及整数目标量级；如需再进一步，
  方向是 LDR/STR 内联模板（含 MMIO 判定）与 SMC 检查合并到存储模板尾部。
- 波7a 已翻译 §3.7 的 FP/NEON 子集，但 FCSEL/FMLA/多数 NEON 族仍回退；系统寄存器访问仍
  逐条解释。MMU 路径已在波7d 打通（§6.6），但页表遍历失败/权限拒绝或未覆盖指令仍回退，
  且映射变更目前仍是全局 flush（页粒度失效未做），用户态频繁切页表时缓存回收偏保守。
  FP/NEON helper 为「调用宿主 fenv」路线，异常/NaN 已与 Unicorn 金标准对齐，后续如需再
  提速应做模板内联而非放宽语义。
- 2MB 代码缓冲区容量有限：超长单次运行（内核启动+用户态）可能耗尽，需扩展/回收策略。
- 全局解码缓存 `armemu_dc` 为单例，多 `emu64` 并发执行需改 per-context。
- 首版 SMC 整体 flush 正确但代价高（ART 启动抖动）；后续可做页粒度失效。

## 8. 波36：Android 长跑归因与提速（2026-12-22）

### 8.1 结论（先定性）

- **【实测】Android 长跑慢的主因不是 JIT 未开，而是每条指令的 MMU 全表遍历**：
  新增 `tools/diag_w36_sample.c`（PC/EL 采样 + `-DARMEMU_MMU_STATS` 计数）在
  2e8 cycles（内核早段，EL1 100%）实测 **269M 次 `mmu_walk_full` / 2e8 指令
  （1.35 次/指令：取指 1.0 + 数据 0.34）**，每次遍历读 ~3.2 个描述符；
  3.5e9/5e9 长跑中用户态占 44–50%，TLB 命中率 95–98% 后残余全表遍历降到
  ~0.02 次/指令。日志 `build/w36/sample-j0-200m-v2.log`、`sample-j0-5g.log`。
- **【实测】gprof(-pg) 2e8 函数级归因**（`build/w36/sample-pg*.log`）：
  `step` 46%、`mmu_walk_cached` 13–19%、`machine_step` 9–14%、
  FP/NEON 两套解码链 ~20%（每条整数指令都跑）、`mem_read/mem_write` 8%。
- **【实测】JIT 在 Android 场景仍为负收益，维持默认关闭**：同构建 2e8
  jit off/on = 13.0s / 24.5s（更早对照 20.0s / 24.5s）；jit=1 的 3.5e9 长跑
  580s 未跑完（jit off 285s）。根因＝页表写入触发的**整体 flush 抖动** +
  代码缓冲/回退开销，非覆盖不足单一因素。页粒度 SMC 失效仍欠账（见 8.4）。

### 8.2 采用的优化（全部语义保持，回归见 L4B-STATUS §33.5）

| 优化 | 位置 | 说明 |
|---|---|---|
| MMU 翻译缓存（TLB） | `core/arm64.c` 波36 块 | 单组 8192×4 路，key=VA 粒度 tag+domain+epoch，存 PA 基址/leaf/level；命中直接回填 `mmu_walk_info`，权限/FSC 语义不变 |
| TLB 失效 | MSR 分支 + `mem_write` + `emu64_load` | TTBR0/1 BADDR[47:12]、SCTLR.M、TCR 实际值变化 → epoch++；写「页表页」（遍历经 `pt_mark` 入 `ptbm` 位图）→ epoch++；装载代码 → epoch++ |
| 取指路径合并 | `step()` | 原 EL0 每指令先做一次全表遍历预检、再做一次 `boot_translate`；合并为一次 TLB 查询，失败时在 EL0 注入指令中止、EL1 走 legacy 回落（语义同前） |
| FP/NEON 归属缓存 | `wave7a_claimed()` + `g_fpdc` | 两套解码链只在首次遇到的 insn 字上执行，之后一次哈希查表；`step` 内联判定，未认领不走函数调用 |
| 系统寄存器查找缓存 | `sysreg_find()` + `g_syscache` | MRS/MSR 原每次线性扫描 ~80 条注册项；编码→索引全局直接映射缓存（冲突回落原扫描） |
| 设备模型快路径 | `machine.c` | gic set/clear 仅在电平状态变化时重算（128 线扫描）；所有时钟源关闭且相关 pending 为空时 `machine_step` 仅推进 last_cycles（网络 1M 步轮询点强制完整路径） |
| RAM 快路径 | `mem_read/mem_write` | `addr >= mmio_end_max` 时跳过逐区域扫描；1/2/4/8 字节按宽度 `memcpy` 落 RAM |
| JIT 键屏蔽 ASID | `jit_translate/armemu_jit_lookup` | key 只取 TTBR BADDR（屏蔽 bits[63:48] ASID），避免进程切换整缓存失配（遍历不建模 ASID） |

### 8.3 吞吐对照（当轮命令/日志）

口径：`build/diag_w36_sample`（2e8，Android boot-cmdline+blk3+blk2+gsi-system+
w35dec，jit=0，wall 只计 `emu64_run`）或 `boot_android_run.py`（lib）；
每配置 3 轮取中位。完整命令与逐轮数据见 `build/w36/sample-*.log`。

| 配置（累计） | 2e8 中位 wall | M insn/s | 3.5e9/5e9 长跑 |
|---|---|---|---|
| 波36 前基线（lib，同负载可信值；容器有抖动） | 23.60s | 8.5 | 466.7s @3.5e9 = 7.50M（`sample-j0-3.5g.log`） |
| +TLB（分组） | 20.04s | 10.0 | — |
| +RAM 快路径 | 18.15s | 11.0 | 同上 7.50M（含 fpdc 前） |
| +FP claim 缓存 | 16.99s | 11.8 | 398.5s @3.5e9 = 8.78M（EL0 预检缓存后，`sample-j0-3.5g-b`） |
| +取指合并 | 15.12s | 13.2 | 312.8s @3.5e9 = 11.19M（`sample-j0-3.5g-c`） |
| +TLB 单组/内联门 | 13.05s | 15.3 | 285.0s @3.5e9 = 12.28M（`sample-j0-3.5g-d`） |
| +machine_step/sysreg（交付版） | 12.81s | 15.6 | 462.3s @5e9 = 10.82M；**647.1s @8.3e9 = 12.83M**（交付长跑，`long-j0-w36dec.json`） |

对照：`bench_int` 解释器 26.4M（本轮容器负载下），JIT bench_int 808M；
Android 内核早段原实现 ~8.5M，交付版 ~15.6M。容器有负载抖动，一切以同会话
多轮中位为准。

### 8.4 剩余风险与欠账

- **SMC 页粒度失效未做**：代码页写入仍触发整体 `jit_flush()`；PT 页写入触发
  `pbits/ptbits` 整体失效。`stress smc_cache_storm` JIT 0.46M vs 解释器 24.7M
  依旧（本波未恶化）。ART/用户态高频 PTE 写入场景仍会抖动。
- TLB 失效仍是全局 epoch++（写任何已标记页表页即全失效）：5e9 实测 epoch
  1.43e8，用户态 fork/exec/page-fault 阶段miss 回升到 5%。
- JIT 代码缓冲 2MB 与 TB 容量上限在超长运行仍会回收/回退；未做动态扩展。
- `g_fpdc`/`g_syscache`/`armemu_dc` 为单例，多 `emu64` 并发需改 per-context。
- 本波只验证 Android 到 zygote 启动与 Debian 真核；未改 GSI system.img、未 commit。
