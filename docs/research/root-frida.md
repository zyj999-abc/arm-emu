# arm-emu L5 验收标准与实现路线：root + Frida + 反检测对齐

> 调研日期：2026-12-13（全部来源以此日访问为准）
> 性质：防御/工程研究。目标是「可测的真机可观测特征对齐」，不是绕过任何具体平台的风控。
> 方法：web_search / web_fetch，优先官方文档（Magisk、Frida、developer.android.com），知名开源仓库为辅；
> 每条结论标注【事实】（有出处）或【推断】（基于 arm-emu 代码/机理推导）。文末附来源清单。
> 标注意义：全文「反检测」均指**环境保真度（fidelity）**：让模拟器在通用可观测维度上逼近真机，
> 而非针对某款 App 的反作弊/风控做规避。

---

## 0. 当前项目基线（决定 L5 的前置条件）

- 【事实·项目】arm-emu 已完成 L1–L3：真实 Debian arm64 Linux 6.1 内核引导、EL0 用户态 init 稳定运行；
  设备模型为 PL011 UART @ 0x0900_0000、SP804 @ 0x0A00_0000、GICv2 @ 0x0800_0000，异常/EL 切换闭环（README/MILESTONES）。
- 【事实·项目】L4（真实 Android arm64 用户态：launcher + adb 装 APK）为必需前置，尚未达成；
  L5 验收项在 L4 之后才具备执行环境（见 §7 Phase 0）。
- 【事实·项目】指令级为**在 x86_64 宿主上解释执行真实 ARM64 指令**（非 x86 客户机 + NativeBridge），
  因此 guest 内是「纯 ARM64 世界」，不存在 ARM 翻译层。
- 【事实·项目】当前 CPU/设备标识：`core/arm64.c` 设 `MIDR_EL1 = 0x410FD080`（注释即「伪装 Cortex-A72」）；
  `tools/mkdtb.py` 根节点 `compatible = "armemu,virt"`，CPU 节点 `compatible = "arm,cortex-a72"`；
  机器地址映射沿用 QEMU virt 惯例。→ 这三处是最直接的泄漏面，见 §8。

---

## 1. Magisk 工作原理与其在「无解锁 bootloader / 自定义内核 / 自定义设备树」下的适配难点

### 1.1 组成与启动链【事实，来源 M1/M2/M5】

Magisk 是 systemless（不改只读分区）框架，四件套：MagiskSU（root 授权）、Magisk Modules（模块挂载）、
MagiskBoot（boot 镜像解包/修补/重打包）、Zygisk（注入每个 App 进程）。另有 resetprop（属性直改）与
DenyList（按进程回滚 Magisk 修改）。

启动链（details.md「Magisk Booting Process」）：
1. **pre-init**：`magiskinit` 取代 `init` 成为第一个进程。早期挂载 `sysfs/procfs/devtmpfs`；
   SAR 设备拦截首阶段 init 的 `SwitchRoot`（bind-mount `magiskinit` 覆盖 `/system/bin/init`，
   或十六进制改写 `/init`）；向 `init.rc` 注入 Magisk 服务、应用 `overlay.d`；
   **按架构三选一补丁 SELinux 策略**：2SI(Android 10+) 用 `LD_PRELOAD=init-ld` 钩 `security_load_policy`；
   Treble(8.0–9.0) 与 Legacy(7.x) 用 selinuxfs FIFO 暂停 init 再替换 `/sys/fs/selinux/load|enforce`；
   最后恢复原始 init 并 exec。
2. **post-fs-data**：`/data` 解密后启动守护进程 `magiskd`；评估 Safe Mode（连续两次未达 `boot_completed`
   或按键/应用触发则禁用全部模块与 Zygisk）；执行 `post-fs-data.d` 与模块 `system.prop`；对模块做 magic mount。
3. **late_start service**：执行 `service.d` 与各模块 `service.sh`（非阻塞）。
4. **boot-complete**：`sys.boot_completed=1` 时清零 bootloop 计数、挂载 preinit 存储、收尾 Zygisk。

关键路径（防检测设计）：一切落在 tmpfs 与 `/data/adb`（现存目录、700、secontext `adb_data_file`、
位于 FBE 设备加密存储）。SELinux 侧新增 `magisk`（unconstrained/permissive 域）、`magisk_file`、
`magisk_log_file` 及允许 zygote/shell/platform_app/system_app/priv_app/untrusted_app* 连接 magisk socket 的规则。

### 1.2 模块 / Zygisk / DenyList / resetprop【事实，来源 M1/M3/M4】

- **模块**：`/data/adb/modules/<id>/`，含 `module.prop`、`system/`（递归合并进 `/system`，可用 `.replace` 整目录替换）、
  `zygisk/<abi>.so`、`post-fs-data.sh`、`service.sh`、`system.prop`、`sepolicy.rule`；`skip_mount/disable/remove` 为状态标志。
- **Zygisk**：让模块代码在每个 App 进程 specialization 前运行（zygote 注入），是 DenyList 完整工作的前提。
- **DenyList**：`Enforce DenyList` + 配置包名/进程名；官方文案「位于拒绝列表中的进程将回滚所有 Magisk 修改」。
  实现为在目标进程启动时回滚其可见的 Magisk 挂载/痕迹（mount namespace 隔离）。源码位于
  `native/src/core/deny/{cli.cpp,deny.hpp}`。命令行：`magisk --denylist status|enable|disable|add PKG [PROC]`。
- **resetprop**：绕过 `property_service` 直接改 `prop_area`，用于 `ro.*` 只读属性；副作用是不触发 `on property:` 事件。
- 官方已声明（FAQ）「Magisk no longer handles root hiding」，深层隐藏由社区 Zygisk 模块承担（Shamiko 等）。

### 1.3 无解锁 BL / 无自定义内核 / 无自定义 DTB 的适配难点【事实+推断】

- **无解锁 bootloader（本项目不存在 bootloader）**：Magisk 官方安装前提是解锁 BL + `fastboot flash` 修补后的
  boot/init_boot/vendor_boot/recovery 镜像。arm-emu 没有 BL、没有 AVB/vbmeta 校验，所谓「刷机」就是把
  模拟器加载的内核 + ramdisk/Android-boot 镜像替换掉——**安装反而更简单**。官方对模拟器场景有明确通道：
  `./build.py emulator [Magisk APK]` 在运行中的模拟器临时起 Magisk（冷启动不持久），或对 AVD 的
  `ramdisk.img` 打补丁实现持久化（来源 M3）。本项目应走「持久化镜像补丁」路线。
- **无自定义内核**：Magisk 的 SELinux 补丁走 `LD_PRELOAD`/selinuxfs FIFO，**不需要自定义内核**；
  但 Zygisk/DenyList 依赖 mount namespace、SELinux enforcing 与 init 的 rc/property 语义。
  官方 FAQ 明确「模拟器必须启用 SELinux」。因此若内核/用户态把 SELinux 设为 permissive 或关闭，
  Zygisk/DenyList 的挂载隔离与域转换语义会偏离真机。→ 需保持 `CONFIG_SECURITY_SELINUX` + enforcing。
- **无自定义设备树**：Magisk 本身不关心 DTB；难点在**上游 Android 启动**：必须选择一种 boot method
  （A/B/C，Type I–IV）与 ramdisk 布局，`magiskinit` 才能正确拦截 SwitchRoot / 注入 init.rc。
  本项目可主动定义一个简单布局（推荐 Method C / Type IV，Android 10+ 惯例），从而精确控制。
- **真正的难点不在 Magisk 而在 Android 前置**：动态分区/super、FBE 加密、init 的 2SI 分段、
  `property_service` 只读属性时序、GMS/Play 服务的设备认证。这些是 L4 的内容。
- **完整性收益有限**：Magisk 的设计目标包含「不改系统分区以通过完整性校验」，但本项目无 AVB 硬件根，
  且 Play Integrity 的 DEVICE/STRONG 需要 Google 认证的硬件密钥（见 §3/§5）。Magisk 在这里的价值是
  **提供 su/模块/Zygisk/DenyList 能力**，不是保证通过完整性认证。

---

## 2. Frida 架构与 ARM64 支持现状

### 2.1 三层与三种模式【事实，来源 F1/F2/F3/F4】

- **Gum**：C 实现的插桩核心（Interceptor 改写函数入口、Stalker 逐指令跟踪、Writer/Relocator 生成/搬运代码）。
  JS 运行时由官方 welcome 页明确为 **QuickJS**（早期文档曾写 V8/Duktape，以现行官方页为准）。
- **frida-core**：物流层，把 GumJS 打包成共享库（agent）注入目标进程，并提供双向通信、枚举进程/App/设备。
- **frida-server**：设备端守护进程，把 frida-core 暴露在 TCP，默认监听 `localhost:27042`。
- **三种模式**：Injected（默认，需 root，server 常驻）、Embedded（`frida-gadget` 嵌入 APK，免 root）、
  Preloaded（gadget 从文件系统自动跑脚本）。

### 2.2 注入机制与连接方式【事实/推断】

- 注入后端在 Linux/Android 上基于 **ptrace**：挂起目标线程 → 分配内存 → 载入 agent `.so` → 恢复执行
  （hacking 页指向 `src/linux/frida-helper-backend.vala`；社区亦一致描述为 ptrace+dlopen）。
- 需要 root 才能注入任意进程；受 SELinux 域转换限制（`frida-server` 需以 root/magisk 域运行）。
- 连接方式：**USB**（adb forward tcp:27042）或 **TCP/WiFi**（`frida-ps -H <host>:27042` / 网络 adb）。
  对 arm-emu 而言没有物理 USB，等价于「虚拟网络 + adb over TCP + forward」。

### 2.3 ARM64 支持现状【事实】

- 官方 release 按 `<组件>-<版本>-android-<arch>.xz` 提供二进制，长期包含 **android-arm64**
  （另含 arm/x86/x86_64）；Frida JS API 暴露 `Arm64Writer`/`Arm64Relocator`。
- 本次实测抓取 GitHub API：最新正式版 **Frida 17.31.1，发布于 2026-12-08**，资产含 linux/windows/xnu 的
  arm/arm64/x86/x86_64 构件（来源 F5）。android-arm64 server 属常规发布物。
- 结论：**ARM64 为一等支持目标，无架构障碍**；约束只在「guest 是否提供可用的 ptrace + linker + SELinux 语义」。

### 2.4 Frida 自身可被观测的痕迹（与模拟器检测无关，但属于反检测面）【事实+推断】

- `frida-server` 文件名/位置、TCP 27042 监听、`/proc/self/maps` 中 agent/gum 库名、
  线程名（`gmain/gdbus/gum-js-loop`）、端口连通性。官方文档仅建议「重命名/移动到 `/dev`」等
  通用 hygiene（F2）。这些属**工具层加固**，需与 §8 的「目标进程视图」一并测量。

---

## 3. Android 常见检测面（分类）

> 以下为通用可观测面枚举，用于定义验收测量项。二手社区来源（CSDN/anti-emulator 项目）仅作线索，
> 最终判据以「命令实测输出」为准。

1. **系统属性**：`ro.kernel.qemu`、`ro.hardware=goldfish/ranchu`、`ro.product.device=generic/ranchu`、
   `init.svc.qemud` / `init.svc.qemu-props`、`qemu.hw.mainkeys`、`ro.bootmode/ro.boot.hardware`、
   `ro.debuggable`、`ro.secure`、`ro.build.tags/type/flavor/fingerprint`、`persist.sys.usb.config`、`gsm.*`。
2. **/proc、/sys**：`/proc/cpuinfo`（Implementer/Part/Features/Architecture）、`/proc/version`、
   `/proc/self/maps`、`/proc/self/status`（TracerPid）、`/proc/mounts|mountinfo`、`/proc/net/tcp`、
   `/sys/firmware/devicetree/base/compatible`、`/dev/qemu_pipe`、`/dev/goldfish_sync`、`/dev/socket/qemud`。
3. **文件系统 root 痕迹**：`/system/xbin/su`、`/sbin/magisk`、`/data/adb/magisk`、`/system/app/Superuser.apk`、
   busybox、resetprop、magisk.db、overlay 挂载。
4. **硬件/外设存在性**：传感器 HAL 列表、电池/充电、摄像头、基带/telephony、WiFi/BT MAC、NFC、安全元件。
5. **构建与认证**：`Build.FINGERPRINT` 一致性、签名证书、`ro.build.tags`（test-keys vs release-keys）、
   Play Integrity /（已停用的 SafetyNet）。
6. **调试/通用**：`ro.debuggable`、adb 常驻、`TracerPid`、自附加 ptrace、gdbserver、内核 `dbg` 版本串。

### Play Integrity 官方判定语义【事实，来源 P1/P2/P3】

- `deviceIntegrity.deviceRecognitionVerdict` 默认档：**MEETS_DEVICE_INTEGRITY**
  （Android 13+：需**硬件背书**证明 bootloader 锁定 + 加载的是认证厂商镜像）。
  若出现攻击迹象（含 API hooking）、系统被 compromise（含 root）、或非物理设备（过不了认证的模拟器），
  则该字段**为空**。
- 条件档：**MEETS_VIRTUAL_INTEGRITY**——仅限 **Google Play Games on PC** 的模拟环境。
- 选择性加入档：**MEETS_BASIC_INTEGRITY**（最弱，只需 Google 提供的 root of trust）、
  **MEETS_STRONG_INTEGRITY**（DEVICE + 近一年安全更新，Android 13+）。
- 关键点：Play Integrity 使用**硬件背书的安全信号**，「highly resilient to attacks and circumvention」；
  服务端必须离线验证签名链（Google 根证书），不能在客户端验。
- SafetyNet Attestation 已被 Play Integrity 取代并于 2025-01 全面关闭（二手社区，标注）。

---

## 4. x86 宿主 + NativeBridge 与纯 ARM 模拟的检测面差异（本项目相关）

### 4.1 典型 x86 Android 模拟器【事实/社区，来源 C2】

- 底层 x86/x86_64 内核 + QEMU，ARM App 靠 **Native Bridge** 二进制翻译：Intel Houdini（Android 5–12）
  或 Google NDK Translation（Android 9+，闭源）。可观测特征：`ro.dalvik.vm.native.bridge=libnb.so/libhoudini.so`、
  `/system/lib*/libhoudini.so`、`/proc/self/maps` 含 houdini/ndk_translation、`binfmt_misc` 注册、
  ABI 不匹配（`INSTALL_FAILED_NO_MATCHING_ABIS`）、32/64 位翻译割裂、性能损耗与时序异常。
  同时叠加 goldfish/ranchu 属性与 `/dev/qemu_pipe`。

### 4.2 arm-emu 的定位：x86 宿主上的纯 ARM64 解释执行【事实·项目 + 推断】

- guest 直接执行 ARM64 ISA，**不需要 Native Bridge** → 天然消除 §4.1 的整类特征与 ABI 崩溃；
  ARM64 App 以原生 ISA 运行（仅速度慢），这是相对 x86 模拟器的结构性优势。
- 代价与泄漏面转移为：
  - 指令吞吐/时序与硅片差若干数量级（解释执行），任何基于计时、频率、GPU 的启发式都会异常；
  - 内核虽真实（Debian arm64 6.1），但**设备模型极简**：无 qemu_pipe/goldfish 是「干净」，
    但同时也缺传感器/基带/GPU，缺项本身可被高阶检测视为异常；
  - 设备标识是自定义值：`compatible="armemu,virt"`、`MIDR_EL1=0x410FD080`，需改写成自洽的真实 SoC；
  - 缺少真实 SoC 的 ID 寄存器族（ID_AA64PFR*/ISAR*/MMFR*）语义自洽性（arm-emu 现多为 0 兜底，
    会导致 `/proc/cpuinfo` features 与「Cortex-A72」不符）。
- 结论：本项目的检测面对齐本质是「**伪装成一台真实 ARM SoC 手机**」，而不是「伪装成 goldfish 模拟器」；
  反而要**避免**引入 goldfish/ranchu/qemu 属性。

---

## 5. 可伪造 vs 难以伪造（诚实标注）

| 类别 | 项目 | 可行性 | 说明 |
|---|---|---|---|
| 可伪造（软件） | build.prop 属性、`Build.FINGERPRINT` 文本、ro.debuggable/secure/tags | 高 | resetprop/模块可改；但需与 GMS/Play/服务上报自洽 |
| 可伪造（需设备模型） | `/proc/cpuinfo`、MIDR/ID 寄存器、DTB compatible、`/proc/version`、boot_id | 高 | arm-emu 自研设备模型，完全可控；难点在**内部自洽**（features↔实际指令实现↔SoC） |
| 可伪造 | 移除 su/magisk 路径与挂载、隐藏 maps/socket/端口 | 中–高 | Magisk systemless + DenyList/Zygisk 命名空间；Frida 需重命名/端口随机化等 hygiene |
| 可伪造（部分） | 传感器列表/数值、WiFi/BT MAC、`/proc/net/tcp` | 中 | 需实现 HAL/设备模型；统计特性（噪声、漂移）才是难点 |
| 难伪造 | telephony/IMEI/信号、真实电池曲线、NFC、安全元件 | 低 | 需 rild/基带模型；格式合法≠行为一致 |
| **不可伪造（硬边界）** | Play Integrity MEETS_DEVICE/STRONG、硬件密钥/keybox、TEE/StrongBox 证明 | 极低 | 需 Google 认证的设备密钥与硬件根；纯软件无法产出 |
| **不可伪造** | Widevine L1、硬件 DRM、SafetyNet 时代的硬件背书 | 极低 | 依赖 TEE/芯片 |
| **不可达（物理）** | 指令时序/性能profile、GPU 微架构指纹、ISP/相机噪声、真实传感器噪声、硅片级唯一性 | 不可能 | 解释执行与主机外设决定 |
| 风险反转 | 「批量克隆同一指纹」本身 | — | 大量相同 FINGERPRINT/硬件参数会成为聚类特征，与真机分布不符 |

---

## 6. L5 验收 Checklist（可量化 · 可执行）

> 前置：Phase 0（L4 Android 用户态 + adb 通道 + SELinux enforcing）达成。
> 命令均在 guest 内执行（除注明宿主）。每条给出判据；「目标 App」指一个自建的确定性测试 App。

### A. root / Magisk
| ID | 测试项 | 命令 / 方法 | 通过判据 |
|---|---|---|---|
| L5-R1 | su 提权 | `adb shell su -c id`；App 内触发同调用 | 均含 `uid=0(root)` |
| L5-R2 | Magisk 版本/路径 | `magisk -v`；`magisk --path` | 输出版本号；返回 tmpfs 路径 |
| L5-R3 | systemless | 安装前后对 `/system`、`/vendor`、`/product` 关键文件 sha256 差集 | 差集为空（模块仅经 overlay 生效） |
| L5-R4 | 冷启动持久化 | 连续 3 次 cold boot 后 `su -c id` | 3/3 均 uid=0，且 `getprop sys.boot_completed=1` |
| L5-R5 | SELinux | `getenforce`；`ls -Z` su/magiskd socket | Enforcing；含 `u:r:magisk:s0`；magiskd socket 存在 |
| L5-R6 | 模块机制 | 装测试模块（含 `system.prop` + 一个 `/system` 文件），重启 | 属性可读、文件存在；`disable/remove` 生效 |

### B. Zygisk + Frida
| ID | 测试项 | 命令 / 方法 | 通过判据 |
|---|---|---|---|
| L5-F1 | 架构/版本 | guest `frida-server -v` vs 宿主 `frida --version` | 版本一致，二进制为 android-arm64 |
| L5-F2 | 常驻/权限 | `pidof frida-server`；`cat /proc/<pid>/status`；`grep 69A2 /proc/net/tcp` | 进程存在、Uid=0、27042(0x69A2) 处于 LISTEN |
| L5-F3 | 连接 | `adb forward tcp:27042 tcp:27042`；宿主 `frida-ps -U` | 列出 ≥5 个 guest 进程（含目标 App） |
| L5-F4 | spawn/attach | `frida -U -f <pkg> -l t.js`；attach 到运行中进程 | 均成功建立会话 |
| L5-F5 | hook 正确性 | hook 确定性函数（自写 so 的 `add()` 或 `strlen`） | 返回被改写；原函数可回调；JS 消息往返 |
| L5-F6 | ARM64 代码引擎 | `Stalker.follow` 采样目标线程 | 指令 trace 条数 >0，无 SIGILL |
| L5-F7 | 真机一致性 | 同一 App/方法，arm-emu vs 参考真机各 N=20 次 | 返回 JSON 失配数 = 0 |
| L5-F8 | 免 root 备用 | 重打包内嵌 `frida-gadget` 的测试 APK 加载脚本 | 脚本被执行（gadget 模式可用） |

### C. 指纹 / 反检测对齐
| ID | 测试项 | 命令 / 方法 | 通过判据 |
|---|---|---|---|
| L5-D1 | 模拟器属性 | `getprop \| grep -Ei 'qemu\|goldfish\|ranchu\|genymotion'` | 输出为空或非模拟器值（如 `ro.hardware=qcom`） |
| L5-D2 | cpuinfo | `grep -Ei 'implementer\|part\|features\|architecture' /proc/cpuinfo`；`grep -i qemu` | 与所选 SoC 自洽；无 qemu；armv8 |
| L5-D3 | DTB | `strings /sys/firmware/devicetree/base/compatible` | 不含 `armemu/qemu/goldfish/virt`；CPU compatible 与 cpuinfo 自洽 |
| L5-D4 | root 痕迹 | 自建通用扫描器（su 常见路径、Superuser.apk、magisk 关键字） | 目标进程视图内命中数 = 0 |
| L5-D5 | maps 隐蔽 | 读目标 App `/proc/self/maps` | 不含 `magisk\|frida\|gum-js-loop`（DenyList/隐藏启用时） |
| L5-D6 | 挂载隐蔽 | 目标 App `/proc/self/mountinfo` | 无 magisk 挂载源/路径 |
| L5-D7 | Build 指纹 | `getprop ro.build.{tags,type,debuggable,secure,fingerprint}` | tags=release-keys、type=user、debuggable=0、secure=1；FINGERPRINT 与所选机型一致 |
| L5-D8 | 调试特征 | 非调试态 `/proc/self/status` 的 TracerPid；尝试自附加 ptrace；`netstat` 查 gdbserver | TracerPid=0；自附加受限；无 gdbserver |
| L5-D9 | 传感器 | SensorManager 枚举 + 注入事件 | ≥5 类（加速度/陀螺/磁力/接近/光线），读数随注入变化且量程合理 |
| L5-D10 | 网络标识 | `cat /sys/class/net/wlan0/address`；BT 地址 | 合法 OUI+本地管理位、跨重启稳定、彼此不同 |
| L5-D11 | 电话 | `getprop gsm.*`；`TelephonyManager.getDeviceId/getPhoneCount` | 非空、格式合法（若实现 rild） |
| L5-D12 | Play Integrity | 服务端解密验签 token，读 `deviceRecognitionVerdict` | 记录真值；目标至少 BASIC（App licensed）；DEVICE/STRONG 明确不承诺（§5 硬边界） |
| L5-D13 | 性能下界 | 冷启动到 launcher、hook 往返延迟 | 达到按实测设定的下限；不追求与真机等速 |
| L5-D14 | 回归 | 上述检测脚本纳入 CI，一键执行并留痕 | 每轮改动有通过/失败记录 |

---

## 7. 实现路线（分阶段，最小 setuid root → 类 Magisk → Zygisk/frida-server）

### Phase 0 · 前置（L4）
- 交付：真实 Android arm64 用户态在自研机器上启动到 launcher；可用 adb（虚拟网络/串口）装 APK；
  SELinux **enforcing**；确定分区布局（system/rootfs、data、vendor）与 **boot 镜像形式**
  （建议 Android boot image v3/v4 + ramdisk，采用 Boot Method C / Type IV）。
- 退出判据：`adb install` 成功、launcher 出现、`getenforce=Enforcing`、`sys.boot_completed=1`。
- 说明：arm-emu 已有真实内核与 EL0 用户态，本阶段主要是 Android 用户态移植 + 设备模型扩展。

### Phase 1 · 最小 setuid root（可 hook 的最低门槛）
- 内容：guest 内提供真正 uid=0 能力——`/system/bin/su`（setuid root + 简单授权），或 userdebug 镜像下
  `adbd` 可 root；SELinux 策略放行；能 remount rw。
- 退出判据：L5-R1/R4 通过；`frida-server` 能以前述方式常驻并注入目标 App（L5-F3/F4 冒烟）。
- 代价：痕迹明显（su 路径、build type 非 user），仅作过渡。

### Phase 2 · 类 Magisk（systemless 完整能力）
- 内容：用 MagiskBoot 修补我们的 Android boot 镜像（`magiskinit` 取代 init / 注入 init.rc /
  注入 `magiskd`/`magisk` socket / SELinux 规则 / `overlay.d` / resetprop / 模块 magic mount）。
  无 bootloader 场景即「替换模拟器加载的内核+ramdisk」（等价 fastboot flash）；开发期可先用
  官方 `./build.py emulator` 运行时注入做快速验证。
- 退出判据：L5-R1～R6 全绿；systemless 完整性成立（L5-R3）；冷启动 3/3 持久。
- 难点：2SI 分段与 SwitchRoot 拦截、super/动态分区、FBE 解密时序、enforcing 下 magisk 域/socket 策略。

### Phase 3 · Zygisk + frida-server
- 内容：启用 Zygisk；部署 android-arm64 `frida-server`（版本对齐宿主客户端）并以 root 常驻；
  经 TCP（adb forward / 虚拟网）连接；建立 DenyList 对目标 App 的命名空间隔离。
- 退出判据：L5-F1～F8 全绿；hook 数据与真机一致（L5-F7）；目标进程视图内无 magisk/frida 痕迹（L5-D5/D6）。

### Phase 4 · 检测面对齐与加固
- 内容：改写 CPU/设备标识（MIDR_EL1、ID_* 自洽、DTB compatible、`/proc/cpuinfo`）；
  实现传感器 HAL、电池、网络 MAC、（可选）rild/虚拟基带；Build/属性指纹固化；
  将 §6-C 组纳入回归，逐条消除通用检测命中。
- 退出判据：L5-D1～D14 达标；形成「改动—回归—留痕」闭环。
- 明确不做：针对具体平台风控/反作弊的绕过；不承诺 DEVICE/STRONG 完整性。

---

## 8. 检测点对齐清单（现状推断 → 目标值 → 手段 → 难度）

> 「现状」为基于 arm-emu 代码的推断；「目标值」为所选择的参考真机类型（建议锁定一款已停产/在售
> 具体机型，全量对齐其公开参数）。

| # | 检测点 | 模拟环境现状（推断） | 目标值 | 手段 | 难度 |
|---|---|---|---|---|---|
| 1 | `ro.kernel.qemu`/`ro.hardware`/goldfish/ranchu/`init.svc.qemud`/`qemu.hw.mainkeys` | 未实现 qemu-props，属性面为「干净」 | 非模拟器值（如 `ro.hardware=qcom`） | 不实现 qemu-props；build.prop/模块写真实值 | 低 |
| 2 | `/proc/cpuinfo`（Implementer/Part/Features） | MIDR_EL1=0x410FD080（A72），但 ID_PFR/ISAR 多为 0 兜底，features 不自洽 | 与所选 SoC 完全一致且自洽 | 改 MIDR 默认值 + 补齐 ID_AA64PFR*/ISAR*/MMFR* 寄存器语义 + DTB cpu compatible 同步；补对应指令实现 | 中 |
| 3 | DTB `compatible="armemu,virt"` | 明显自定义泄漏 | 真实 SoC 串（如 `qcom,sm8550`），无 armemu/qemu/virt | 改 `mkdtb.py` 根 compatible；保留外设节点 | 低（需内核驱动兼容核对） |
| 4 | `/dev/qemu_pipe`、`/dev/goldfish_sync`、`/dev/socket/qemud` | 无 | 默认不存在（优势）；按需再议 | 不实现；若目标 App 强依赖 goldfish 再评估 | 低（保持无）/中（伪造） |
| 5 | `/proc/mounts|mountinfo` 中 magisk 挂载 | 装 Magisk 后全局存在 | 目标进程视图内不可见 | DenyList/Zygisk mount namespace 回滚 | 中 |
| 6 | su/magisk 文件路径 | 装后存在（systemless 已较隐蔽） | 通用扫描器 0 命中 | Magisk 原生隐蔽 + 路径重命名 + DenyList | 中 |
| 7 | `/proc/self/maps` 中 gum/frida/agent | 注入时存在 | 目标进程内不可见 | 重命名 so/线程、端口随机化等 hygiene；对抗持续 | 高 |
| 8 | `Build.FINGERPRINT`/tags/debuggable/type | 取决于 Android 镜像 | 与所选机型一致；release-keys/user/0/1 | user 镜像 + 模块改 prop + pif 类指纹；需与 GMS 上报自洽 | 低（改值）→高（一致性） |
| 9 | Play Integrity | 无 GMS/无硬件密钥 | 记录真值；目标 BASIC（licensed App） | 纯软件最多 BASIC；DEVICE/STRONG 需认证密钥/keybox | 极高（硬边界） |
| 10 | SafetyNet | 已由 Play Integrity 取代（2025-01 停用） | 不作为目标 | — | — |
| 11 | 传感器（列表/数值/噪声） | 无 HAL | ≥5 类，数值可注入、统计特性合理 | sensor HAL + 设备模型事件注入 | 高 |
| 12 | 基带/telephony（gsm.*、IMEI、信号） | 无 | 非空且格式/状态合理 | rild + 虚拟基带 + prop | 高 |
| 13 | WiFi/BT MAC | 取决于虚拟网卡 | 合法 OUI+本地管理位、稳定、互异 | 虚拟 NIC 固定 MAC | 中 |
| 14 | 调试特征（ro.debuggable、TracerPid、自附加 ptrace） | eng/userdebug 常见 | user 化 + TracerPid=0 + 自附加受限 | 内核/init 配置 + 隐藏 adb | 低–中 |
| 15 | 性能/时序（吞吐、变频、RTC 步进） | 解释执行，远慢于真机，无变频 | 不触发明显异常阈值（不追求等速） | 预算/计时源语义对齐；必要时降频启发式阈值 | 极高（不可达） |
| 16 | 图形/GPU 指纹 | 未实现图形 | 与目标机型 GPU 一致 | 宿主 GPU 直通 + 真实驱动 + 拦截层伪装 | 高 |
| 17 | 相机/ISP、安全元件、Widevine L1 | 无 | 与真机一致 | 纯软件不可得 | 不可能（硬边界） |

---

## 9. 风险与诚实边界

1. **硬件背书认证是硬边界**：Play Integrity 的 `MEETS_DEVICE_INTEGRITY`（Android 13+）要求硬件背书的
   bootloader 锁定与认证镜像证明；本项目既无 TEE/StrongBox，也无 Google 设备密钥，**纯软件无法产出**。
   因此 L5 不承诺 DEVICE/STRONG，只承诺「可观测指纹对齐 + 工具链可用 + 通用检测命中收敛」。
2. **无 bootloader 是双刃剑**：它让 Magisk 安装变简单（替换镜像即可），但也意味着**没有真实的
   AVB/dm-verity 锁定信号**——这正是 DEVICE integrity 失败的物理原因，不是工程能弥补的。
3. **不可达项**：指令时序/性能 profile、GPU 微架构、ISP/相机噪声、真实传感器噪声、硅片级唯一性。
   任何声称「纯软件做到真机一致」的说法都不可信。
4. **逆向检测是动态对抗**：官方已声明 Magisk 不再做 root hiding，深层隐藏依赖社区模块（灰色地带）。
   本项目只做保真度测量，不针对具体 App 的反作弊做绕过；第三方隐藏模块（Shamiko/PlayIntegrityFix/
   TrickyStore 等）仅作为生态事实提及，不构成实施建议。
5. **「过检测」的误读风险**：把目标定为「让某个检测返回 false」会滑向规避具体风控。正确的工程目标是
   「在预先定义的可观测维度上与参考真机分布一致」，并用可复现实验证明。
6. **指纹一致性比单点值更重要**：单独改 `Build.FINGERPRINT` 无用；cpuinfo↔ID 寄存器↔指令实现↔
   内核版本↔GMS 上报必须相互自洽，否则交叉验证立即暴露。批量克隆同一指纹还会形成聚类特征。
7. **L4 未完成前，L5 项不可执行**：本报告的 checklist 是验收规范，不是当下可跑的测试。

---

## 10. 来源清单（访问日期均为 2026-12-13）

**官方 / 一手**
- [M1] Magisk Internal Details（`docs/details.md`），https://github.com/topjohnwu/Magisk — 启动链、路径、resetprop、SELinux。
- [M2] Magisk Installation，https://topjohnwu.github.io/Magisk/install.html — boot/init_boot/vendor_boot/recovery 修补、BL 解锁前提。
- [M3] Magisk FAQ，https://topjohnwu.github.io/Magisk/faq.html — Safe Mode、root hiding 声明、模拟器用法（`build.py emulator`、AVD ramdisk 补丁）。
- [M4] Magisk Developer Guides，https://topjohnwu.github.io/Magisk/guides.html — 模块结构、boot scripts、overlay.d。
- [M5] Magisk Android Booting Shenanigans，https://topjohnwu.github.io/Magisk/boot.html — boot method A/B/C、Type I–IV、2SI/init_boot。
- [F1] Frida Welcome，https://frida.re/docs/ — QuickJS、语言绑定、用例。
- [F2] Frida Android，https://frida.re/docs/android/ — frida-server 部署、USB/TCP、`frida-ps -U`。
- [F3] Frida Modes of Operation，https://frida.re/docs/modes/ — Injected/Embedded/Preloaded、27042。
- [F4] Frida Hacking，https://frida.re/docs/hacking/ — 架构、injector（`src/linux/frida-helper-backend.vala`）。
- [F5] Frida release 17.31.1（GitHub API，published 2026-12-08），https://api.github.com/repos/frida/frida/releases/latest 。
- [P1] Play Integrity Overview，https://developer.android.com/google/play/integrity/overview — 硬件背书信号、分层信任。
- [P2] Integrity Verdicts，https://developer.android.com/google/play/integrity/verdicts — `deviceRecognitionVerdict` 取值与语义。
- [P3] Play Games on PC integrity，https://developer.android.google.cn/games/playgames/integrity — `MEETS_VIRTUAL_INTEGRITY` 仅限 PC。

**社区 / 二手（仅作线索，已与官方交叉）**
- [C1] Android 反模拟器检测属性表（FindEmulator 属性集），CSDN，2026 前后。
- [C2] Android x86 ARM 兼容库（Houdini / NDK Translation）机理与检测面，多篇技术博客。
- [C3] PlayIntegrityFix / Shamiko / DenyList 实践资料（第三方模块生态事实）。

**项目实测**
- [PJ] arm-emu README.md、docs/MILESTONES.md、docs/HANDOFF.md、core/arm64.c、core/machine.h、tools/mkdtb.py（MIDR_EL1=0x410FD080、`compatible="armemu,virt"`、QEMU virt 地址映射）。
