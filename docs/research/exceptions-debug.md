# 异常 / 调试注入能力记录（波4a / L4A-02）

> 目标（PLAN-NEXT §4.7、§6.2；audit §8.1-R4）：EL0 未定义指令必须能进入
> EL1，使真实 Linux 内核走 `do_undefinstr` → `send_sig(SIGILL)`；并提供
> SError / Debug 注入骨架。本文记录现场字段布局、实现位置、测试命令与日志。
>
> 架构依据：ARMv8-A ESR_ELx 字段布局（以 Linux `arch/arm64/include/asm/esr.h`
> 为准：`EC_SHIFT=26/WIDTH=6`、`IL=1<<25`、`ISS=GENMASK(24,0)`），Linux
> `arch/arm64/kernel/traps.c::do_undefinstr`、`entry.S` 向量布局。

## 1. 修复前根因（file:line）

- `core/arm64.c` `step()` 末尾 `default:` 把一切未实现编码设为
  `last_err = ARMEMU_ERR_ILLEGAL_INSN; return -1`（原 ~L2522）。
- `emu64_run()` 只对「已注入中止」（`abort_injected`）从向量续跑；其余
  `rc != 0` 一律 `return -1`（原 ~L2688）。因此 EL0 的非法编码被当成模拟器
  自身错误停机，内核永远收不到异常——L4a（用户态 Illegal Instruction /
  SIGILL）与 Frida 类动态插桩被阻塞。
- 附带缺陷：同步中止路径把 IL 置在 bit31（原 `(1ull << 31) | ...`）。
  bit31 实为 `EC[5]`，因 0x20–0x3F 段 EC 该位恒为 1 而被掩盖，实际 IL=0。
  本波一并修正为架构位 bit25，并统一现场入口。

## 2. 异常类型与现场字段

### 2.1 ESR_ELx 布局（实现常量见 `core/arm64.h`）

| 字段 | 位 | 说明 |
|---|---|---|
| EC  | 31:26 | 6-bit Exception Class |
| IL  | 25 | Instruction Length，32-bit 指令异常置 1（异步异常 RES0=0） |
| ISS | 24:0 | 25-bit Instruction Specific Syndrome |

> 注：本工程原同步中止路径曾把 IL 写在 bit31（实为 `EC[5]`），因 0x20–0x3F
> 段 EC 该位恒为 1 而被掩盖；L4A-02 已修正为 bit25。

新增 EC 常量：`ARMEMU_EC_UNDEF=0x00`、`ARMEMU_EC_SERROR=0x2F`、
`ARMEMU_EC_BREAKPT_LOW/CUR=0x30/0x31`、`SOFTSTP_LOW/CUR=0x32/0x33`、
`WATCHPT_LOW/CUR=0x34/0x35`、`ARMEMU_EC_BRK64=0x3C`。

### 2.2 EL0 未定义指令 → EL1（核心修复）

触发条件：`emu64_run` 中 `step()` 返回 `ARMEMU_ERR_ILLEGAL_INSN`、
当前 `e->el==0`、且编码不是 `BRK`（保留既有 BUG/WARN 分流语义）。

现场（`take_sync_exception(ec=0x00, iss, elr=e->pc, il=1)`）：

| 寄存器 | 值 | 架构依据 |
|---|---|---|
| `ESR_EL1` | `EC=0x00 \| IL=1(bit25) \| ISS=insn[24:0]` | Unknown reason / Undef |
| `ELR_EL1` | **faulting pc（非 +4）** | Undef 无「下一条」返回地址 |
| `SPSR_EL1` | `NZCV<<28 \| DAIF<<6 \| M=EL0t(0)` | EL0→EL1 保存低 EL PSTATE |
| `PC` | `VBAR_EL1 + 0x400` | 来自低 EL AArch64 的同步向量 |
| `DAIF` | `\|= 0xF` | 异常入口屏蔽 D/A/I/F |
| `SP` | `sp[1]`（按 EL 索引，自动切换） | SP_EL1 |

> 对比：EL0 `SVC` 的 `ELR=SVC+4`（调用语义）；未定义指令 `ELR=faulting pc`，
> 内核 `do_undefinstr` 会以 `instruction_pointer(regs)` 读取该编码并投递
> SIGILL。单测专门区分了这两者。

### 2.3 SError 注入骨架

API：`emu64_raise_serror(e)` / `emu64_inject_serror(e, iss)`。只置 pending，
`emu64_run` 在指令边界采样；`DAIF.A`（bit2）未屏蔽才投递。

路由（简化，无 EL3/HSCR/ISCR）：目标固定 EL1。

| 来源 EL | 向量 | ESR |
|---|---|---|
| EL0 | `VBAR_EL1 + 0x580` | `EC=0x2F, IL=0, ISS=iss` |
| EL1 | `VBAR_EL1 + 0x380` | 同上 |

`ELR_EL1 = 被打断指令地址`（PC），`SPSR_EL1` 按来源 EL 的 M 编码，入口屏蔽
D/A/I/F。`EMU_EC_SERROR` 是 SError 的架构 EC；任务书里猜的 `0x11/0x13` 是
SVC/HVC 类，不适用于 SError，已按架构纠正。

### 2.4 Debug 注入最小骨架

API：`emu64_raise_debug(e, kind, iss)`，kind ∈ `BREAKPOINT/WATCHPOINT/
SOFTSTEP`；`emu64_set/get_mdscr_el1`（MDSCR_EL1 原本已在 `MSR/MRS` 注册为
RW，现补显式存取接口）。`DAIF.D`（bit3）未屏蔽才投递。

| kind | EL0 EC / 向量 | EL1 EC / 向量 |
|---|---|---|
| BREAKPOINT | 0x30 / `VBAR+0x400` | 0x31 / `VBAR+0x200` |
| SOFTSTEP   | 0x32 / `VBAR+0x400` | 0x33 / `VBAR+0x200` |
| WATCHPOINT | 0x34 / `VBAR+0x400` | 0x35 / `VBAR+0x200` |

`ELR_EL1=pc`，IL=0（骨架不依赖 IL）。硬件断点匹配、单步计数、OSDLR/锁、
ETE/Tiropa 等不在本波范围（见 §5 skip）。

## 3. 实现位置

- `core/arm64.h`：L4A-02 公开 API 与 EC 常量。
- `core/arm64_internal.h`：`exc_injected`（原 `abort_injected`）、`cur_insn`、
  `serror_pending/serror_iss`、`debug_kind/debug_iss`。
- `core/arm64.c`：
  - `take_sync_exception()`：统一同步异常现场（EC/IL/ISS/ELR/SPSR/DAIF/向量）。
  - `take_async_serror()`、`take_debug_exception()`：异步/调试入口。
  - `take_sync_abort()` 改走统一入口并修正 IL=bit25。
  - EL0 `SVC` 改走统一入口（行为等价）。
  - `emu64_run()`：`exc_injected` 泛化；EL0 非法编码注入 undef；pending
    SError/debug 边界采样（先于 IRQ/FIQ）。
  - 取指处写 `e->cur_insn`（ISS 来源）。
  - 公开访问器：`emu64_esr/elr/far/spsr_el1`、`emu64_el`、`emu64_get_mdscr_el1` 等。

## 4. 测试（双向）

新增 `tests/test_core.c`：`test_undef_el0_vector`、`test_serror_injection`、
`test_debug_injection`。覆盖合法/非法、taken/not-taken：

- EL0 UDF/未分配编码 → EL1，断言 EC=0x00/IL=1/ISS=编码低 25 位、ELR=faulting pc、
  SPSR.M=EL0t、DAIF=0xF、handler SYS_EXIT 收尾。
- 反向：EL1 UDF 仍 fatal；EL0 `brk #0` 不迁移 EL1。
- SError：EL0→+0x580 / EL1→+0x380、EC=0x2F/IL=0、自定义 ISS 可读、
  `DAIF.A` 屏蔽时 pending 保留。
- Debug：MDSCR_EL1 读写回环、三种 kind 的 EC/向量映射、非法 kind 拒绝、
  `DAIF.D` 屏蔽时 pending 保留。
- 既有的 UDF/`SPSR_ERET_EL0`/`sp_el0_mem` BRK 用例保持通过（回归保护）。

命令与日志（本轮）：

```
make check                                   # RC=0
make diff                                    # 49/49 PASS
```

- `build/wave4a-check.log`：`memguard failures=0`；`grep -c "  ok:"` = 349
  （改动前基线 309）。
- `build/wave4a-diff.log`：49×`[PASS]`，0 `[FAIL]`。
- `build/wave4a-test-run2.log`：`failures = 0`，349 ok。
- 基线对照：`build/wave4a-baseline-check.log`（309 ok）、
  `build/wave4a-baseline-diff.log`（49/49），未回退。

## 5. 真实内核验收

程序：`tools/undef_test.S`（静态裸 syscall，无 libc）→ `build/undef_test.elf`；
打包脚本 `tools/mkrootfs.py`（新增 `--extra`）与 `tools/init-l4-udf.sh`。

- busybox `/init` 路线：`build/rootfs-udf.cpio.gz`。运行
  `build/wave4a-boot-udf-big.log` 在首行 echo 后即命中既有 r50
  `malloc(): corrupted top size`（pc=0x400404, rc=-1），**未能到达** UDF 行——
  说明受 r50 阻塞，不能作为本波验收证据。
- 最小 `/init`（直接用 `build/undef_test.elf`）：`build/rootfs-udfinit.cpio.gz`。
  运行日志 `build/wave4a-boot-udfinit.log`（结果见 §6）。

## 6. 本轮结论 / 真实 boot 证据

**最小 `/init` 路线成功（决定性证据）**：`build/wave4a-boot-udfinit.log`
（`./build/armemu boot build/Image --dtb build/board.dtb
--initrd build/rootfs-udfinit.cpio.gz --max 3000000000`）。

关键行（同一份日志内）：

```
[   14.812126] Run /init as init process
WAVE4A-UDF: before udf
[   14.815053] Kernel panic - not syncing: Attempted to kill init! exitcode=0x00000004
...
[   14.817716]  el0_undef+0xd8/0xe0
[   14.817911]  el0t_64_sync_handler+0xa0/0x120
[   14.818134]  el0t_64_sync+0x18c/0x190
```

判读：真实 Debian arm64 内核（6.1.0-50-arm64）在 EL0 执行 `udf #0` 后，
经 `el0t_64_sync → el0t_64_sync_handler → el0_undef` 收到未定义指令异常，
`do_undefinstr` 投递 SIGILL（exitcode 低 8 位 = 4），最终 `get_signal` 杀
init。即注入的 EC=0x00/IL=1/ISS/ELR/SPSR 现场被内核完整消费。

busybox `/init` 路线（`build/wave4a-boot-udf-big.log`）仍被既有 r50 阻塞：
首行 echo 后 `malloc(): corrupted top size`（pc=0x400404, rc=-1），未到 UDF 行，
不作为本波证据。

## 7. Skip 项与剩余风险

- **硬件断点/观察点的实际匹配**：未实现 DBGBCR/DBGWCR 比较与事件计数；
  只验证异常可注入、现场可读。
- **单步执行**：未实现 MDSCR.SS 的单步计数与 EDECR 状态机。
- **SError 聚合**：无 DISR_EL1/VSESR/外部设备 source，ISS 由调用方给定。
- **EL2/EL3 路由**：SError/debug 固定路由 EL1，未实现 SCR_EL3/HSCR_EL2
  routing；`SPSel=1` 假设（当前 EL 向量）。若未来需要 nVHE/EL2 场景需扩展。
- **EL0 BRK**：仍按旧 BUG/WARN 语义处理（未改），BRK 的 EL0→EL1 陷阱属后续项。
- **真实 busybox 用户态**：r50 堆元数据问题仍阻塞 glibc/busybox 完整路径，
  不影响本波注入语义（单测 + 最小 /init 覆盖）。
- **编码覆盖边界**：EL0 上「任何当前未实现的编码」都会被当 Undef 注入。若某
  编码在真机上应执行（例如 PAC/Hint/新指令扩展），需先补齐解码，否则用户态
  可能误收 SIGILL；本波只对已识别为非法者生效，未新增误判。
- **`emu64_last_error` 陈旧值**：中止注入路径沿用历史行为，注入后 `last_err`
  可能仍为原错误码；L4A-02 的 undef 注入路径已主动清零。
