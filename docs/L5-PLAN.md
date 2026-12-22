# arm-emu L5 落地计划：root + Frida + 反检测对齐

> 日期：2026-12-22（只读分析，未编译、未运行模拟器、未改任何源码）。
> 基线：git HEAD=`38a441d`（波42），工作树口径见 `docs/HANDOFF.md` §32 与 `docs/android/L4B-STATUS.md` §42。
> 输入：`docs/research/root-frida.md`、`docs/GAP-MATRIX.md`、`docs/android/L4B-STATUS.md`、`docs/HANDOFF.md`、
> `docs/PLAN-NEXT.md` §5/§6、`docs/design/devices.md`、`docs/research/android-boot.md` §4/§6/§7。
> 标注：**【事实】**＝本地代码/日志/官方文档一手；**【推断】**＝本文综合与分析；**【未核验】**＝需实现期实测确认。
> 性质：**环境保真度（fidelity）工程**，不针对任何具体平台风控做规避（root-frida §9-4/5）。

---

## 0. 口径校正（先读这段，避免引用过期状态）

- **【事实】** `GAP-MATRIX.md`（2026-12-14）中 D6「Android 用户态未开工」「D7 root/Frida 未开工」的排序仍成立，
  但 L4b 的实际进度已远超其快照：波11–42 已完成 boot 协议工具链、真实 ACK 内核启动、virtio-blk `/system` 挂载、
  SELinux enforcing=1、zygote 启动并越过早期失败点。**L5 相关结论以 `L4B-STATUS.md` + `HANDOFF.md` 波22–42 为准**。
- **【事实】** 当前精确位置：zygote（pid 196）在 guest kernel `[202.528]s` 仍存活并处于 `preloadClasses()`，
  未见 `Preload done.`；`system_server/PackageManager` 从未获得启动机会（波38 已闭环证明旧死因是 zygote 自身 fatal，
  不是 system_server 级联）（L4B §42.1）。
- **【推断】** 因此 L5 的第一瓶颈不是 root/Frida 本身，而是 **preload 吞吐 + system_server 启动链的结构缺口**；
  root/Frida 的代码工作量小于「让 Android 真正跑起来」。本计划按此排序。

---

## 1. 当前基线（L5 的地基）【事实，除注明外】

| 能力 | 状态 | 证据 |
|---|---|---|
| 真实内核 | ACK `android14-6.1`（`6.1.23-android14-4-00257`）串口启动至深层；内嵌 config 含 `BINDER_IPC/BINDERFS/ASHMEM=y` | L4B §0/§1 |
| boot 协议 | boot v4 / vendor_boot v4 / init_boot v4 / bootconfig 打包-解包双向自检 PASS；`armemu androidboot` 可装载 | L4B §2；PLAN-NEXT L4b-1 |
| 用户态 | init 第一/二阶段 + `servicemanager` 持续运行；`zygote64` 启动 | L4B §19/§27/§30 |
| SELinux | **enforcing=1 enabled=1**（波22 首次进入并保持） | L4B §19.1 |
| 设备模型 | virtio-net 槽0 + virtio-blk 槽1（vda=GSI system.img 已挂载、vdb=自建 vendor.img）；**波44 增 virtio-blk 槽4（vdc=userdata，懒创建）**；DRAM 1GiB；fb 寄存器窗 + 扫描区端到端 PASS；SP804 已迁 `0x0A00_4000` | devices §0.1/§2.6/§2.7；L4B §14/波35/§44 |
| 网络 | 宿主用户态 NIC/NAT 后端 + UDP 隧道 + TCP 中继，Debian 真核实测 UDP 25B / TCP 132B HTTP 往返；**入站 TCP 中继已实现但默认关（`listen_port=0`）** | devices §2.6 |
| adb | **未在 Android guest 打通**（无 adbd 运行实例；`adb connect` 未验证） | devices §2.6 未实现/边界；L4B 全文无 adbd 记录 |
| root / Frida | 完全未开工；信号链（sigframe/sigreturn + fpsimd 恢复）已通，可作 ptrace 前置 | GAP-MATRIX D7；PLAN-NEXT §6.6；HANDOFF 波4b（⑩） |
| 结构缺口 | userdata 分区（**波44 已离线制备 blk3+vdc+fstab+ext4 镜像，待低负载窗口引导验证**）、`/dev/block` SELinux 标签、linkerconfig `SANITIZER_DEFAULT_VENDOR`、HWC/Gralloc/Vulkan HAL、VINTF `/vendor/manifest.xml`、APEX updatable、AArch32 EL0 | L4B §27.7/§30/§32.5/§44 |

---

## 2. 到达 L5 的依赖链（逐项：已具备 / 缺口 / 工作量级）

### 2.1 链条总图

```
[zygote 存活 202.5s · preloadClasses 中]          ← 当前位置
   └─> ① preload 完成（吞吐 ~15–16e9 cycles 或提速）
        └─> ② system_server / PackageManager 启动
             ├─> ③ APK 可装：installd + /data 落盘 + dexopt + adb install 通道
             │      └─> ⑤ Frida 可注入：root + ptrace/SELinux + frida-server + TCP
             │             └─> ⑥ 数据同真机：hook 结果 vs 真机 + 指纹自洽
             └─> ④ 服务稳定：keystore2/audioserver/netd 不再崩溃风暴（否则 system_server 周边反复重启）
```

### 2.2 前置项清单

> 工作量级为【推断】，按「人日」或「迭代」给出；「阻塞谁」指不解除则后续无法验收。

| # | 前置项 | 现状判定 | 所需工作量级 | 阻塞谁 | 来源 |
|---|---|---|---|---|---|
| P1 | preloadClasses 完成（当前 11e9 cycles 到 202s，需 ~15–16e9） | **缺口**（纯吞吐/预算问题，非缺陷） | 小-中：提高 `--max` 或继续波36 式提速 | 全部下游 | L4B §42.6 |
| P2 | `system_server` fork 与启动 | **缺口**（zygote 未走到 fork） | 中：取证系统服务死亡链 | ③⑤⑥ | L4B §38.1 |
| P3 | userdata 分区（blk3 + DT 节点 + fstab + ext4 镜像），替代 tmpfs `/data` | **已离线制备（波44）**：C 层 blk3（槽4/vdc，懒创建）+ `--disk3` + DTB 节点 + ramdisk fstab + 3GiB 稀疏 ext4（sha256 可重放）+ file_contexts/rc 均已就绪并通过离线校验；**待低负载窗口引导验证** | 小（剩引导验证：确认 vdc 命名/`/data` 真挂载/vold 可读） | ③（APK 落盘）、vold/FBE 真实语义 | L4B §27.7/§44 |
| P4 | keystore2 / audioserver / netd 稳定（当前 SIGSEGV 风暴 ~2.9s/次、exit(1)） | **缺口** | 中-大：逐服务归因（部分为 ISA 长尾） | ②④ | L4B §33/§34 |
| P5 | adb over TCP：guest adbd 起来 + `service.adb.tcp.port=5555` + 宿主入站中继 `listen_port` | **部分具备**（传输层已实测，adb 未接） | 小-中 | ③⑤（`frida-ps -U`） | devices §2.6；PLAN-NEXT L4A-04 |
| P6 | HWC/Gralloc/Vulkan HAL + SwiftShader（出画） | **缺口**（现停 SF 走 headless 旁路） | 大（graphics-perf §10 列为最大不确定项） | 「目标 App 有界面」场景、指纹项 GPU 面 | L4B §32；devices §4.4 |
| P7 | VINTF `/vendor/manifest.xml` + linkerconfig 变量补全 | **缺口**（非致命告警） | 小 | 一致性/自洽 | L4B §27.7 |
| P8 | root 能力（Phase1 su / Phase2 类 Magisk） | **缺口** | 小（Phase1）/ 中（Phase2） | ⑤ | 见 §3 |
| P9 | ptrace 权限 + SELinux 域放行（root 域 → app 域） | **缺口**（信号链已通，策略未做） | 小-中：vendor CIL 增规则（已有烧制通道） | ⑤ | root-frida §2.2；L4B §27.3 |
| P10 | frida-server android-arm64 获取 | **缺口**（受网络限制） | 小（若下载可达） | ⑤ | 见 §4.1 |
| P11 | 指纹面：MIDR_EL1/ID_* 自洽、DTB compatible、cpuinfo features、Build 指纹、传感器 HAL、WiFi/BT MAC | **缺口** | 中-大：内核标识 + 用户态 HAL 两线并行 | ⑥（L5-D 组） | root-frida §8；GAP-MATRIX D7 |
| P12 | 真机对照基准（树莓派 4/5 或旧 Pixel） | **缺口**（外部采购/借用） | 中（周期不可控） | ⑥（N=20 失配判据） | PLAN-NEXT L5-05 |

### 2.3 关键判断

- **【推断】** P1+P2 是唯一的「硬前置」：在 system_server/PackageManager 出现之前，root 与 Frida 即使装好也没有
  有意义的宿主进程可 hook（只能 hook zygote/servicemanager），L5 验收项 B/C 组大面积不可执行。
- **【推断】** P5（adb over TCP）看似落后，实则大部分已具备，最可能先打通；建议与 P1 并行推进，用于提前获得
  guest 内文件推送/命令执行通道（当前只有串口 + logcat console）。
- **【推断】** P6 不应卡住 L5 主线：headless + 停 SF 已能让 zygote 常驻，APK「安装+启动」在无渲染目标 App 上
  可先验收；图形栈列为 P2 优先级（GAP-MATRIX D8 同判）。

---

## 3. root 方案对比与推荐

### 3.1 三方案对比

> 前提事实：本项目**没有 bootloader、没有 AVB/vbmeta、没有 AVB RED 状态**；所谓「刷机」= 替换模拟器加载的
> boot/vendor_boot/init_boot 镜像（root-frida §1.3）。这既降低了 Magisk 安装门槛，也意味着**不存在真实
> bootloader 锁定信号**——这是 Play Integrity DEVICE integrity 失败的物理原因，与 root 方案无关（root-frida §9-2）。

| 维度 | A. Magisk（boot image 补丁 + Zygisk） | B. 直接 setuid su（+ adbd root 尝试） | C. 内核内置放行（重编 ACK/改 config） |
|---|---|---|---|
| 可行性 | **高**：无 BL/AVB 反而是最简路径；官方对模拟器有 `build.py emulator` 与 AVD ramdisk 补丁通道 | **高**：一个 setuid 二进制 + SELinux 规则即可 | **低-中**：现用 `kernel-ranchu` 为预编译产物，改 config 需交叉重编内核（本环境无 gcc，clang18 交叉 + 拉取 ACK 源受网络限制）【未核验】 |
| 集成点 | 我们的 boot.img/vendor_boot.img/init_boot.img 全部由 `tools/android/make_android_boot.sh` 生成、ramdisk 布局自主可控（推荐 Boot Method C / Type IV）；`magiskinit` 取代 init、注入 rc/SELinux 规则、overlay.d 均有明确落点 | vendor 镜像经 `make_vendor_img.py --file/--symlink` 注入 `/vendor/bin/su` 或 `/system/bin/su`；SELinux 经 vendor CIL 放行（已有烧制通道） | 需重建 Image 并重走 boot 协议工具链；与「已验证内核二进制」基线脱节 |
| 获得 su/授权/模块/Zygisk/DenyList | **完整**（四件套 + resetprop） | 只有 su；无模块/DenyList，隐藏靠手工重命名 | 只有 root；无 su 语义 |
| 痕迹（对检测面） | systemless，落在 tmpfs/`/data/adb`，配 DenyList 可回滚目标进程视图（L5-D5/D6） | 痕迹明显（su 路径、可能的 ro.debuggable=1） | 中等（config/版本串可能异常） |
| 风险 | 2SI 分段与 SwitchRoot 拦截、secilc 策略编译、enforcing 下 magisk 域/socket 策略、模块 magic mount 与 mount namespace | 授权与 SELinux 规则错即 fail-closed；仅为过渡 | 内核构建链路长、破坏既有 boot 回归基线（Debian serial sha256 基线） |
| 可回退性 | **好**：保留未补丁镜像，重打包/换回即恢复；开发期可先用官方 `build.py emulator` 临时注入做快速验证 | **极好**：删文件/换 vendor.img 即可 | **差**：重编内核后才暴露问题，回退需换回原 Image |
| 工作量级【推断】 | 中（PLAN-NEXT M12 估 2–4 周） | 小（1–2 人日起可做 bring-up 版） | 大（跨波次） |

### 3.2 推荐路线（分阶段）

**推荐：B 先行验证链路 → A 作为持久化目标；C 不做。**

理由（【推断】）：L5 的验收核心是「Frida 能注入且数据同真机」+「目标进程视图干净」。su 能在 1–2 天内
证明 ptrace/SELinux/连接链是否成立，且不污染最终形态；Magisk 是获得 Zygisk/DenyList（L5-D5/D6 唯一现实手段）
的唯一路线，而我们的 boot 镜像全自主生成，补丁成本低于常规真机。两者共用同一套 SELinux 放行与 frida-server 部署。

- **Phase 1（过渡，目标：可 hook 的最低门槛）**
  1. 经 `make_vendor_img.py --file` 注入静态 su（或复用 toybox/toybox 风格自研最小 su，避免引入外部二进制）；
     `chmod 6755`；vendor CIL 增 `su` 域与 `shell→su`、`su→app_domain` 的最小 allow。
  2. 尝试 adbd root：实测 `ro.debuggable`/`service.adb.root` 在 GSI(user) + 自建 vendor 下能否生效；不生效则统一走 `su -c`。
  3. 退出判据：L5-R1/R4 通过；`su -c id` 得 `uid=0(root)`；frida-server 能以 root 常驻并完成一次 spawn/attach 冒烟。
  4. 明确标注：本阶段痕迹明显，仅作过渡，不计入 L5-D 组达标。
- **Phase 2（持久化，目标：systemless 完整能力）**
  1. 获取 Magisk APK（GitHub 发布物；网络限制见 §4.1，同类风险）。
  2. 用 `magiskboot` 修补我们的 boot 镜像：`magiskinit` 取代 init、注入 magisk 服务/`overlay.d`/resetprop；
     保持 SELinux **enforcing**（Zygisk/DenyList 语义依赖 enforcing，root-frida §1.3）。
  3. 冷启动持久化验收：连续 3 次冷启动 `su -c id` 均 uid=0 且 `sys.boot_completed=1`。
  4. 退出判据：L5-R1～R6 全绿（含 L5-R3 systemless 完整性：补丁前后 `/system`、`/vendor`、`/product` 关键文件 sha256 差集为空）。
- **回退预案**：保留原始 boot/vendor_boot/init_boot 三件套哈希；Phase 2 失败后直接回滚镜像，Debian/Android 回归基线不变（波38–42 均验证过换镜像不影响 `make check/boottest/android_check/stress`）。

---

## 4. Frida 落地步骤

### 4.1 获取途径（注意网络限制）

- **【事实】** 官方发布物命名 `<组件>-<版本>-android-arm64.xz`，长期包含 android-arm64；调研日（2026-12-13）最新正式版为
  **Frida 17.31.1**（2026-12-08 发布）（root-frida §2.3/F5）。
- **【事实】** 本环境网络：`dl.google.com` 与 Google 国内镜像**可达**；`raw.githubusercontent.com`/`api.github.com`
  **间歇可达且触发匿名限速**；android.googlesource.com gitiles **超时**（L4B §1）。
- **【推断】** frida-server 只能来自 GitHub releases（或第三方镜像/委托有网宿主下载后传入容器）；本地构建不可行
  （无 Android NDK/工具链，源码克隆同样受限）。**这是 L5 最大的外部依赖风险，下载成功与否当前为【未核验】**。
- **【事实】** 宿主的 frida CLI（frida-tools）与 guest 的 frida-server 版本必须对齐（L5-F1）。

### 4.2 部署位置

- 首选取 `/data/local/tmp/`（FBE 下可执行、无需改 system 分区）；对抗加固时重命名并移入 `/dev` 类 tmpfs（root-frida §2.4）。
- 权限 `0755`，属主 root；以 root 启动（Phase1 经 `su -c`，Phase2 经 magisk 域）。
- **【推断】** 在 `/data` 目前为 tmpfs 借用的现状下，重启即失效——这正是 Phase2 做持久化的理由之一；过渡期可接受。

### 4.3 注入通道（ptrace 权限 / SELinux）

- **【事实】** 注入后端基于 ptrace（挂起→分配内存→载入 agent `.so`→恢复），需 root，且受 SELinux 域转换限制
  （root-frida §2.2）。
- **【事实】** 项目已具备信号链（sigframe/sigreturn、fpsimd 恢复），且 ART 关停期 `crash_dump` 曾**被 SELinux 拒绝
  ptrace**（L4B §33），说明 ptrace 通路存在但策略严格——这正是要复用的取证入口。
- **【推断】** 落地动作：frida-server 放入 su/magisk 域，vendor CIL 增加 `allow <域> app_domain:process { ptrace ... }`
  与 `process: sigchld` 等最小规则；保持 enforcing，不用 permissive 冒充达标（permissive 会让 Zygisk/DenyList 语义失真）。
- **【未核验】** 内核侧 ptrace 语义深度（`PTRACE_ATTACH/GETREGSET/SETREGS`、Yama `ptrace_scope` 等效约束）在本项目的
  行为未逐项实测；波42 之前的 Android 长跑未覆盖 root+ptrace 组合。

### 4.4 与 host 的连接

- **【事实】** 两种等价通道：USB（adb forward tcp:27042）与 TCP（`frida-ps -H <host>:27042`）（root-frida §2.2）。
  本项目无物理 USB，等价于「虚拟网络 + adb over TCP + forward」。
- **【推断】** 推荐路径：先打通 §2.2-P5 的 adb over TCP（virtio-net 入站中继 `listen_port` + guest adbd 监听 5555），
  再 `adb forward tcp:27042 tcp:27042` + `frida-ps -U`。备选：直接 `frida-ps -H 10.0.2.15:27042`（需中继支持任意入站端口）。
- **【推断】** 若 P5 短期不通，可先用串口 shell 启动 frida-server + 宿主 `adb forward` 的降级路径（串口推文件），
  但 `frida-ps -U` 的 KPI 必须走 TCP 才算达标。

### 4.5 验证方法（KPI 摘要，详见 §6）

`frida-server -v` ↔ 宿主 `frida --version` 一致 → `pidof`/Uid=0/27042 LISTEN → `frida-ps -U` 列出含目标 App 的
≥5 个进程 → `-f` spawn 与 attach → hook 确定性函数返回改写值且可回调 → `Stalker.follow` trace>0 无 SIGILL →
同 App/方法 arm-emu vs 真机 N=20 失配=0 → 免 root 备用（内嵌 frida-gadget 的重打包测试 APK 执行脚本）。

---

## 5. 检测面对齐清单（分阶段：先一致性，再对抗性）

> 全表以 root-frida §5/§8 为底，按「可达性」重组为四组。每项标注：可伪造手段 / 难度 / 是否结构性不可达。

### 5.1 第一组 · 一致性（软件可改，必须先做，是 L5 的「底」）

| 检测点 | 手段 | 难度 | 备注 |
|---|---|---|---|
| 模拟器属性（qemu/goldfish/ranchu/qemud） | 不实现 qemu-props；build.prop/vendor build.prop 写实心值 | 低 | 现状反而「干净」，目标是**别引入**而非伪造（root-frida §8-1/4） |
| `/proc/cpuinfo`、MIDR_EL1、ID_* 寄存器、DTB compatible | 改 `MIDR_EL1` 默认值 + 补齐 ID_AA64PFR*/ISAR*/MMFR* 语义 + `mkdtb.py` compatible 同步 | 中 | 难点在内部自洽：features↔指令实现↔SoC 型号；当前 ID 多为 0 兜底，与「Cortex-A72」不符（root-frida §8-2/3） |
| Build 指纹/tags/debuggable/type | user 化镜像 + 模块/prop + 指纹文本 | 低（改值）→ 高（与 GMS 上报自洽） | 单点值无用，必须成体系（root-frida §9-6） |
| root 痕迹（su/magisk 路径、挂载） | Magisk systemless + DenyList/Zygisk 命名空间 + 路径重命名 | 中 | L5-D4/D5/D6 的直接对象 |
| 调试特征（TracerPid、自附加 ptrace、gdbserver） | user 化 + TracerPid=0 + 自附加受限 | 低-中 | 与 §4.3 的 ptrace 放行并行设计，避免互相打脸 |

### 5.2 第二组 · 部分可伪造（需设备模型/HAL，统计特性才是难点）

| 检测点 | 手段 | 难度 |
|---|---|---|
| 传感器列表/数值 | sensor HAL + 设备模型事件注入 | 高（列表易、噪声/漂移难） |
| WiFi/BT MAC | 虚拟 NIC 固定 MAC（合法 OUI + 本地管理位、稳定、互异） | 中 |
| telephony（gsm.*、IMEI、信号） | rild + 虚拟基带 + prop | 高（格式合法≠行为一致） |
| `/proc/net/tcp`、maps 中 gum/frida/agent、端口连通性 | frida-server 重命名、端口随机化、线程改名等 hygiene | 高（持续对抗） |
| 图形/GPU 指纹 | 宿主 GPU 直通 + 真实驱动 + 拦截层伪装 | 高（本项目现为空白） |

### 5.3 第三组 · 结构性不可达 / 硬边界（明确不承诺，L5 只记真值）

| 项 | 性质 |
|---|---|
| Play Integrity `MEETS_DEVICE_INTEGRITY` / `MEETS_STRONG_INTEGRITY` | **硬边界**：需硬件背书的 bootloader 锁定 + Google 认证密钥；本项目无 TEE/StrongBox/密钥，纯软件不可产出（root-frida §5/§9-1）。目标至多 BASIC（licensed App） |
| Widevine L1、硬件 DRM、SafetyNet 时代硬件背书 | 依赖 TEE/芯片，不可达 |
| 指令时序/性能 profile、GPU 微架构、ISP/相机噪声、硅片唯一性 | 解释执行 + 主机外设决定，**不可能**；L5-D13 只设「不触发明显异常」的下界 |

### 5.4 阶段目标

- **阶段一（L5 验收前）**：5.1 全组达标；root 视图干净（L5-D4/D6）；指纹自洽性建立基线。
- **阶段二（对齐后）**：5.2 按目标 App 需求逐项补齐；建立「改动—回归—留痕」闭环（L5-D14）。
- **全程**：5.3 仅在验收报告里**记录真值**，不作为达标项；不引入第三方灰色隐藏模块作为实施建议（root-frida §9-4）。

---

## 6. 验收 KPI（可执行命令与判据）

> 执行前提：命令在 guest 内执行（注明宿主者除外）；所有命令留痕到 `build/l5-*.log`。
> **前置门槛（任一不满足则后续不执行）**：
> `adb shell getprop sys.boot_completed` = `1`；`adb shell pm list packages` 有输出；`adb shell getenforce` = `Enforcing`。

### 6.1 A 组 · root（对应 root-frida §6-A）

| ID | 命令 | 判据 |
|---|---|---|
| L5-R1 | `adb shell su -c id`；目标 App 内触发同调用 | 均含 `uid=0(root)` |
| L5-R2 | `adb shell magisk -v`；`magisk --path`（Phase2） | 版本号 + tmpfs 路径 |
| L5-R3 | 补丁前后对 `/system`、`/vendor`、`/product` 关键文件 sha256 差集 | 差集为空 |
| L5-R4 | 连续 3 次冷启动后 `su -c id` | 3/3 uid=0，且每次 `sys.boot_completed=1` |
| L5-R5 | `getenforce`；`ls -Z` su/magiskd socket | Enforcing；含 `u:r:magisk:s0`（Phase2）/ su 域（Phase1）；socket 存在 |
| L5-R6 | 装测试模块（`system.prop` + 一个 `/system` 文件）重启 | 属性可读、文件存在、`disable/remove` 生效 |

### 6.2 B 组 · APK 安装（本计划新增，用户指定的端到端项）

| ID | 命令 | 判据 |
|---|---|---|
| L5-P1 | 宿主构建/准备一个确定性 hello-world APK（arm64-v8a，无 Native Bridge 依赖） | APK 存在且 `aapt dump badging` 正常 |
| L5-P2 | `adb install -r test.apk` | 返回 `Success`；`pm path <pkg>` 有输出 |
| L5-P3 | `adb shell am start -n <pkg>/<activity>` | `Status: ok`，目标进程出现在 `ps -A` |
| L5-P4 | `adb logcat -b crash` 过滤该包名 + 运行期采样 | 无 FATAL/ANR；进程连续存活 ≥5 分钟（guest 时间） |
| L5-P5 | 重启后 `pm list packages \| grep <pkg>` | 仍存在（若 P3 userdata 分区未做，则标注「tmpfs /data 下不保证」，不得判失败） |

### 6.3 C 组 · Frida（对应 root-frida §6-B）

| ID | 命令 | 判据 |
|---|---|---|
| L5-F1 | guest `frida-server -v` vs 宿主 `frida --version` | 版本一致，二进制为 android-arm64 |
| L5-F2 | `pidof frida-server`；`grep 69A2 /proc/net/tcp` | 进程存在、Uid=0、27042 LISTEN |
| L5-F3 | `adb forward tcp:27042 tcp:27042`；宿主 `frida-ps -U` | 列出 ≥5 个 guest 进程且含目标 App |
| L5-F4 | `frida -U -f <pkg> -l t.js`；attach 运行中进程 | 均成功建立会话 |
| L5-F5 | hook 自写 so 的 `add()` 或 `strlen` | 返回被改写、原函数可回调、JS 消息往返 |
| L5-F6 | `Stalker.follow` 采样目标线程 | trace 条数 >0，无 SIGILL |
| L5-F7 | 同一 App/方法，arm-emu vs 参考真机各 N=20 | 返回 JSON 失配数 = 0 |
| L5-F8 | 重打包内嵌 frida-gadget 的测试 APK 加载脚本 | 脚本被执行（免 root 备用通道可用） |

### 6.4 D 组 · 指纹（对应 root-frida §6-C，抽样列核心项）

L5-D1（模拟器属性 grep 为空）、L5-D2（cpuinfo 与所选 SoC 自洽且无 qemu）、L5-D3（DTB compatible 无 armemu/qemu/virt）、
L5-D4/D5/D6（root/maps/挂载隐蔽）、L5-D7（Build 指纹四项）、L5-D8（TracerPid=0、自附加受限）、L5-D9（≥5 类传感器）、
L5-D10（MAC 合法稳定互异）、L5-D11（gsm.* 非空格式合法）、L5-D13（性能下界）、L5-D14（纳入回归一键留痕）；
**L5-D12 Play Integrity 只记录真值，明确不承诺 DEVICE/STRONG**。

### 6.5 联合验收（L5 收口判据）

`adb install → am start → frida -U -f <pkg> hook → 断言返回值 → 目标进程视图扫描 0 命中 → 真机 N=20 失配=0`
全链路一次跑通并留痕，视为 L5 达成（不含 §5.3 硬边界项）。

---

## 7. 风险与诚实边界

1. **【事实】硬边界**：Play Integrity DEVICE/STRONG、Widevine L1、硬件 DRM、时序/GPU/ISP 指纹纯软件不可达
   （root-frida §5/§9）。L5 不承诺这些；把它们写成目标会制造虚假验收。
2. **【事实】bring-up 旁路不是设备语义**：停 SurfaceFlinger（headless）、tmpfs 借 `/data`、vendor rc 强拉 zygote、
   自建 vendor CIL 放行，均为环境旁路（L4B §27.7/§37/§38 欠账）。L5  fingerprint 验收必须区分「真链路」与
   「旁路状态下的一致」，并在报告中列明。
3. **【推断】最大不确定性**：(a) frida-server 与 Magisk APK 的网络获取；(b) preload/system_server 吞吐与服务
   稳定的收敛速度；(c) 真机对照设备。三者任一拖延都会顺延 L5。
4. **【未核验】**：ptrace 在 enforcing + 自建内核下的完整语义；Zygisk 在本项目（无 bootloader、GSI + 自建 vendor）
   的 2SI 拦截行为；SwiftShader 在 guest 的构建/加载；ACK `gki_defconfig` 相关选项；Magisk APK 内 aarch64
   `libmagisk{init,boot,policy}.so` 的可复用性（APK 结构推断）。
5. **【推断】** 指纹一致性优先于单点值：单独改 `Build.FINGERPRINT` 无效，cpuinfo↔ID 寄存器↔指令实现↔内核版本
   ↔GMS 上报必须自洽；批量克隆同一指纹还会形成聚类特征（root-frida §9-6）。

---

## 8. 结论摘要（事实 / 推断 / 未核验）

- **【事实】** 地基：真实 ACK 内核 + enforcing SELinux + zygote 存活 202.5s + virtio-net/blk + 自主 boot 镜像生成。
- **【事实】** 位置：preloadClasses 未完成，system_server/PackageManager 未启动；root/Frida 完全未开工。
- **【推断】** 关键路径：preload 吞吐 → system_server → APK 安装通道（adb over TCP）→ root → frida-server → 指纹自洽。
  P1/P2 是唯一硬前置；P5 最易提前打通；P6 图形不卡主线。
- **【推断】** root 推荐：Phase1 最小 setuid su 过渡验证，Phase2 MagiskBoot 持久化（无 BL/AVB 使后者成本低于常规），
  内核内置放行不推荐。
- **【推断】** Frida 三障碍：获取渠道（网络）、ptrace/SELinux 策略、adb over TCP 前置。
- **【未核验】** 上述第 7-4 条各项，需在实现期以当次命令+日志逐条闭环。

---

## 附：来源索引

| 主题 | 来源小节 |
|---|---|
| 当前 zygote 位置与死因链 | `docs/android/L4B-STATUS.md` §38/§42；`docs/HANDOFF.md` §28/§32 |
| L5 checklist / 硬边界 / 分阶段 | `docs/research/root-frida.md` §5/§6/§7/§9 |
| 检测点清单与手段 | `docs/research/root-frida.md` §8 |
| root/Frida 里程碑与任务 ID | `docs/PLAN-NEXT.md` §4.8/§5 M12-M13/§6.6 |
| 设备/网络/图形现状 | `docs/design/devices.md` §0.1/§2.6/§2.7/§4 |
| Android 前置与验收基线 | `docs/research/android-boot.md` §4/§6/§7-C |
| 结构缺口清单 | `docs/android/L4B-STATUS.md` §27.7、§30、§32.5、§37 |
| 状态口径漂移说明 | `docs/GAP-MATRIX.md` §0/§1（D6/D7） |
