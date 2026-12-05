# arm-emu — 从 0 自研的 ARM64 模拟器（分层架构 · 实测驱动）

> 当前状态：**L4 验收达成（r50）**——串口实证 `L4-REAL-USERLAND: busybox init started on arm-emu (pid 1)`（build/diag-r50-final3.log）；r50 闭环 SHRN rn==rd 就地清零（dbba4c7）与 SIMD regoff 负偏移 32 位截断（7520f1c）双缺口，init 以真实 Debian arm64 busybox 用户态启动（见 docs/HANDOFF.md 第 4 节 r50）。L3 收官（M5，r32）串口实证 `L3-USERLAND: /init is running on arm-emu!`（build/boot-r32.log）。
> 当前状态：**L4 推进（r50）**——r50 再闭环 3 组 AdvSIMD：TBL/TBX 表查找（len=b14:13、寄存器号 mod 32 回绕、越界填 0/保留）、SSHL/USHL 寄存器移位（int8 移位量、算术/逻辑右移）、CMGT/CMGE/CMLT/CMLE #0 零比较族；init 越过 0x4010a4/0x4010a8/0x4010ac 停点推进至 0x401098 读循环，far 逐页按需分页至 0x1a400000（4MB 边界）处内核拒绝映射 → SIGSEGV kill-init（见 docs/HANDOFF.md 第 4 节 r50）。L3 收官（M5，r32）串口实证 `L3-USERLAND: /init is running on arm-emu!`（build/boot-r32.log）。

目标：在 Linux 上从 0 实现一台「真机级」ARM 设备——可引导真实内核、跑真实用户态、
显示桌面、装 App、Frida hook，并具备反检测能力。
**不从零重写已有 OS/框架镜像**（Android、Linux 内核是生态产物），
但**指令级仿真内核、设备模型、启动协议、工具链全部自研并逐层实测**。

> 本项目遵循「先做出可验证的最小闭环，再逐层上楼梯」的迭代方式，
> 每一层都在当前环境真实运行、真实对拍，不允许出现「理论上应该能跑」的环节。

## 目前完成：L1 指令级内核 + L2 设备模型 + L3.1 引导协议层（已实测全绿）

| 验证项 | 结果 | 方法 |
|---|---|---|
| C 单元测试 | **failures=0** | `make test`（含异常进入/ERET 用例） |
| 差分执行 | **7/7 PASS** | `make diff`：C 内核+设备 vs Python 独立参考模型（含 branch_ret 回归用例） |
| 编码一致性 | **41/41 PASS** | `make enc`：asm.py vs clang(--target=aarch64) 官方编码逐条对拍 |
| Go CLI 端到端 | **PASS** | `./build/armemu run build/t.bin` → `TIMER OK`（经 UART 输出） |
| L3.1 引导协议层 | **BOOTTEST PASS** | `make boottest`：Image 头解析 + DTB 传递 x0 + EL2→EL1 降落 + UART 横幅；真实 Debian arm64 内核 Image 头解析实测通过 |

L1 指令子集：NOP / MOVZ|MOVK / ADD|SUB（立即数+移位寄存器，含 NZCV）/
MUL / UDIV|SDIV / AND|ORR|EOR / B|BL|BR|RET / B.cond(15) / CBZ|CBNZ /
LDR|STR|LDRB|STRB / SVC（semihosting）/ MRS|MSR（20 个系统寄存器 + DAIF）/
DAIFSet|DAIFClr / ERET。

L2 设备模型（默认地址映射与 QEMU virt 惯例一致）：
- PL011 UART0 @ 0x0900_0000（轮询收发 + RX 中断，宿主可注入字符）
- SP804 定时器 @ 0x0A00_0000（LOAD/VALUE/CTRL/INTCLR/RIS/MIS，周期与单次模式）
- GICv2 @ 0x0800_0000(distributor)/0x0801_0000(CPU interface)
- 异常模型：EL1 IRQ/FIQ 向量（VBAR+0x280/+0x200）、SPSR/ELR 保存恢复、DAIF 屏蔽

## 快速开始

```bash
cd arm-emu
make check                       # 单元 + 差分 + 编码对拍，全绿即通过
make cli && python3 tools/asm.py tools/programs/fib_selfcheck.asm -o build/fib.bin
./build/armemu run build/fib.bin --regs     # 查看执行 JSON 与寄存器终态
```

## 目录结构与语言分工（按功能适配性选型，经 C ABI 互操作）

```
arm-emu/
├── core/arm64.c/.h        # [C]   解释执行内核、内存/MMIO 路由、semihosting、异常模型
├── core/arm64_internal.h  # [C]   内核私有结构（供设备模型共享）
├── core/machine.c/.h      # [C]   默认机器：PL011 UART / SP804 / GICv2
├── tests/test_core.c      # [C]   单元测试（clang 直接构建运行）
├── tools/
│   ├── asm.py             # [Py]  独立迷你汇编器（标签/伪指令/directive）
│   ├── refmodel.py        # [Py]  独立参考执行模型（差分测试的对端）
│   ├── difftest.py        # [Py]  ctypes 桥接 C .so，与 refmodel 逐状态对拍
│   ├── enc_conformance.py # [Py]  与 clang 官方编码逐条对拍
│   ├── elfdump.py         # [Py]  极简 ELF64 解析（取机器码/后续加载内核用）
│   └── programs/*.asm     #      自测程序（fib/fact/mem/branch，运行打印 OK/BAD）
├── cli/main.go            # [Go]  加载/编排/JSON 输出（cgo 调 C ABI）
└── docs/ARCHITECTURE.md   #       分层设计、ISA 子集表、验证方法与演进路线
```

跨语言互操作只有一条通道：**C ABI 共享库**（`libarmemu.so`）。
Go 经 cgo、Python 经 ctypes 复用同一份内核，保证三种前端行为完全一致
（差分测试即证明）。

## 向「真机级」演进的阶梯（每层都有验收标准）

| 层 | 内容 | 验收标准 | 状态 |
|---|---|---|---|
| **L1** | AArch64 解释内核 + semihosting | 单元/差分/对拍全绿 | ✅ 完成 |
| **L2** | 设备模型：MMIO、PL011 UART、SP804 定时器、GICv2、异常入口/EL 切换 | 裸机程序经 UART 输出；定时器→GIC→IRQ 向量→IAR/EOIR→ERET 全链路差分通过 | ✅ 完成 |
| **L3** | 引导真实 arm64 Linux 内核（Image + DTB，x0=DTB，EL2→EL1 降落） | 串口出现内核版本与 `Unpacking kernel...`/shell 提示 | 🚩 r13 版本横幅达成；r14 闭环 KPTI 卡点（DTB RAM 超出后备内存）；r15 闭环 vmemmap_populate brk #0x800——根因=位域插入别名（UBFIZ/SBFIZ/BFI，imms<immr）未实现，内核 sparse 的 `memory_present` 把 section 8 标记写进 section 0 槽位，`__populate_section_memmap(pfn=0)` 起址越过 VMEMMAP_START 触发 mmu.c:1215 WARN_ON；r16 实现 Image 内嵌 `__bug_table` 解析（BUG/WARN 分流，WARN 打印继续）+ 补齐 cache/ID 系统寄存器族（CLIDR/CCSIDR/CSSELR/REVIDR/PFR1/ISAR1/ISAR2 + ID 空间兜底注册），内核越过 `__cpuinfo_store_cpu` 推进到内存初始化完成（Memory: 30216K/65536K available）；r17 闭环 deactivate_slab 空转——根因=LSE 原子族（CASP/CAS/LDXP/STXP）未实现且被独占块当单字 LDXR/STXR 静默错执行，内核越过 SLUB（SLUB: HWalign=64）推进到 ftrace 初始化，新卡点=ftrace 文本补丁（FIX_TEXT_POKE0 窗口）写入未生效 → ftrace_bug；r18 闭环 ftrace 卡点根因——ADD/SUB 寄存器形式 Rn=31 被当 XZR（应为 SP）致内核 aarch64_insn_read 缓冲区地址算错 → ftrace_init_nop -EINVAL；连带修复 boot.c DTB 放置（原文件尾恰为 nVHE BSS 起始被清零），内核 DTB 解析恢复；新接棒点=paging_init early_pgtable_alloc 分配失败 panic；r19 闭环该 panic——三连修复：①ADD/SUB 移位寄存器形式 Rn=31/Rd=31 纠正为 XZR（r18 SP 语义修复过广，neg x26,x26 被算成 SP-0x1000 毒掩码致 memblock_find_in_range_node 候选恒非法；扩展形式 bit21=1 保持 Rn=31=SP）；②__bug_table 扫描 flags 校验放宽 ≤0x0FFF（真实 WARN 表项含 BUGFLAG_TAINT 高位 0x0909，过严校验致整表识别失败）；③扫描器改存 brk 落点地址（原存表项偏移，disp≠0 时 bug_lookup 恒失配，WARN 全部误判致命）。**ftrace_init_nop 卡点闭环（ftrace: allocated 173 pages with 5 groups）**，WARN 正确分流，内核推进到 RCU/IRQ 初始化（NR_IRQS）；r20 闭环 jump_label 卡点——LDRSW/LDRSB/LDRSH 的 imm9 pre/post/unscaled 形式缺失（jump_entry_target 的 `ldrsw x3,[x1,#4]!`），并纠正符号扩展加载族 opc 语义反转（opc=2→Xt 64 位符号扩展、opc=3→Wt 32 位，原实现写反）+ imm9 门加 bit21==0 防 LSE 原子静默错执行；闭环 DTB 三缺陷（GIC phandle 缺失、SP804 clocks 误引 phandle、缺 arm,armv8-timer 节点）与 architected timer 寄存器族（CNTP/CNTV CTL/CVAL/TVAL + CNTKCTL_EL1，内核编码对拍），内核越过 timer init/Calibrating delay 推进到 LSM 初始化，新卡点=prepare_lsm err=3 毒指针访存故障；r21 闭环该毒指针四连根因——①DC ZVA 缺失（内核 memset 零填充大路径用 `dc zva`，原当 NOP → kcalloc 清零失效，SLUB freelist 编码值成 ordered_lsm_init 数组毒元素，探针 tools/diag_lsm21.c 逐环实测）实现 64B 对齐块写零；②arch timer CNTP/CNTV TVAL 改差值语义（读=CVAL−计数、写=CVAL=计数+(int32)TVAL）；③tpidrro_el0 补 MSR 编码；④contextidr_el1 编码纠偏（内核实测 0xD518D020）。内核越过 prepare_lsm/landlock/Yama/AppArmor/TOMOYO → SMP up → system-wide alternatives → VFS link_path_walk，新卡点=link_path_walk err=3 毒指针 x22，见 docs/HANDOFF.md 第 4 节 r21；r23 闭环 BPF JIT imm=-39 误报三连（32 位 ASR 符号扩展 / osdlr-oslar 编码 / 寄存器偏移 opc=3）+ EXTR 位段收尾，内核越过 ptp_classifier_init/clear_os_lock/vmstat 至 mod_node_state；r24/r25 闭环 mod_node_state cmpxchg 空转——寄存器偏移访存偏移宽度由 option 字段决定（UXTX/SXTX 64 位，不得用 sf mask 截断）+ UXTB/UXTH/SXTB/SXTH 合法化 + debug 断点四族注册 + MRS/MSR 未注册编码兜底（读 0/写忽略+警告行），内核越过 mod_node_state 新增 NET/DMA/audit/thermal/cpuidle 初始化输出；r25 补 ADC/SBC/ADCS/SBCS 进位链，内核深至 PCI quirks 初始化（100 亿预算耗尽 err=0 正常执行）|
| **L4** | Android 用户空间（AOSP/GSI arm64）跑在自研机器上 | 出现 launcher、可 adb 安装 APK | ⬜ |
| **L5** | root（Magisk）+ Frida-server + 指纹/反检测加固 | `frida-ps -U` 正常；hook 数据与真机一致；常规检测难以区分 | ⬜ |

L4/L5 的最终验收（装 App、桌面显示、Frida 调试）需要真实 Linux 宿主
（Docker/binder/GPU 或至少 KVM）配合；模拟器本体的开发与验证可在普通容器内完成。

## 国内镜像源（目标宿主使用）

```bash
# apt（Ubuntu/Debian）
printf 'deb https://mirrors.tuna.tsinghua.edu.cn/ubuntu/ noble main restricted universe multiverse\n' | sudo tee /etc/apt/sources.list.d/tuna.list
# pip
pip3 config set global.index-url https://pypi.tuna.tsinghua.edu.cn/simple
# Go
go env -w GOPROXY=https://goproxy.cn,direct
# GitHub release（frida-server 等）
# 优先 https://gh-proxy.com/https://github.com/... 或 gitee 镜像搬运
```

## 实测环境备注

开发/验证环境：x86_64 容器，clang 18（兼作 aarch64 交叉汇编基准）、Go 1.24、
Python 3.12；无 gcc、无 KVM、无 Docker、无 GPU。
因此 L1 全部测试为**宿主机原生执行**（模拟的是 ARM64，跑的是 x86_64）；
L2 起的外设与启动验证同样可在该环境进行，直至需要图形桌面。
