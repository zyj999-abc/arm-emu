# arm-emu 现状审计报告（只读审计）

> 审计对象：项目根目录 `arm-emu/`
> 审计方式：文档通读 + git 全量提取 + 代码静态清点 + **本机实跑**（`make check` / `make boottest` / 有界 CLI boot）。
> 纪律：**未修改任何源码**；仅新增本报告与 `build/audit-*.log` 证据日志。
> 口径约定：每条结论标注 **[实测]**（本机命令输出/日志）或 **[推断]**（基于证据的推理）。
> 环境：x86_64 容器，4vCPU/7.6G，无 root/KVM/Docker/GPU/gcc；clang18 / go1.24 / python3.12（与 README:95-96 一致）。

---

## 0. 结论速览

| 项 | 结论 | 性质 |
|---|---|---|
| `make check` | **RC=0 全绿**：单元 failures=0、差分 9/9、编码 53/53、FDT/内存守卫通过 | [实测] |
| `make boottest` | **失败**：`FAIL: boot setup`（Makefile:58），两处可复现根因 | [实测] |
| 真实内核引导 | 有界预算内推进到内核 0.78s（clocksource 切换），rc=1 预算耗尽、无 panic | [实测] |
| L4 真实用户态 | 有一次串口实证（busybox init 首行），但当前 HEAD 同脚本仍中止于 `pc=0x400404`（glibc abort），未稳定复现 | [实测+文档] |
| 「root 真机级」整体 | 处于 **L3→L4 过渡**：真实 Linux 内核+真实 Debian 用户态已单点打通；Android/root/Frida/反检测 **完全缺失** | [实测+代码] |

---

## 1. 通读提炼

### 1.1 文档地图与状态口径

| 文档 | 体量 | 核心内容 | 漂移/问题（证据） |
|---|---|---|---|
| `README.md` | 10,788 B | 分层现状表、指令子集、L1–L5 阶梯、镜像源 | **两段重叠「当前状态」**（`README.md:3` 称 L4 验收达成、`:4` 仍是 r50 中途停点）；`README.md:22` 声称 `BOOTTEST PASS`，实测已失败（见 §4.2）；`README.md:73` 一个单元格塞入 r13–r25 全部历史；`README.md:74-75` 定义 **L4=Android、L5=root/Frida**，与后文/tag 的「L4=真实 busybox 用户态」口径冲突 |
| `docs/ARCHITECTURE.md` | 7,336 B | L1/L2 已完成细节、三实现差分方法论、L3.1 规格、L4/L5 概要 | 分层图仍标 **L3 待建**（`ARCHITECTURE.md:11`）、L4/L5 待建（`:9,:7`），实际已远超 [文档过期] |
| `docs/ARCHITECTURE-PROPOSAL.md` | 5,619 B | 顶层纲领：契约核优先、语义单源+代码生成、双模态执行、宿主委托 MMU、确定性一等公民、设备 DSL（`PROPOSAL:32-39`） | 其中 **JIT/Rust 后端、代码生成器、宿主委托 MMU、快照/回放、设备 DSL 均未落地**（代码 grep 无 snapshot/replay API；JIT 仅在未合并分支） |
| `docs/PLAN.md` | 5,837 B | L3→L5 计划、环境约束、验收命令 | 仍把 L3.2 当「下一个里程碑」（`PLAN.md:39`）；L4.2/4.3 Android 未开工 |
| `docs/MILESTONES.md` | 6,061 B | M0–M6 阶段档案 | M6 表写「在途（r49 停点 pc=0x4010a4）」（`MILESTONES.md:17`），但 tag `milestone-l4-userland` 已存在于 e499bfd（2026-12-05）——**文档滞后于 git** |
| `docs/HANDOFF.md` | 145,814 B | 交接主文档；第 4 节倒序进度区（最新在顶部） | 头部「最近更新 2026-12-04（r49）」与正文 ⑩t（对应 2026-12-06 提交）不一致（`HANDOFF.md:5` vs `:103`）；第 5 节「下一步」仍是 L3.2-B 横幅（`HANDOFF.md:292-298`），已被其后 18 个提交越过 |

> 结论 **[实测]**：状态描述存在 3 处口径冲突（README 双状态段、MILESTONES/tag 错位、L4 语义在 README 与 MILESTONES 间不同）。以 `git log` 为准时，HEAD=2aa7b12（⑩t，2026-12-06 19:53 +0800）。

### 1.2 代码入口与构建面

- 内核：`core/arm64.c`（解释执行+异常注入）、`core/machine.c`（默认机器）、`core/boot.c`（Image/DTB/initrd/bug_table）。
- 前端：Go CLI `cli/main.go`（cgo 调 C ABI，`boot`/`run` 子命令）。
- 工具链：Python（asm/refmodel/difftest/enc_conformance/fdt_check/mkdtb/linkbin/mkinitelf/mkinitramfs/mkrootfs/elfdump）+ 72 个 `tools/diag_*.c` 一次性探针。
- Makefile 目标：`all/test/diff/enc/check/cli/boottest/dtb/clean`（`Makefile:13`）；`check = test diff enc dtb + fdt_check + test_memguard`（`Makefile:37-39`）。**[实测]**

---

## 2. git 全貌

命令与原始输出：`build/audit-git.log`、`build/audit-phys.log`。

### 2.1 规模与分布

- 总提交数：**146**（`git log --oneline | wc -l`）。
- 首次提交：`95091ec`（2026-12-01，L3.1 基线）；HEAD：`2aa7b12`（2026-12-06 19:53 +0800）。
- 按日期分布 **[实测]**：

| 日期 | 提交数 |
|---|---|
| 2026-12-01 | 9 |
| 2026-12-02 | 54 |
| 2026-12-03 | 15 |
| 2026-12-04 | 27 |
| 2026-12-05 | 23 |
| 2026-12-06 | 18 |

- 按类型 **[实测]**：docs 75、fix 46、feat 14、其他（L3.x 混合提交/docs+tools）11。
- 轮次标识：`r0…r50` 全覆盖（含 r25c、r44b、r50d/e/f 等子轮），另有 ⑦–⑩t 深挖子链（仅存在于 commit message 与 HANDOFF）。

### 2.2 Tag 与分支

| Tag | 指向提交 | 类型 | 说明 |
|---|---|---|---|
| `milestone-l3.2b-banner` | `3cc8fb4`（tag 对象 `94dc5f2`） | annotated | 真实内核版本横幅 |
| `milestone-l3-userland` | `8e1c73e`（tag 对象 `b798976`） | annotated | Run /init + EL0 |
| `milestone-l3-console` | `5cfcf29`（tag 对象 `967ecbb`） | annotated | L3 收官 |
| `milestone-l4-userland` | `e499bfd` | lightweight | **L4 验收达成**（在其后仍有 18 个提交） |

- 分支：`master`（HEAD）、`opt/l35-perf`（**ahead 2 / behind 82**）。该分支含 `docs/JIT-DESIGN.md`、`docs/TCG-STUDY.md`、`docs/PERF-BASELINE.md` 与 `opt/tcg_proto/`（14 文件、1452 行插入，commit `79c21b1`）——A 线 TCG 原型，**未合并**。
- 远程：`git remote -v` **为空**；`MILESTONES.md:3` 声称公开仓库 `zyj999-abc/arm-emu`，本仓库无从验证 [实测/存疑]。

### 2.3 未提交改动

```
 M tools/diag_r50f.c   (+150)
 M tools/t_r50d.c      (+64/-16)
?? tools/programs/bench_int.asm
```
内容 **[实测]**：均为 r50 ⑧–⑩p 探针增量（SVC/ERET 返回值跟踪、MSTRAP/LIBMSG/HEAPSNAP/HMSET/ABORT/BRKRET/HEAPTOP/GFLAG 捕获、strcspn 微驱动 hook）。**属未完成工作态**，提交边界不干净。

---

## 3. 代码规模

| 区域 | 行数 | 证据 |
|---|---|---|
| `core/arm64.c` | 2,478 | `wc -l` |
| `core/machine.c` | 410 | 同上 |
| `core/boot.c` | 322 | 同上 |
| `core/arm64.h` / `arm64_internal.h` / `machine.h` | 139 / 109 / 45 | 同上 |
| **core 合计** | **3,503** | |
| `tests/test_core.c` | 3,325（56 个 test 函数） | `grep -c '^static void test_'`=56 |
| `tests/test_boot.c` / `boot_test.S` / `test_memguard.c` | 107 / 101 / 100 | |
| **tests 合计** | **3,633** | |
| `cli/main.go` + `go.mod` | 251 / 3 | |
| `tools/*.c`（72 个 diag） | 7,927 | |
| `tools/*.py` | 2,226 | |
| `tools/*.asm|*.S|*.sh` | 454 | |
| **core+tests+cli 总计** | **7,286** | |

产物 **[实测]**：

- `build/libarmemu.so` = **165,400 B**；`build/armemu` = 2,756,096 B。
- `build/` 占用 **68 MB**，前 5 大文件：`Image` 32,954,880 B、`armemu` 2.76 MB、`rootfs.cpio.gz` 1.03 MB、`uart-trace-r32.log` 628 KB、`diag-r30.trace` 627 KB。
- 项目目录总占用 **6.1 GB**，其中 `tools/kernel-db/` **6.0 GB**（已被 `.gitignore` 排除，含 800 MB dbg deb、312 MB vmlinux 等）——本地磁盘压力点，且**不被版本控制**。

---

## 4. 实跑验证

### 4.1 `make check` —— [实测] 通过

命令：`cd <项目> && make check > build/audit-check.log 2>&1`
耗时：**约 5 s**（`build/audit-check-start.ts`=1797149155 → `-end.ts`=1797149160）；`RC=0`。

| 子项 | 结果 | 证据（build/audit-check.log） |
|---|---|---|
| 单元测试 `build/test_core` | **failures = 0** | `:436` |
| 差分执行（C vs Python refmodel） | **9/9 passed** | `:438-447` |
| 编码一致性（asm.py vs clang） | **53/53 encodings match** | `:502` |
| FDT 检查 `fdt_check.py` | 正向 11 节点 PASS / 反向拒绝 PASS | `:504-505` |
| `test_memguard`（DTB RAM 越界守卫等） | **failures=0**（7 项 PASS） | `:506-522` |

- 单元测试共 **56 组 / 309 条 `ok:` 断言**（`build/audit-testmatrix.log`，逐组断言数矩阵）。
- 编译告警 2 处：`core/arm64.c:2145 unused variable 'rs'`、`core/boot.c:237 unused parameter 'user'`（不影响结果）。

### 4.2 `make boottest` —— [实测] 失败

命令：`timeout 120 make boottest > build/audit-boot.log 2>&1`；原始关键行：

```
./build/test_boot build/test_kernel.bin build/board.dtb ... 
FAIL: boot setup
image: size=264 text_offset=0x80000 image_size=0x108 magic=OK
make: *** [Makefile:58: boottest] Error 1
```

两处根因，均 **[实测复现]**：

1. **后备内存与 DTB 声明不匹配**：`tests/test_boot.c:19` 固定 `MEM_SIZE=256MB`，而 `build/board.dtb` 的 `/memory@40000000` 声明 `base=0x40000000, size=64MB`（顶=0x44000000）。`core/boot.c:168-173` 的守卫（r14 `ab8a669` 引入）判定 `ram_base+ram_size > memsz` 直接返回 -1。第一阶段即失败，第二阶段 `Image --parse-only` 根本没执行（手动单独运行 `./build/test_boot build/Image build/board.dtb --parse-only` → `PARSE-ONLY PASS`）。
2. **测试内核链接基址与装载基址不一致**：用 CLI 同款 1GB+64MB 后备复现（临时驱动 `repro_boot`，未改源码）：`boot_setup rc=0 entry=0x40080000`，但 `emu64_run rc=-1 err=1 pc=0x80084`。capstone 反汇编 `build/test_kernel.bin` 显示 `el1_start=0x80084`（由 `linkbin.py --base 0x80000`，`Makefile:51`），而 `boot.c:22` 以 `ARMEMU_PHYS_BASE=0x40000000` 装载（该常量自 `3078d30`，2026-12-01 引入）→ ERET 落入零页 `0x80084`，取指得全 0 指令报 ILLEGAL_INSN。

> 判定 **[实测+推断]**：`make boottest` 自 2026-12-02（PHYS_BASE + r14 守卫）起已不可通过；`README.md:22` 的「BOOTTEST PASS」是历史声明。这也是「文档状态 ≠ 当前可复现状态」的最硬证据。

### 4.3 有界 CLI boot —— [实测]

命令：`./build/armemu boot build/Image --dtb build/board.dtb --initrd build/rootfs.cpio.gz --max 150000000`

- 入口 `entry=0x41668d90 el2`；结果 **`rc=1`（预算耗尽）、`err=0`、`pc=0xffff8000083d1a9c`**（build/audit-cli-boot.log:1-2,117）。
- 串口推进到内核时间 **0.784961 s**：`clocksource: Switched to clocksource arch_sys_counter`；此前 PTP/EDAC/NetLabel/vgaarb 正常。
- 墙钟约 **25 s** 跑满 150,000,000 条 → **约 6 M insn/s**（推断：150e6/25）。低于 `PLAN.md:58` 的「~10-50M insn/s」估计。
- stderr 混入生产代码里的**限容探针输出**（`[desc-poll55]`、`[sp0-w]`、`[bprm->p]`），来源见 §5.7/§8-R3。

### 4.4 L4 验收证据复核 —— [实测]

- 既有证据存在：`build/diag-r50-final3.log:1100` 捕获 `SVC #35 write(fd=1, buf=0x1a2caaa0, len=0x41)`，缓冲首行为 **`L4-REAL-USERLAND: busybox init started on arm-emu (pid 1)`**——即串口确实打出验收行。
- 但同一日志尾部：`[rc=-1 err=1 pc=400404 el=0 halted=0 budget>=887530267 events=0]`——**打出首行后仍在 glibc `brk #0x3e8` 陷阱中止**，未跑完 `uname/子进程/ps` 全序列（对照 `tools/init-l4.sh`）。
- 本轮审计窗口内以有界预算未能复现该 banner（预算不足，非失败）。
- 判定：「L4 真实用户态启动」= **单点达成、未收敛**；「完整 init 命令序列」= 未达成。

---

## 5. 能力清单

### 5.1 整数 / 控制流（已实现）

| 指令族 | 解码位置（core/arm64.c） | 单测证据（tests/test_core.c） |
|---|---|---|
| NOP | :657 | test_l32b_boot_insns |
| 屏障/hint：DSB/DMB/ISB/CSDB/WFI/WFE…（nop 语义） | :660 | test_exception 等 |
| SVC（EL0→EL1 向量 VBAR+0x400，EC=0x15；EL1 semihost 白名单） | :667 | test_svc_el0_vector(9)、test_semihost |
| HVC（hyp-stub 契约返回） | :699 | — |
| BRK（`__bug_table` BUG/WARN 分流，flags≤0x0FFF） | :705 | test_bug_table(15) |
| MRS/MSR（寄存器形式） | :733 | test_sysreg、test_ro_sysregs |
| ERET（SPSR.M[3:0] 正规化 EL1h=5/EL2h=A） | :846 | test_spsr_eret_el0(4)、test_exception |
| BLR/BR/RET、B/BL、B.cond、CBZ/CBNZ、TBZ/TBNZ、LDR(literal) | :882/:889/:893/:902/:910/:937/:924 | test_call_branch、branch_mix/branch_ret 差分 |
| MOVZ/MOVK/MOVN | :951 | test_mov_wide |
| ADD/SUB（imm12+sh、移位/扩展寄存器、SP/XZR 语义、NZCV） | :971 | test_add_sp_reg(6)、test_add_reg_wrap(13)、test_flags |
| ADC/SBC/ADCS/SBCS | :1076 | test_adc_sbc(5) |
| 逻辑（移位寄存器 + 立即数 bitmask + TST） | :1100/:1122 | test_logic、test_mvn_asr32 |
| 位域 UBFM/SBFM/BFM（UBFX/SBFX/LSL/LSR 别名）+ EXTR | :1160 | test_bfi_top、test_extr |
| 乘除：MUL/MADD/MSUB/UDIV/SDIV、UMULH/SMULH、UMULL/SMULL、SMADDL/UMADDL | :2073/:2099/:2089/:2055 | test_muldiv(9) |
| ADR/ADRP | :1939 区 | test_l32b_boot_insns |
| CLZ/REV/REV16/REV32/RBIT | :1939 区 | test_ro_sysregs |
| CCMP/CCMN、可变移位 LSLV/LSRV/ASRV/RORV、CSEL/CSINC/CSINV/CSNEG（CSET/CNEG 别名） | :1975/:2008/:2033 | test_l32b_boot_insns |
| LDP/STP/LDNP/STNP（pre/post/offset，故障不写回基址） | :1219 | test_ldp_adrp、test_stnp_ldnp(3) |
| LDR/STR：unsigned imm、寄存器偏移（LSL/UXTW/SXTW+S）、imm9 unscaled/pre/post、LDUR/STUR、LDTR/STTR、PRFM(nop) | :2204/:2244/:2308/:1367 | test_memory、test_signext_load、test_signext_imm9(6)、test_regoff64(6)、test_ldrsb_regoff_wt、test_ldtr_sttr(3) |
| DC ZVA（64B 块清零） | r21 引入 | test_dc_zva、test_dc_zva_memwrite(6) |
| 独占/LSE：LDXR/LDAXR/STXR/STLXR、CAS/CASA/CASAL、CASP、LDXP/STXP | :2126 | test_lse_atomic(12) |

### 5.2 系统寄存器（[实测] 运行时清点）

用一次性探针（`docs/research/_tmp/probe_sysregs`，已清理）读取 `struct emu64`：

- **注册总数 nsysregs=161 / 容量 256**；MRS 可读 152、MSR 可写 119、只读 42。
- 构成：显式 `REG()` 75 条 + debug 断点族 16×4=64 条 + ID 空间自动兜底（CRn=0/op1=0 的 (CRm,op2) 只读 0）。
- 覆盖：MMU（SCTLR/TCR/TTBR0/1/MAIR/VBAR，EL1+EL2）、异常（FAR/ESR/ELR/SPSR，EL1+EL2）、定时器（CNTP/CNTV CTL/CVAL/TVAL、CNTKCTL、CNTFRQ/CNTPCT/CNTVCT）、TLS/上下文（TPIDR_EL0/1/2、TPIDRRO、CONTEXTIDR、SP_EL0）、FP 控制（FPCR/FPSR）、cache 属性（CLIDR/CCSIDR/CSSELR/DCZID）、debug（DBGBCR/BVR/WVR/WCR 0..15、MDSCR、PMCR 等）、GIC/虚拟化（ICC_SRE_EL2、ICH_HCR_EL2、HSTR/CPTR/MDCR_EL2、VTTBR）、ID 特性（MIDR/MPIDR/REVIDR/PFR0/1/ISAR0-2/MMFR0-2/DFR0/CTR，**多为硬编码值**）。
- 证据：`build/audit-sysregs.log`（逐条 mrs/msr 编码）。

### 5.3 SIMD / FP（部分实现，[实测] 单测覆盖）

- 寄存器文件 `fregs[32][16]`（`core/arm64_internal.h:63`）。
- 已实现：DUP、SIMD LDR/STR imm12、LDUR/STUR+regoff（含负偏移 64 位回绕修复 `7520f1c`）、LDP/STP(q)、MOVI、FMOV 标量双向、CNT、ADDV、LD1/ST1 多结构（无写回/后变址）、CMEQ#0/reg、SHRN、USHR/SSHR、BIT、EXT、CMHS、CMGT/CMGE/CMLT/CMLE#0、MAXP/MINP、BIC、TBL/TBX、SSHL/USHL。
- 对应单测：`test_simd_*` 共 15 组（`build/audit-testmatrix.log`），含大量边界/非法形式反向断言。
- **缺口（grep 0 命中）**：`FADD/FMUL/FSUB/FDIV/FABS/FNEG/FCMP/FCSEL/SCVTF/FCVT`（FP 算术与类型转换）、`AES/SHA1/SHA2/PMULL`（crypto）、`SVE/SME`。证据：`build/audit-missing.log`。

### 5.4 设备模型（core/machine.c）

| 设备 | 地址 | 实现要点 | 测试 |
|---|---|---|---|
| PL011 UART0 | 0x0900_0000 | DR/FR/CR/IMSC/RIS/MIS/ICR、RX FIFO 256B、PID/CID、TX 写 DR 即置 TXRIS、RX 中断 | test_pl011_pidcid(4)、test_pl011_txirq(6)、差分 uart_poll |
| SP804 定时器 ×2 | 0x0A00_0000/0x100 | LOAD/VALUE/CTRL/INTCLR/RIS/MIS/BGLOAD，周期/单次，步数时钟 | 差分 timer_irq |
| GICv2 | GICD 0x0800_0000 / GICC 0x0801_0000 | CTLR/TYPER/ISENABLER/ICENABLER/ISPENDR/PMR/优先级/BPR，pending=电平源语义、IAR/EOIR | 差分 timer_irq/uart_poll |
| 异常模型 | — | IRQ→VBAR+0x280、FIQ→+0x200、SVC(EL0)→+0x400、SPSR/ELR、DAIF；EL0 数据/指令中止注入（EC=0x24/0x20） | test_exception(4)、test_el0_fault(4)、test_wnr(9)、test_el0_perm(9)、test_esr_far_encoding(3) |

已知简化 **[实测/文档]**：GIC 无优先级抢占/嵌套、SPI 边缘源未建模、ITARGETS 固定 CPU0、PL011 FIFO 深度/RX 超时未建模（`ARCHITECTURE.md:62-63`）；IRQ/FIQ 的 `take_exception` 恒切 EL1（`arm64.c:2398+`），**无 EL2 路由**。

### 5.5 MMU / 引导协议

- `mmu_walk_leaf`：48 位 VA、4K granule、4 级（PGD→PUD→PMD→PTE），块/页描述符，PA 截 bits47:12（`arm64.c:262-288`）；SCTLR.M=1 时真实遍历，失败回落恒等映射（`:294-305`）。
- 权限：AP[1]=bit6 用户可访问（读 `:322`、写 `:404`，写另查 bit7 RO）；权限错误 FSC=0x0F（r42 修正，原 0x2F 非法）。
- 引导：`armemu_boot_parse_image`（magic `ARM\x64`@0x38、text_offset、image_size、MZ EFI-stub code1 分支）、`armemu_boot_setup`（PHYS_BASE 0x40000000、DTB 放置与 RAM 守卫、x0=DTB、EL2+DAIF 屏蔽）、`armemu_boot_setup_initrd`（initrd + `/chosen` 回填）、`armemu_dtb_ram_range`、`armemu_bug_table_scan`（≥32 表项+全零表尾判据）。
- DTB 生成 `tools/mkdtb.py`（手写 FDT，11 节点）+ `fdt_check.py` 双向校验。

### 5.6 明确未实现（gap 清单，grep 证据）

| 缺口 | 证据 |
|---|---|
| FP 算术/类型转换、crypto、SVE/SME | `grep FADD|FMUL|AES|SHA|PMULL|sve` 于 arm64.c = 0（build/audit-missing.log） |
| LSE 内存原子族（LDADD/LDCLR/LDEOR/LDSET/LDSMIN…，bit21=1） | 被 imm9 块显式排除以防静默错执行（`arm64.c:2309`）；atomic 块仅 CAS/CASP/LDXP/STXP |
| EL0 未定义指令注入（SIGILL 通路） | `esr_el1` 赋值仅 2 处：EC=0x24（含 WnR）、EC=0x15（SVC）（grep `esr_el1 *=`）；其余 `ILLEGAL_INSN` 直接停机（`arm64.c:2352` 等 33 处） |
| SError / debug 异常 / 断点异常注入 | 同上，无 EC=0x18/0x1F/0x30+ 路径 |
| Stage-2 MMU | `vttbr_el2` 仅注册（`:171`），翻译路径未使用 |
| TCR granule / VA bits / T0SZ,T1SZ | TCR 仅注册（`:53`），无解析；固定 4K/4 级 |
| UXN/PXN/PAN/APTable 语义 | 权限检查仅 bit6/bit7（`:322,:404`） |
| AArch32 / 多核 SMP | 无 EL0 A32 解码；单核（MPIDR=0x80000000，`arm64.c:164`） |
| 快照/回放/确定性重放 | `grep snapshot|replay|save_state` 于 core/cli/tools = 0（build/audit-misc.log） |
| CI | 无 `.github`/`.gitlab-ci.yml`/`Jenkinsfile`（build/audit-misc.log） |

---

## 6. 缺陷链：r50 ⑩a→⑩t → 波4b D12/D13/D14（abort 链）

证据：`git log`（2aa7b12…e499bfd）、`docs/HANDOFF.md:61-103`、`build/diag-r50-*.log`。**该链主目标（L4 banner）已达成一次，但中止点未消除。**

| 环节 | 结论 | 证据 |
|---|---|---|
| 触发 | 验收后 init 后续命令链停在 `pc=0x400404 err=1`（`brk #0x3e8`，glibc `__builtin_trap` 兜底） | HANDOFF:61；final3 尾部 |
| ⑩⑨ | brk 前 SVC 链形态正常（set_robust_list/pipe2/getrandom/…/read）；ERET 返回值捕获发现 **getrandom(GRND_NONBLOCK)=-EAGAIN** 为链上唯一负返回 | HANDOFF:65,67 |
| ⑩a/b | 落地 FEAT_RNG（id_pfr0 bit24）+ RNDR/RNDRRS xorshift + `/chosen rng-seed` + `trust_cpu`（commit `131e55a`）；**实测仍 -EAGAIN**；加 `trust_bootloader=on` 亦阴性 | HANDOFF:69,71 |
| ⑩c | 假设降级：getrandom -EAGAIN 未必是 abort 触发者 | HANDOFF:71 |
| ⑩d/f | abort 调用者 `lr=0x41a2b8`：原子交换全局 `0x5f38d8` 旧值==NULL → bl abort(0x400380)；x22 实为合法用户 mmap 区指针（修正 ⑩e 误判） | HANDOFF:73,77 |
| ⑩g | 串口实锤 **`malloc(): corrupted top size`** | HANDOFF:79；diag-r50-abort.log |
| ⑩h/i | 堆顶/堆尾监视：堆尾窗口 64 条全为零值清零写，未见越写 | HANDOFF:81,83 |
| ⑩k–m | MSTRAP 假阳性（栈 memset）；LIBMSG 解码 `__libc_message_impl("glibc: fatal","%s?", x2="malloc(): corrupted top size")` | HANDOFF:85,87,89 |
| ⑩n | dbgsym 符号落位：0x400380=abort、0x41a100=`__libc_message_impl`、0x44ea60=mmap64、0x4517ac=`__set_vma_name` | HANDOFF:91 |
| ⑩o/p | 唯一大 memcpy = `_dl_allocate_tls_init`（0x48 拷贝，疑非越界）；HEAPSNAP 实锤 chunk 头 `0x3d6de748` size=0，calloc 0x730B memset 越过既有 chunk 头 → 重叠分配成立 | HANDOFF:93,95 |
| ⑩q | HMSET 符号化：memset lr=0x404fa4 ∈ `__libc_setup_tls`；首次 `brk(0)=0x3d6de000` 落在 TLS 块内 → 根因定性=内核 brk 状态回退 | HANDOFF:97 |
| ⑩r/s | brk(0) 高出 BSS 端 ~976MB（远超内核 32MB ASLR 上限）；norandmaps 后 `brk(0)=0x5f9000` 正常 → **确证模拟器 ASLR 熵实现过大** | HANDOFF:99,101；commits daf7e81/0595933 |
| ⑩t | norandmaps 洁净布局下破坏模式与旧布局完全一致 → **地址布局非 corrupted top size 根因**；新疑点 `0x5f94b8` 写 `0xfffffffffe30`（pc=0x467958，32 位符号扩展形态） | HANDOFF:103；commit 2aa7b12 |

| 波4b D12 | **corrupted top size 写入者已定位并修复**：`[TOPSIZE 30] va=0x5fbac8 val=0x6d652d6d7261206e("n arm-me") pc=0x400bc8 lr=0x54b040` = glibc strcpy 57B 串越界覆盖 top chunk；根因=`CMEQ#0`（0x0E209800）就地别名缺陷先清 Vd 再读 Vn → strlen 短算（32≠57）→ malloc 少分配。修复后 `strlen_ret=0x39` | HANDOFF 波4b①；build/diag-r50g.log；tools/t_cmeq2.c |
| 波4b D13 | **sigframe/sigreturn 缺口已补齐**：内核 `do_notify_resume+0x4e0` 的 `sttr x0,[x2]` 写用户栈 0xffffffffec10 因 LDTR/STTR 误用 TTBR1 报 MEM_FAULT；修复 mmu_walk root 选择与 AP 条件为 EL0 域 → 信号 round-trip 串口 `SIG-HANDLER-RAN`/`SIG-MAIN-AFTER` 且 fpsimd 恢复（err=0） | HANDOFF 波4b②；build/wave4b-boot-sig.log；test_ldtr_sttr_highva |
| 波4b D14 | busybox applet exec 两条未实现指令补入：`and v1.16b,v1.16b,v0.16b`(0x4E201C21)、`bic v4.8h,#0xf0`(0x6F079604)（modified-immediate MOVI/MVNI/ORR/BIC 分流），Unicorn 逐 lane 对拍 | HANDOFF 波4b③；build/diag-r50h-final2.log |
| 波4b D15 | 修复后再捕获 `addp v0.16b/v0.4s`（0x4E22BC20/0x4EA2BC20），补 AdvSIMD pairwise-add（前半 Vn 相邻和/后半 Vm）+ Unicorn 对拍单测 test_simd_addp | HANDOFF 波4b④；build/diag-r50h-final.log |

**未收敛点**：① D14/D15 后 `diag_r50h-final2.log` 全预算 `undef=0`，但完整脚本仍有 4 次 applet 内 `Segmentation fault`（非未实现编码，疑访存/地址语义缺口），须下轮抓 elr/far/esr；② `pc=0x467958` 负值写入（0xfffffffffe30）合法性仍未判（发生在 TLS/TCB 初始化区，与 corrupted top size 无因果）；③ 相关探针（diag_r50f/t_r50d/diag_r50g/diag_r50h/sig_test）留工作树未提交。

---

## 7. 差距分析：对照「root 真机级」

目标基线：真实内核 + 真实 Android 用户态 + 装 APK + Frida hook 数据同真机 + 反检测。

| # | 能力域 | 现状 | 缺口 | 风险 |
|---|---|---|---|---|
| G1 | Android 用户态 | **完全缺失**（无 binder/ashmem/zygote/ART/SurfaceFlinger 任何代码或桥；PLAN:66-77 未开工） | 全部 | 高 |
| G2 | root / Frida / 反检测 | **完全缺失**（无 su、无 frida-server、无 prop/指纹层；MIDR/CTR 为硬编码伪值，`arm64.c:163-167`） | 全部 | 高 |
| G3 | ISA 完整性 | 整数+访存+部分 SIMD 够引导内核；**FP 算术/转换、crypto、SVE 缺失**；LSE 内存原子缺失 | APP/ART 常用 NEON/FP 与 crypto 会命中未实现 | 高 |
| G4 | 未实现指令语义 | EL0 遇未实现编码 → **整机停机**（`ILLEGAL_INSN` return -1），而非向内核注入 SIGILL | ART JIT 生成的任意新编码可能直接终止模拟 | 高 |
| G5 | 异常/信号 | EL0 undef/SError/debug 注入已落地（波4a）；**sigframe/sigreturn 已实测打通（波4b D13，含 fpsimd 恢复）**；EL1-origin uaccess  fault fixup 向量仍简化 | Frida/ptrace、信号处理类 APP | 中 |
| G6 | MMU | 4K/4 级、单 stage；无 stage-2、无 TCR 解析、无 UXN/PXN/PAN、无 AArch32 | Android 16K granule 内核、嵌套虚拟化 | 中 |
| G7 | 设备模型 | UART/SP804/GICv2；无 PCIe/virtio/存储/网络/显示/输入/传感器/看门狗/RTC；无 PSCI/固件契约层 | Android 启动所需设备面几乎空白 | 高 |
| G8 | 内核/用户态稳定性 | Debian 6.1.0-50 arm64 引导至真实 busybox（一次 banner）；**当前 HEAD 同脚本中止于 0x400404**；单核 | init 完整序列未通；SMP/KASLR 真实性不足 | 高 |
| G9 | 性能 | 实测 ~6 M insn/s；JIT 未合并（opt/l35-perf ahead 2/behind 82）；无宿主委托 | 桌面/Android 交互不可用 | 高 |
| G10 | 可观测/确定性 | 提案中的 snapshot/replay API 不存在；只有 72 个一次性探针 | 「真机不具备的观测能力」卖点未落地 | 中 |
| G11 | 复现工程 | 无 CI；`build/Image`、`rootfs.cpio.gz`、`kernel-db` 为外部/未跟踪资产；boottest 已红 | 新环境无法一键复现 | 中高 |

---

## 8. 风险与建议

### 8.1 风险清单（按严重度）

- **R1 测试可信度（高）**：`make boottest` 长期失败（§4.2 两处根因，自 2026-12-02），而 README/PLAN 仍以 PASS 表述；无 CI 拦截，状态表靠人工同步。
- **R2 差分覆盖缺口（高）**：`refmodel.py` **零 SIMD 实现**（`build/audit-ref.log`），r34–r50 新增的 ~15 组 AdvSIMD 只有手写单测断言，无独立参考模型/编码对拍；历史上多次「门漏判」正是靠单测外部证据才暴露（HANDOFF:56）。
- **R3 生产代码残留诊断探针（中高）**：`core/arm64.c` 有 **15 处 `fprintf(stderr,...)`** 限容探针（`:347,357,366,376,410,428,436,447,578,613,626,826,865-872`），normal boot 也外泄（§4.3 实测），并引入分支开销；与 HANDOFF「干净构建」纪律相悖。
- **R4 可复现性（中高）**：引导依赖外部下载的 `build/Image`（32 MB，gitignored）与 `rootfs.cpio.gz`；`tools/kernel-db/` 6.0 GB 本地资产不受版本控制；无锁定下载脚本/校验和；`build/` 产物时间戳与源码分钟级相同，易误用旧二进制（HANDOFF:38 已有教训）。
- **R5 架构债/文档漂移（中）**：72 个一次性 `diag_*.c` 未回归化；`opt/l35-perf` 分叉（2 ahead/82 behind）未决策；README 双状态段、HANDOFF 头部过期、MILESTONES 与 tag 错位、**L4 语义冲突**（README=Android vs 实际 tag=busybox）。
- **R6 未实现指令=停机（高）**：对真实 APP/ART 是致命路径（见 G4）；同时 `take_sync_abort` 每次 EL0 中止都打印（cap 64）会污染用户态调试。
- **R7 性能天花板（高）**：解释执行 ~6 M insn/s；内核启动到 shell 的预算需求（历史用 3e9–3e10 预算）在交互场景不可接受；无 JIT/宿主委托落地。
- **R8 内核/地址常量耦合（中）**：多处探针硬编码 6.1 内核地址（如 `0x5f04f8`、`0xffff000002772818`）；`PHYS_BASE=0x40000000` 与测试内核链接基址不一致正是 boottest 失败根因之一，说明「引导基址契约」未参数化。

### 8.2 建议（可执行顺序）

1. **先修复现链（1 轮内）**：统一 `boot_test` 内存（`MEM_SIZE` 对齐 DTB/CLI）并把 `linkbin --base` 改为 `0x40080000`（或在 boot 层支持按 text_offset 重定位绝对符号）；让 `make boottest` 恢复真绿；增加一个 `make audit`/`make acceptance` 汇总入口。
2. **给状态表加 CI 门禁**：无 CI 环境下至少提供脚本 + 在干净 checkout 跑 `make check && make boottest`；README/PLAN 的 ✅ 必须引用最近一次实测日志名。
3. **清理与固化探针**：把 15 处限容探针改为 `ARMEMU_DIAG` 环境开关；把高价值 `diag_*`（r50 ⑩ 系列、memblock/fault/backtrace）纳入可选回归目标。
4. **补 SIMD 独立基准**：refmodel 扩 SIMD 子集或引入 capstone/官方编码做逐指令对拍语料，覆盖 r34–r50 全部新增块（双向、含非法形式）。
5. **实现 EL0 未定义指令注入**（EC=0x00 + IL=1）与 SERROR/调试异常骨架，把「未实现」从停机改为可恢复异常，这是 Android/ART 的前置条件。
6. **决策 perf 分支**：合并/归档 `opt/l35-perf`；若继续 A 线，先补 PERF-BASELINE 的量化对比（当前实测 ~6 M insn/s 应作为基线入库）。
7. **统一 L4/L5 定义**：把「真实 Debian busybox 用户态」正名为 L4.1，Android 为 L4.2（与 PLAN 一致），并同步 README/MILESTONES/HANDOFF/tag。
8. **设备与固件路线**：优先 PSCI/SCI 固件契约 + RTC/watchdog + virtio（block/net/gpu 至少 stub），再谈 Android；指纹/反检测后置（依赖真实目标 App）。
9. **落地确定性**：补 snapshot/restore API（proposal 的第五原则），以内存哈希+寄存器+PC 为最小快照；这是「指令级 trace/快照」卖点的最小交付。
10. **资产治理**：把 `kernel-db` 移出项目目录或改为按需下载脚本+sha256 锁定，避免 6 GB 本地依赖（本环境 `/mnt/data` 曾有被撑满事故）。

---

## 附录 A：审计命令与证据产物

| 产物（项目内） | 内容 |
|---|---|
| `build/audit-check.log` | `make check` 全量（523 行） |
| `build/audit-boot.log` | `make boottest` 失败原始输出 |
| `build/audit-repro.log` / `build/audit-repro.err` | 1GB+64MB 后备复现 bootsetup/run |
| `build/audit-cli-boot.log` | 有界 CLI boot（JSON+串口） |
| `build/audit-inventory.log` | arm64.c 段头/REG 计数 |
| `build/audit-sysregs.log` | 161 条系统寄存器逐条编码 |
| `build/audit-testmatrix.log` | 56 组测试断言矩阵 |
| `build/audit-missing.log` / `build/audit-mmu.log` / `audit-illegal.log` / `audit-exc.log` | 能力缺口证据 |
| `build/audit-git.log` / `audit-phys.log` / `audit-perf.log` / `audit-uncommitted.log` / `audit-size.log` / `audit-l4.log` / `audit-reg.log` / `audit-ref.log` / `audit-misc.log` | git/规模/复现/引用模型等 |

关键提交索引：`3078d30`(PHYS_BASE) · `ab8a669`(r14 RAM 守卫) · `7520f1c`(SIMD regoff) · `dbba4c7`(SHRN) · `e499bfd`(L4 tag) · `131e55a`(熵源) · `0595933`(⑩s) · `2aa7b12`(⑩t, HEAD)。

## SIMD 差分覆盖矩阵（TD-03，2026-12-13）

详见 `docs/research/simd-diff.md`。摘要：`make diff` 25/25（含 16 个 SIMD 程序）；refmodel vs Unicorn 276/276；缺陷探针 15 条（7 语义差异 + 8 内核拒识），共记录 core 缺陷 D1–D11（未改 core），历史缺陷点 r48/r50 已复核修复。
