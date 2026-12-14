# JIT 设计（波5 线程化解释 + 波6 块级 TCG）

> 范围：JIT-01「线程化解释」+ JIT-02「块级 TCG：模板发射 / 直接块链接 / SMC 失效」。
> 日期：2026-12-14。依据：`docs/PLAN-NEXT.md` §4.5、§6.5；`docs/research/arm64-emulation.md` §2/§3/§7-Q2/Q4。
> 状态：波5 全量达标；波6 整数子集已交付，`make check` / `make diff` / `make boottest` 全绿，
> `ARMEMU_JIT=1` 下差分 51/51、fib 与 test_boot 串口逐字节一致，紧整数 **1218.7 M insn/s**。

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

回退纪律：未覆盖编码绝不猜语义——段中遇 `-1` 立即停止发射，前缀按已退役条数计数后
从 `cur` 交还解释器；首条不支持则整块走解释器。访存 fault 由 helper 置 `jit_fault` 并
写精确 PC/计数前缀，交解释器注入。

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
```

- 采集器：`tools/bench_runner.c`（每轮新建 emu64、只计 `emu64_run` 墙钟、CSV+median、
  `emu64_cycles()` 精确指令数）；`tools/bench.py` 负责汇编/编译（与 Makefile `-O1` 对齐）/解析/日志。
- 程序：`bench_int.asm`（ADD×3/SUBS/B.NE，≈2.50e8 条）、`bench_mem.asm`
  （LDR/ADD/STR/ADD×2/SUBS/B.NE，≈3.50e8 条）。
- 日志：`build/bench-wave6-pure.log`、`build/bench-wave6-threaded.log`、`build/bench-wave6-jit.log`。
- 容器负载有波动，一切加速比以同会话多轮中位数为准。

## 6. 剩余风险

- `bench_mem` 231 M insn/s（helper 调用与 SMC 检查开销），未及整数目标量级；如需再进一步，
  方向是 LDR/STR 内联模板（含 MMIO 判定）与 SMC 检查合并到存储模板尾部。
- 翻译仅覆盖 §3.7 子集；FP/NEON、系统寄存器访问、MMU 开启路径仍逐条解释（ART/Android 前置缺口）。
- 2MB 代码缓冲区容量有限：超长单次运行（内核启动+用户态）可能耗尽，需扩展/回收策略。
- 全局解码缓存 `armemu_dc` 为单例，多 `emu64` 并发执行需改 per-context。
- 首版 SMC 整体 flush 正确但代价高（ART 启动抖动）；后续可做页粒度失效。
