# arm-emu 架构设计

## 1. 分层总览

```
┌─────────────────────────────────────────────┐
│ L5 逆向工作台：root / Frida / 指纹伪装         │  （待建）
├─────────────────────────────────────────────┤
│ L4 Android 用户空间（AOSP/GSI arm64 镜像）    │  （待建）
├─────────────────────────────────────────────┤
│ L3 启动协议：Image+DTB、EL2→EL1、异常向量      │  （待建）
├─────────────────────────────────────────────┤
│ L2 设备模型：MMIO/PL011 UART/SP804/GIC        │  （下一里程碑）
├─────────────────────────────────────────────┤
│ L1 AArch64 解释内核（C ABI）                   │  ✅ v0.1
└─────────────────────────────────────────────┘
        ↑ 同一 C ABI 被 Go(cgo) / Python(ctypes) 复用
```

设计原则：**每层只做一件事，每层都有独立可执行的验收程序**。
不允许跨层「先假设能跑」：L2 没通之前不写 L3 的引导代码。

## 2. L1 内核（已完成）

- 状态：`x[31]`（X31 零寄存器语义在读写点处理）、PC、NZCV、各 EL 的 SP、
  当前 EL、系统寄存器表（名称→实测编码→存储槽）。
- 访存：平坦小端内存 + 边界检查；越界置 `last_err` 并终止运行。
- 停机：semihosting `SYS_EXIT` 把 PC 置 0；`emu64_run` 检测后返回 0。
- 时间片：`max_insns` 耗尽返回 1（供将来多任务/调度用）。
- ISA 子集与实测编码来源见 `core/arm64.c` 头部注释；所有编码均可在
  `tools/enc_conformance.py` 中对拍复现。

## 3. 验证方法论：三实现差分

| 实现 | 语言 | 角色 |
|---|---|---|
| core/arm64.c | C | 被测主体（性能与 ABI 载体） |
| tools/refmodel.py | Python | 独立参考模型（按 ARM ARM 语义另写） |
| tools/asm.py | Python | 独立编码器（按位域公式另写） |

- **行为差分**：同一二进制 → C 与 refmodel 各执行一遍 →
  比较 rc/pc/31 个通用寄存器/NZCV/半主机输出/SHA256(内存)。任何一位不一致即失败。
- **编码差分**：同一批汇编语句 → asm.py 与 clang 官方编码器逐条对拍。
- **单元测试**：手工构造的指令序列直接断言寄存器/标志（不依赖汇编器）。

这套「三实现互为基准」的方法已经抓出过真实缺陷（add/sub 寄存器形式基值、
MRS 操作数顺序、MOVK 32 位零扩展、分支偏移基准），是后续每一层都要沿用的纪律。

## 4. L2 设备模型（✅ 已完成，差分全绿）

实现位于 `core/machine.c`，对端在 `tools/refmodel.py` 的 `DefaultMachine`。

- **地址映射**：`0x0800_0000` GICD、`0x0801_0000` GICC、`0x0900_0000` PL011 UART0、
  `0x0A00_0000`/`0x0A00_0100` SP804 定时器 0/1（沿用 QEMU virt 惯例）。
- **中断号**：UART0=33、TIMER0=36（配套 DTB 需写明）。
- **计时基准**：内核步数周期 `e->cycles`，与执行严格同步、可重放；
  定时器 VALUE 以周期为单位递减，到期置 RIS 并向 GIC 申请电平中断。
- **异常模型**：IRQ 进入 `VBAR+0x280`、FIQ 进入 `VBAR+0x200`；
  SPSR_EL1 打包 NZCV/DAIF/M，ELR_EL1 保存返回 PC；ERET 完整恢复。
- **GIC 语义**：pending 为「设备源电平」——EOIR 只清 active，pending 随源
  （定时器 INTCLR / UART FIFO）撤销；signal 沿上升沿触发内核 pending。
- **已知简化（后续按需细化）**：无优先级抢占/嵌套；SPI 边缘源未建模；
  PL011 FIFO 深度/RX 超时未建模；GICD ITARGETS 固定 CPU0。

迭代中发现并修复的缺陷（全部由差分/对拍抓出）：
- 向量偏移缺失（早期 ERET 直接回 VBAR）；
- EOIR 误清电平 pending 导致的处理程序内竞态；
- GIC 选中算法 `(int)best` 把 0xFFFFFFFF 变成 -1 导致永远选不中（C 参考 Bug）；
- DAIFSet/Clr 立即数形式编码、ARM64 分支偏移基准等。

## 5. L3 Linux 启动规格（🔶 L3.1 引导协议层已完成，差分/验收全绿）

- **L3.1（✅）**：
  - `core/boot.c`：Image 头解析（magic `ARM\x64`@0x38、text_offset、image_size）、
    按 text_offset 装载、DTB 放置于镜像后 4K 对齐处、启动寄存器
    （x0=DTB 物理地址，x1..x3=0）、以 EL2 + DAIF 全屏蔽启动。
  - `tools/mkdtb.py`：逐字节按 FDT 规范生成最小 DTB（memory/chosen/GIC/UART/timer）。
  - `tools/linkbin.py`：极简 ELF64→裸 Image 链接器（处理 MOVW_UABS_G0/G1_NC 重定位），
    补齐本机无 aarch64 链接器的缺口。
  - `tests/boot_test.S` + `tests/test_boot.c`：验收程序，串口输出
    `BOOTTEST` / `EL2->EL1 DROP OK` / `DTB PTR OK`；真实 Debian 6.1 arm64 内核
    Image 头解析实测通过（`make boottest`）。
  - 迭代中抓出并修复的真实缺陷（全部由验收/差分抓出）：
    - B/BL 解码区分位错误（bit26→bit31），向后 `b` 误置位 x30；
    - ERET 跨 EL 降落时先改 EL 后读 ELR 的顺序错误；
    - ERET 的 SPSR.M 未按 M[3:2] 归一化异常级（EL1h=0b0101 被当成 EL5）。
- 输入：官方 `Image`（arm64 内核，镜像源见 README）+ 自建 DTB
  （描述 UART/定时器/GIC/内存，节点与 QEMU virt 兼容）。
- 引导协议：内核期望从 `x0=DTB 物理地址`、EL2（或 EL1，视内核配置）启动，
  MMU/缓存关闭。内核头 64 字节含 magic `ARM\x64`，需校验后再放行。
- 降落路径：若以 EL2 启动，需实现 `HCR_EL2`、`SCTLR_EL2`、
  `CNTHCTL_EL2` 与 `ERET` 到 EL1（含 `SPSR_EL2` 的 M[3:2]=01b）。
- 串口作为 primary console；第一条验收线：出现内核版本横幅。
- L3.2 待办：系统寄存器全量补齐（ID/MPIDR/CNT/ICC…）、LDP/STP/原子指令、
  adr/adrp、恒等映射 MMU 直通 → 两级页表遍历；详细计划见 `docs/PLAN.md`。

## 6. L4/L5 规格（概要，落地时细化）

- L4：AOSP/GSI arm64 system 镜像 + vendor 最小集，配合 L3 的机器模型启动；
  显示用 virtio-gpu（guest 侧 fbdev/VirtIO-GPU 二选一，看镜像支持）。
- L5：
  - root：Magisk 补丁 boot 镜像或直接 `ro.secure=0` + su 守护；
  - Frida：frida-server（arm64）随系统启动，SELinux permissive；
  - 反检测：从 prop 指纹、`/proc` 暴露面、常见模拟特征（qemu 痕迹、
     goldfish/ranchu 设备名、缺失传感器/基带）逐项对齐真机基线；
    该部分在 L4 有实际目标 App 之后再迭代。

## 7. 工程纪律

1. 每新增一条指令/寄存器，必须同时更新：C 解码、refmodel、asm.py、
   enc_conformance 语料、至少一个差分程序。
2. 任何「未实测」的能力不得写进完成清单；文档明确区分 ✅/⬜。
3. 下载统一走国内镜像（README 第 6 节），脚本里集中配置、可覆盖。
