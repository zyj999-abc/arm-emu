# arm-emu 迭代计划（L3 → L5）

> 目标：达到「root 真机级」体验。本文是唯一有效的进度计划；每层验收命令均可在本机
> 复现。凡标 ✅ 的事件都必须附实测输出；凡标 ⬜ 的事件不允许在任何文档中声称完成。

## 环境事实与约束（2026-12-01 实测）

- x86_64 容器：4 vCPU / 7.6G；clang 18（可交叉汇编 aarch64）、go 1.24、python3.12；
  无 KVM / Docker / GPU / root；无 gcc（Go 用 CC=clang）。
- 宿主网络可达国内镜像（tuna）与 cd.kernel.org。
- 结论：
  - L3 内核引导（TCG 级解释执行）本地**可完全验证**，无需 KVM——瓶颈是解释器性能。
  - L4 图形桌面（virtio-gpu）**本地不可验证**（无宿主 KVM/GPU），但 `adb over TCP`
    与 APK 安装可通过纯软件路径验证；显示部分列为「需外部条件」。
  - L5 Frida-hook、指纹反检测为纯用户态行为，本地可验证。

## L3：引导真实 arm64 Linux 内核

按依赖拆成三个可独立验收的里程碑。

### L3.1 引导协议层（✅ 本轮完成）

| 验收项 | 命令 | 证据 |
|---|---|---|
| Image 头解析（magic `ARM\x64`@0x38、image_size、text_offset） | `make boottest` | build/boottest.log |
| DTB 构造与传递（x0=DTB 物理地址，x1..x3=0） | 同上 | 同上 |
| EL2→EL1 降落（SPSR_EL2.M[3:2]=01b + ERET） | 同上 | 同上 |
| 异常向量（VBAR_EL1 + IRQ 偏移）与 PL011 串口输出 | 同上 | 同上 |

实现：
- `tools/mkdtb.py`：Python 独立生成最小 FDT/DTB（memory / chosen / GIC / UART /
  timer 节点，FDT 结构逐字节按规范手写，不依赖 dtc）。
- `core/boot.c`：`armemu_boot_*` API —— 解析 Image 头、按 text_offset 装载、
  放置 DTB、设置启动寄存器与起始 EL。
- `tests/boot_test.S`：构造的测试内核（仅使用已实现指令子集），覆盖上述四项。
- 真实内核 `build/Image`（Debian 6.1.0-50-arm64）已完成头解析实测；
  整机引导见 L3.2。

### L3.2 �齐指令子集 → 真实内核引导（下一个里程碑）

真实 arm64 内核 head.S + 初始化路径需要的最小增量（按内核反汇编驱动，逐条对拍）：

1. 系统寄存器读写全量补齐：`id_aa64*`、`mpidr_el1`、`midr_el1`、`cntfrq/cntp/cntv`、
   `icc*`（GIC 系统寄存器）、`oslar_el1` 等（MRS/MSR 编码已与 clang 对拍机制就绪）。
2. 指令增量：异常级完整支持（EL1/EL2 全套系统寄存器槽）、`csdb/isb/dsb/dmb`（nop 语义）、
   `brk`、`adrp+add`（取地址）、`ldr (literal)`、LDP/STP、`msr sctlr/tcr/ttbr0/...`
   （存储槽已预留）、atomics（LSE 前后兼容：LDXR/STXR 必做）。
3. MMU 语义：初期可按「恒等映射直通」实现（TTBR/SCTLR.M 校验 + 特性寄存器读数），
   随后在 L3.3 引入两级页表遍历（VMSA 简化模型：4K/16K granule、levels 0-3）。
4. GICv2 系统寄存器接口（ICC_IAR0/1、ICC_EOIR…）映射到现有 GIC 设备模型。

验收命令（分阶段）：
- 阶段 A：`./build/armemu boot build/Image --dtb build/board.dtb --trace head`
  → 串口出现 `Booting Linux on physical CPU 0x0000000000`。
- 阶段 B：同命令 → 出现 `Linux version 6.1.0-50-arm64`（版本横幅）。
- 阶段 C：同命令（busybox initramfs）→ 出现 `/ #` shell 提示，`uname -a` 输出可读。

本地可验证性：全部可验证（解释器速度约 ~10-50M insn/s，内核启动至 shell
预计 <5 亿条指令，分钟级）；根文件系统用 busybox 静态 arm64 二进制拼装 initramfs。

### L3.3 交互 shell

- 宿主 stdin 注入 UART RX（`armemu_uart_putc` 已具备），实现可交互 `/ #`。
- 验收：脚本化输入 `uname -a`、`ls /`，串口回显与输出正确。

## L4：Android arm64 用户空间

1. L4.1：Debian arm64 用户空间（chroot 级 initramfs，glibc）跑通 `apt`、`python3`
   —— 验收：`./build/armemu boot ... --initramfs debian-rootfs.cpio.gz` 内
   `python3 -c 'print(1+1)'` 输出 2。本地可验证。
2. L4.2：Android GSI arm64（system.img）+ binder 模拟。binder 需在设备模型层新增
   `/dev/binder` 伪设备（自研协议桥）。风险最高，需先审计 Android init 对
   binder/ashmem 的硬依赖。显示（SurfaceFlinger）本地不可验证（无 GPU），
   降级为「headless Android + adb over TCP」验收：`adb connect` 后
   `pm install /data/app/demo.apk` 成功、`am start` 拉起 Activity（logcat 可见）。
3. L4.3：APK 安装运行验收：`adb install` 一个自研 hello-world APK，前台运行
   （headless 下以 dumpsys activity / logcat 证据替代屏幕截图）。

## L5：root + Frida + 反检测

1. L5.1 root：直接实现 `ro.secure=0` + `su` 守护（自研设备无需 Magisk 补丁 boot），
   验收：`adb shell su -c id` 返回 uid=0。
2. L5.2 Frida：frida-server-arm64 随 initramfs 启动；宿主（x86_64）frida 客户端
   经端口转发连接。验收：`frida-ps -U` 列出进程；`frida -U -n <app> hook` 拿到
   与真机一致的数据。
3. L5.3 反检测：prop 指纹（Build.*、qemu/goldfish/ranchu 字样清除）、
   `/proc/cpuinfo` 对齐真机（Midr/特性集真实化）、缺失传感器/基线的合理化伪装、
   常见 root 检测路径（su 位置、magisk 名称）的可控策略。验收：对开源检测 App
   （如 RootBeer 样例）实测结果与真机一致。

## 本轮（L3.1）实测记录

- 基线：`make check` → 单元 failures=0 / 差分 6/6 / 编码 41/41（2026-12-01 复核）。
- 真实内核镜像：Debian `linux-image-6.1.0-50-arm64`（tuna 镜像下载，33MB），
  0x38 处魔数 `41 52 4D 64`（`ARM\x64`）校验通过，text_offset=0。
- L3.1 验收输出：见 `build/boottest.log`（生成于 `make boottest`）。
