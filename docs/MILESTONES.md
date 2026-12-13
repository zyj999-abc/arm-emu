# arm-emu 阶段成果档案（Milestones）

> 远程仓库：https://github.com/zyj999-abc/arm-emu （**公开**，可直接搜索）
> 北极星：**完全模拟 ARM，做一台在电脑上运行的 root 真机**
> 维护约定：每突破一个阶段，整理本文件并推送一次；每个阶段对应一个 git tag。

## 阶段总览

| 阶段 | 状态 | 达成时间 | Tag |
|---|---|---|---|
| M0 · L1+L2 内核与设备模型 | ✅ 全绿 | 2026-11 底 | — |
| M1 · L3.1 引导协议层 | ✅ | 2026-12-01 | — |
| M2 · L3.2-A 指令/系统寄存器补齐 | ✅ | 2026-12-01 | — |
| M3 · **L3.2-B 真实内核横幅** | ✅ | 2026-12-02 05:38 | `milestone-l3.2b-banner` |
| M4 · 内核语义深挖（r4–r23） | ✅ 批次 | 2026-12-02 | — |
| M5 · L3 收尾（Run /init） | ✅ | 2026-12-03 | `milestone-l3-userland` `milestone-l3-console` |
| M6 · **L4a 真实 Debian 用户态** | 🚩 tag `milestone-l4-userland`@e499bfd；当前 HEAD 同脚本未稳定复现（停点 pc=0x400404） | 2026-12-04 起 | `milestone-l4-userland` |
| M7 · **技术债与可复现基线** | 🔄 本轮收口（TD-01/02/05/06；SIMD 差分 TD-03、perf 分支 TD-04 待定） | 2026-12-13 | — |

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

## M5 · L3 收尾 ✅（2026-12-03，tag `milestone-l3-userland`）
- **实测：串口出现 `Run /init as init process`，用户态 init 在 EL0 稳定运行**（mov/adr/mov/mov/svc(write) → 内核缺页处理 → ERET 回用户 → pause 挂起；多次 boot rc=1/0 err=0，无 panic，PID 1 存活至预算结束）。
- r27–r29 闭环链（全程实测）：EL0 缺页同步异常注入 + initrd 装载 → SPSR_EL1 MSR 缺失 → FAR_EL1/ESR_EL1 注册编码纠偏（CRn 位段，init 首指令 SIGILL 根因）→ **PL011 PrimeCell PID/CID 缺失**（amba 枚举读 0 静默失败 → ttyAMA0 不注册 → /dev/console 打不开）+ DTB uart0 缺 apb_pclk → **init.S 补 console fd dup**（6.1 内核只开 fd0）。
- 待闭环（下一接棒点）：init `write` 输出仍未上串口——tty 写路径为中断驱动 TX（PL011 TXIM/TXRIS + GIC），模拟器侧未实现；console 打开（无 "unable to open an initial console" 警告）与 pl011 probe（`no DMA platform data` 行）均已实证。
- 证据：build/boot-r29a/b/c.log（三次 CLI boot 对比：PID/CID 修复前后、fd dup 前后）、tests/test_core.c（test_pl011_pidcid/test_esr_far_encoding）、tools/init.S、tools/diag_r28.c、提交 e7878ae/11a77a1/5801b04。

## M6 · L4a 真实 Debian 用户态（在途，r24–r50 主线；L4b Android 自 M11 起）
目标：自研机器上运行**真实 Debian arm64 busybox-static 用户态**（execve 深入 libc），验收串口出现 `L4-REAL-USERLAND`（tools/init-l4.sh）。

代表性闭环链（全程实测、双向单测入库、`make check` 全绿）：
- **r38** PTE AP[1]/APTable 权限语义落地：EL0 对 RO 页写注入权限中止（修复前静默成功）。
- **r40** EL0 AP 写检查 ARM64 编码写反修复（bit7=PTE_RDONLY），kill-init 根因闭环。
- **r41** ESR_EL1.WnR 缺失补齐 + r40 停点定性纠偏（48 位用户地址误判）。
- **r42** 权限中止 FSC 非法值修复（0x2F→0x0F），落内核 fault_info[] unknown 根因闭环。
- **r44** SIMD regoff 漏 V 位根因闭环。
- **r45** busybox strlen SIMD 长尾 12 条批量闭环：FMOV/CNT/ADDV/LD1/ST1 多结构/CMEQ×2/SHRN/BIT/EXT/CMHS + MOVI/LDP-STP 门漏判修复。
- **r47** 探针伪影清理（r46 误删 `take_sync_abort` elr 行恢复），确立「不得改 take_sync_abort、改用 step_hook 入口快照」纪律。
- **r48** SIMD regoff 缩放 S 位修复（`str s0,[x0,x3,lsl #2]` 偏移误算 x3<<32），init SIGSEGV 根因闭环；新停点 0x400d4c。
- **r49** 0x400d4c 定性纠偏（实为未实现指令，非取指缺页）+ 4 组 AdvSIMD 闭环：MAXP/MINP（pairwise+有/无符号）、LD1/ST1 多结构后变址写回、USHR/SSHR 向量移位立即数、BIC；init 越过 0x400d4c/0x40107c/0x40109c，推进至 **pc=0x4010a4**（`tbl v0.16b,{v4,v5},v1` 未实现）。

当前停点与下一接棒点见 docs/HANDOFF.md 第 4 节 r49/r50。
证据：build/boot-r*/*.log、tools/diag_rXX.c、提交 f867a02 / 9d4b85f / cf9eb2e4 / 35daa014 / 3a381102 / 5b7097e4 / 1f99dd6c / 8dd6c866 / a64aae79 / 257150fa。

## 后续里程碑（M8–M13，规划见 docs/PLAN-NEXT.md §5）

| 阶段 | 内容 | 状态 |
|---|---|---|
| M8 · L4a | Debian 精简 rootfs + shell 完整 init 序列 | ⬜ |
| M9 · 设备模型改造 | SP804 迁址、DRAM ≥1GiB、virtio-mmio/net、DIY framebuffer | ⬜ |
| M10 · JIT 原型 | 线程化解释 → 块级 TCG v1 + SMC 页失效 | ⬜ |
| M11 · L4b | ACK 内核 + GSI + binder | ⬜ |
| M12 · L5 | root + Frida | ⬜ |
| M13 · 反检测与度量 | 指纹对齐 + 性能落地 | ⬜ |

## 工程纪律（沿用）
三实现互为基准；「理论上能跑」不算完成，必须有本机可复现实测；每修一处补双向单测（taken true/false、sf 0/1）；改 C 必重编 libarmemu.so 与 CLI 与探针；所有改动限定项目目录内。
