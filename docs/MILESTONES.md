# arm-emu 阶段成果档案（Milestones）

> 远程仓库：https://github.com/zyj999-abc/arm-emu （公开）
> 北极星：**完全模拟 ARM，做一台在电脑上运行的 root 真机**
> 维护约定：每突破一个阶段，整理本文件并推送一次；每个阶段对应一个 git tag。

## 阶段总览

| 阶段 | 状态 | 达成时间 | Tag |
|---|---|---|---|
| M0 · L1+L2 内核与设备模型 | ✅ 全绿 | 2026-11 底 | `milestone-m0-l1l2` |
| M1 · L3.1 引导协议层 | ✅ | 2026-12-01 | `milestone-l3.1-boot` |
| M2 · L3.2-A 指令/系统寄存器补齐 | ✅ | 2026-12-01 | `milestone-l3.2a` |
| M3 · **L3.2-B 真实内核横幅** | ✅ | 2026-12-02 05:38 | `milestone-l3.2b-banner` |
| M4 · 内核语义深挖（r4–r23） | ✅ 批次 | 2026-12-02 | `milestone-r4-r23` |
| M5 · L3 收尾（Run /init） | 🔄 接近达成 | — | 达成后补 |

## M0 · L1 AArch64 解释内核 + L2 设备模型
- C 内核 + Python 独立参考模型 + clang 官方编码对拍，三实现互为基准；差分 9/9、编码 53/53、单元 failures=0。
- 设备模型：PL011 UART0、SP804、GICv2、异常/EL 切换。

## M1 · L3.1 引导协议层
- Image 头解析、DTB 构造与 x0 传递、EL2→EL1 降落、UART 早期输出；`make boottest` 通过。
- 修复 B/BL 解码位(bit31)、ERET 跨 EL 等真实缺陷。

## M2 · L3.2-A
- LDP/STP、ADR/ADRP、只读系统寄存器族、CLI `boot` 子命令与指令级 trace。
- 修复 LDP/STP offset imm 遗漏、sysregs 容量溢出等。

## M3 · L3.2-B 🎉（里程碑：真实内核跑起来）
- **实测：自研模拟器引导真实 Debian arm64 内核，串口输出 `Linux version 6.1.0-50-arm64`**（提交 `a605ff2`）。
- 关键根因链（全程实测闭环）：`mkdtb.py` FDT 对齐违规 → DTB 遍历终止 → memblock 空 → panic；同因曾致长期"输出盲"。
- 打通 earlycon→UART 捕获通路，后续验收具备实证通道。

## M4 · r4–r23 语义深挖（代表成果）
一路把真机语义逐层抠平，代表性闭环：CSEL taken 缺失、ADD/SUB SP(Rn=31) 三种形式、EXTR 移位量位段、ASR 32 位符号扩展、REV32/16 lane、LSE 原子族(CASP/CAS/LDXP/STXP)、DC ZVA、arch timer(TVAL 差值语义)寄存器族、`__bug_table` BUG/WARN 分流、arch timer/DTB 契约缺陷等；每处均带双向单测入库。
- 内核推进轨迹：EL2 finalise → sched_clock → KASLR → DTB 解析 → memblock/NUMA/vmemmap → percpu → ftrace → RCU/IRQ → LSM → SMP up → VFS link_path_walk → BPF JIT → vmstat，至 `mod_node_state` 正常执行（err=0）。

## M5 · L3 收尾（接近达成）
- 目标：initramfs unpack / `Run /init`，达成即 L3 收尾；随后转入 L3.5（语义单源+代码生成器、最小 JIT）与 L4（Android arm64 用户空间）。
- r27 进展（2026-12-02）：EL0 缺页同步异常注入（FAR/ESR_EL1 + take_sync_abort）+ initrd 装载（/chosen 回填）落地；闭环 SPSR_EL1 MSR 缺失根因（msr spsr_el1 被兜底忽略致 ERET 落回 EL1）+ FPCR/FPSR 双向注册；实测内核已 Run /init → kernel_execve → ERET 进 EL0，init 首指令（pc=0x1000000）SIGILL——用户进程 pgd 为空是最后一个语义缺口。
- 差的最后一步：修复用户 pgd 拷贝/切换路径 → init 真正跑起来（串口出现 Run /init + init 输出）→ M5 ✅ + tag `milestone-l3-userland`。

## 工程纪律（沿用）
三实现互为基准；「理论上能跑」不算完成，必须有本机可复现实测；每修一处补双向单测（taken true/false、sf 0/1）；改 C 必重编 libarmemu.so 与 CLI 与探针；所有改动限定项目目录内。
