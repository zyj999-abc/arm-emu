# arm-emu 下一阶段总计划（PLAN-NEXT）

> 版本：v1（2026-12-13 立）。输入：`docs/research/{audit,android-containers,arm64-emulation,android-boot,root-frida,graphics-perf}.md` + `docs/{PLAN,MILESTONES,ARCHITECTURE-PROPOSAL}.md` + README/HANDOFF（局部）。
> 性质：**只写计划，不改源码**。状态口径以 `git log` 与 audit 实跑为准（HEAD=`2aa7b12`，⑩t，2026-12-06；README 状态段与之冲突处一律以 git/audit 为准，见 audit §1.1）。
> 标注约定：【事实】＝报告/官方一手；【推断】＝本报告分析；【未核验】＝报告明确未能直读取证项。状态符号：✅达成 / 🚩单点达成未收敛 / ⬜未开工 / 🔴失败。

---

## 0. 执行摘要

路线结论：**继续纯自研内核**，不引 QEMU linux-user（无法承载 Binder/Zygote 多进程），不借容器化（与无 Docker/无 root 环境冲突）；QEMU TCG（AVD ARM64 镜像）仅作对照 oracle。内核选 **ACK `android14-6.1`**（mainline 的 C binder 已删、ashmem 已移除）。L4 拆为 **L4a（Debian/精简 rootfs + shell，后续 adb over TCP）→ L4b（ACK/GKI + GSI + binder）**。设备面先还债：SP804 迁址释放 `VIRT_MMIO`、DRAM 扩至 ≥1GiB、补 virtio-net/framebuffer。性能按「线程化解释 → 块级 TCG+SMC → SSA+寄存器分配」三阶段推进，ART 前必须补齐 SMC 与 FP/NEON。里程碑 M7–M13 依次：技术债基线、L4a、设备改造、JIT 原型、L4b、L5 root+Frida、反检测度量。

---

## 1. 环境与约束

- **宿主**：x86_64 容器，4 vCPU / 7.6 GiB；**无 root / KVM / Docker / GPU / gcc**；clang18（兼 aarch64 交叉汇编基准）、go1.24、python3.12（audit §0；README:95-96）。
- **北极星**：在 Linux 上做一台 **root 真机级** ARM 设备——可引导真实内核、跑真实 Android 用户态、装 APK、Frida hook 数据同真机、反检测（PROPOSAL §0）。
- **开发方式**：按任务分解并行/串行推进；所有结论必须本机可复现实测，禁止「理论上能跑」（项目纪律，MILESTONES「工程纪律」）。
- **硬性工程纪律**：大输出重定向到文件再分批读取；每修一处补**双向单测**；改 C 必重编 `libarmemu.so`/CLI/探针三件套；输出限容防磁盘写满（本环境 `/mnt/data` 曾有被撑满事故，audit §8.1-R4）。
- **合规**：公开仓库文档不得包含内部开发环境等敏感信息；「反检测」仅指环境保真度测量，不针对具体平台风控做规避（root-frida §9-4/5）。

---

## 2. 现状快照（截至 HEAD `2aa7b12`）

| 项 | 状态 | 证据 |
|---|---|---|
| `make check` | ✅ RC=0：单元 failures=0、差分 9/9、编码 53/53、FDT/内存守卫通过 | audit §4.1 |
| `make boottest` | 🔴 `FAIL: boot setup`：①`tests/test_boot.c:19` MEM_SIZE=256MB 与 DTB 64MB 不符（boot.c:168-173 RAM 守卫）；②测试内核链接基址 `0x80000` 与装载 `PHYS_BASE=0x40000000` 不一致 → ERET 落零页 | audit §4.2 |
| 有界 CLI boot | 🚩 rc=1（预算耗尽）err=0，内核推进到 clocksource 切换（0.78s）；墙钟 ~6 M insn/s | audit §4.3 |
| L4 真实用户态 | 🚩 曾单点打出 `L4-REAL-USERLAND` banner，但当前 HEAD 同脚本中止于 `pc=0x400404`（glibc `brk #0x3e8`），完整 init 序列未通 | audit §4.4、§6 |
| r50 abort 链 | ⬜ 未收敛：`malloc(): corrupted top size` 写入者未定；`pc=0x467958` 写 `0xfffffffffe30` 合法性未判；sigframe/sigreturn 信号投递缺口 | audit §6；HANDOFF ⑩g–⑩t |
| git/分支 | 146 commits；tags 至 `milestone-l4-userland`(e499bfd)；`opt/l35-perf` ahead 2/behind 82 未决策；remote 为空 | audit §2 |
| 代码规模 | core 3,503 行 / tests 3,633 行 / 72 个一次性 `diag_*.c` 7,927 行 | audit §3 |
| 磁盘 | 项目 6.1 GB，其中 `tools/kernel-db/` 6.0 GB 未受版本控制 | audit §3 |
| 微基准 | 纯解释 **48–67 M insn/s**（紧整数 63–67M；访存混合 48–52M） | arm64-emulation §1 |
| 指令面 | FP 算术/转换、crypto、SVE 缺失；LSE 内存原子被显式排除；EL0 未定义指令=整机停机；无 stage-2/SMP/AArch32 | audit §5.3/§5.6 |

> 口径冲突提示：README 双「当前状态」段（:3/:4）、`BOOTTEST PASS`(:22) 与实测矛盾、L4 语义在 README（Android）与 tag（busybox）间不一致（audit §1.1）。本计划统一为：**L4a=Debian 用户态、L4b=Android**。

---

## 3. 目标与验收总纲（分层验收表）

| 层 | 内容 | 验收命令 / 现象 | 判据 | 状态 |
|---|---|---|---|---|
| L3 复绿 | boottest 真绿 + check 门禁 | `make check && make boottest` | 均 RC=0，日志入 `build/` | 🔴→目标 ✅ |
| L4a | 真实 Debian arm64 用户态 init 完整序列（`tools/init-l4.sh`） | 有界 CLI boot，串口出现完整验收序列（echo/uname/子进程/ps） | 无 panic；rc/err 以探针为准（HANDOFF ④教训） | ◐ **波8**：序列全通、SIGSEGV=0、uname 出 `aarch64`/`ps` 出表头（`build/w8-boot-off.log`）；仍因 `/init` 结束触发 PID1 exit panic，待常驻化 |
| L4a+ | adb over TCP | `adb connect 127.0.0.1:5555` → `adb shell getprop ro.build.version.sdk` | 连接成功且有返回 | ⬜ |
| L4b | ACK 内核 + GSI + binder | android-boot §7-C 六条（内核版本串 / bootconfig / first stage / binder 三节点 + servicemanager,zygote / adb userdebug / 无 panic、无 AVB RED） | 6/6 | ⬜ |
| 图形 D1 | DIY framebuffer + SwiftShader + dummy HWC | `dumpsys SurfaceFlinger` 出现主显示；宿主机窗口/scrcpy 出画面 | 画面持续刷新、无 SurfaceFlinger 崩溃 | ⬜ |
| L5 | root + Frida + 指纹 | root-frida §6：A 组 L5-R1～R6、B 组 L5-F1～F8、C 组 L5-D1～D14 | 分组全绿（D12 只记录真值） | ⬜ |
| 性能 | 解释器 insn/s + JIT 档位 | bench 子命令 + 双机对拍（graphics-perf §7） | 达到各阶段阈值（见 §4.5） | ⬜ |

---

## 4. 路线决策与依据

### 4.1 路线：继续纯自研内核（决策 1）

**结论**：继续自研；**不引 QEMU linux-user 后端，不借容器化**；QEMU TCG（AVD ARM64 镜像）保留为差分/性能 oracle。
**依据**：qemu-user 定位为「单程序 + host 内核」，无法承载 Zygote/SystemServer/Binder 多进程与设备模型（arm64-emulation §7-Q5）；redroid/Waydroid/Anbox 均要求 Docker/privileged 或宿主内核提供 binderfs/ashmem，与本环境正面冲突（android-containers §0/§4/§5）；纯自研是唯一符合约束的解。TinyJIT 类库多为 ARM64 目标，本项目宿主为 x86_64，应选 x86_64 发射器（DynASM/sljit/AsmJit 或自研 mini-emitter），TinyJIT 仅作架构参照（arm64-emulation §7-Q5）。

### 4.2 内核：ACK `android14-6.1`（决策 2）

**结论**：L4b 使用 **ACK/GKI 分支 `android14-6.1`**；备选 `android13-5.15`（配 Android 12 GSI，引导布局更简单）。**不用 mainline**。
**依据**：mainline master 的 C binder 已于 2026-09-17 删除（仅剩 Rust 版）、ashmem 2022-03-15 移除（android-boot §1.1）；选型 `android14-6.1` 因其与 arm-emu 已实测的 Debian 6.1 内核同族，语义/寄存器经验可复用（android-boot §1.2）【推断】。GKI 默认面向 GICv3、需 SMP/PSCI，arm-emu 现为 GICv2+单核（android-boot §4、R3）——单核启动可行但须在设备上验证。**未核验**：`gki_defconfig`/`android-base.config` 具体选项与 `use_memfd` 逐版行为（android-boot R2/R9），须在能联网宿主 `repo init` 拉取核对。

### 4.3 L4 拆分：L4a → L4b（决策 3）

- **L4a（Debian/精简 rootfs + shell）**：复用已通的 Debian 6.1 + busybox 路径，补齐完整 init 序列；验收=串口出现 `tools/init-l4.sh` 全序列；降级判据=串口 `Run /init` → shell 提示符 → `ping` 通宿主（android-boot §7-C）。adb over TCP 依赖 virtio-net，安排在 M9 合并拉通。
- **L4b（ACK/GKI + GSI + binder）**：GSI 只是 `system.img`，**不含 vendor HAL/内核模块**，必须自建类 Cuttlefish 的 device/vendor（VINTF manifest + 最小 HAL + vendor_boot/init_boot/super 布局）（android-boot §0-2/§4）。验收命令见 §3。
**依据**：PLAN.md L4.1/L4.2/L4.3 拆分 + audit 建议 7（统一 L4 语义）；android-boot §6 逐环前提表。

### 4.4 设备模型改造（决策 4）

**结论**（分阶段）：
1. **SP804 迁址或删除**：SP804@`0x0A00_0000` 与 QEMU virt `VIRT_MMIO` 首槽完全重叠（每槽 0x200，SPI 16 起），上 virtio 前必须迁走（建议 `0x0A00_8000` 之后，避开首槽区）或删除；Linux/Android 用 arch timer，SP804 仅服务早期裸机测试（android-boot §5.1/§5.2、R4）。【推断：具体新址由实现任务按 DTB/测试约束定】
2. **DRAM 扩至 ≥1 GiB**：现默认 64MB（`mkdtb.py --mem-mb 64`），远低于 Android 需求（android-boot §5.2、R8）；`mkdtb.py` 与后备内存、`tests/test_boot.c` MEM_SIZE 三者同步。
3. **virtio-mmio transport + virtio-net/blk/console**：`0x0a000000` 起、IRQ SPI 16+n（android-boot §7-B）。
4. **binder/ashmem**：ACK 内核侧 `CONFIG_ANDROID_BINDER_IPC/_BINDERFS` + ashmem 或 memfd（`androidboot.use_memfd=1`）（android-boot §4；android-containers §3.4）。注意 binder 是 misc/binderfs 字符设备，**不要**用 DT 节点描述（android-boot §5.3）。
5. **framebuffer**：DIY Framebuffer（MMIO 扫描区 + 分辨率/格式寄存器）→ 后期可选 virtio-gpu 2D scanout（graphics-perf §3/§6-D4）。

### 4.5 性能与 JIT（决策 5）

- **定位**：纯解释实测 48–67 M insn/s，足够 headless 启动与 adb 验收，**不足以支撑可交互 UI**（16ms 帧预算 vs Android 单帧开销）；定位=功能验收/调试平台，不是日常使用设备（arm64-emulation §0/§7-Q1）。
- **三阶段**（触发条件=前一阶段阈值达成且差分全绿）：
  1. **线程化解释**（computed-goto 分发 + 解码缓存 + 间接分支预测表）：目标整数基准 ≥100M insn/s、访存 ≥65M（≥1.8×）——✅ **波5 已达成**（整数 131.5M、访存 88.6M，同会话交替 1.73×/1.94×；日志 `build/bench-wave5-final.log`、`build/bench-wave5-interleaved.log`，详见 `docs/design/jit.md`）；
  2. **块级 TCG v1**（模板发射 + jump-slot 直链 + SMC 失效 + 解释器兜底）：目标 ≥300M insn/s（5–6×）、翻译块命中率 ≥80%、Android headless 到 `adb shell`——✅ **波6 整数基准已达成**（紧整数 124.6→**1218.7M insn/s**，9.78×；访存 85.3→231.2M；`ARMEMU_JIT=1` 差分 51/51；日志 `build/bench-wave6-{pure,threaded,jit}.log`）；FP/NEON 翻译与 Android 启动仍待后续波次；
  3. **SSA IR + liveness + 线性扫描寄存器分配 + 条件码内联**：目标 ≥600M insn/s、中轻度 APK 可交互、系统启动 ≤2 min（arm64-emulation §7-Q4）。
  锚点：box64 自述 Dynarec 相对解释 5–10×；FEX 自述原生 −25%–50%（arm64-emulation §7-Q4）【推断：arm-emu 取下沿】。
- **ART 前置（P0.5）**：ART 自身是 JIT 且内核/运行时执行 cache 维护——必须支持 **SMC**（生成代码页宿主写保护 + SIGSEGV 失效，或捕获 `IC IALLU/IALLUIS/IVAU`、`DC CVAU`、TLBI 失效对应块），否则 Android 必崩（arm64-emulation §0-3/§7-Q2、§7-Q3）。集成点：`emu64_run()` 顶部 `jit_lookup(pc, el, daif, flags)`；未覆盖指令回退解释器并同步状态（arm64-emulation §7-Q2）。

### 4.6 指令缺口优先级（决策 6）

| 级别 | 内容 | 理由/来源 |
|---|---|---|
| **P0** | 基础整数/分支/访存全形式；**标量 FP 全套**（FMOV/FCVT/FSUB/FADD/FMUL/FDIV/FSQRT/比较/条件选择）；**NEON 主干**（LD1/ST1、DUP、ZIP/EXT/REV、ADD/SUB/MUL、FADD/FMUL、FCVT、常用移位/比较）；LDP/STP（含 SIMD） | 直接阻断 bionic/ART/Skia/libjpeg 热路径（arm64-emulation §7-Q3） |
| **P0** | SMC/缓存维护：`IC IALLU/IALLUIS/IVAU`、`DC CVAU`、TLBI 基本语义；屏障/原子语义精确化 | ART 自改代码前提（同上 P0.5） |
| **P1** | 加密扩展（AES/SHA1/SHA2/SHA512/SM3/SM4）+ CRC32；LSE 内存原子族补全（现被 imm9 块显式排除，audit §5.6）；MRS/MSR 特性寄存器与 Android 特性集对齐 | BoringSSL/OpenSSL、futex/atomic 路径（同上 P1） |
| **P2** | PAC/BTI（先按 NOP/透明）、MTE（stub/忽略）、FEAT 依赖的系统寄存器读值 | 新版二进制带 `.note.gnu.property`/BTI（同上 P2） |
| **P3 不做** | SVE/SVE2/SME | NDK arm64-v8a=Armv8.0 baseline，用户态无硬需求（同上 P3；android-boot 未反证） |

### 4.7 图形：无 GPU 最小显示路径（决策 7）

**结论**：**SwiftShader（guest GLES/Vulkan）+ dummy HWC（永远 Client Composition）+ Gralloc 退化实现（mmap/ashmem）+ DIY Framebuffer + adb(TCP) + scrcpy 抓帧**；lavapipe 留作 venus/GPU 计算兜底。
**依据**：Android 2D 桌面可完全软件渲染，官方模拟器已文档化 `-gpu swiftshader|lavapipe`（graphics-perf §0/§1/§8）；DIY Framebuffer 成本 2~6 人周，远低于 virtio-gpu（1~2 人月）与 venus（季度级）（graphics-perf §3/§6）。阶段：D0 headless → D1 上述闭环 → D2 分辨率/双缓冲/VSync → D3 scrcpy 录屏（验收留痕）→ D4/D5 可选。**风险**：SwiftShader 在 guest 内的构建/加载是 D1 最大不确定项；Android 新版本对纯 fbdev 容忍度下降，可能需简单 DRM/KMS 形态（graphics-perf §10）。

### 4.8 L5：root / Frida / 反检测（决策 8）

**结论**：按 root-frida §7 四阶段推进——
- **Phase 0（=L4b 前置）**：Android 启动到 launcher、adb 装 APK、SELinux **enforcing**、Boot Method C/Type IV。
- **Phase 1 最小 setuid root**：`ro.secure=0` + su/adbd root + SELinux 放行；退出判据 L5-R1/R4 + frida 冒烟（过渡方案，痕迹明显）。
- **Phase 2 类 Magisk**：MagiskBoot 持久化修补我们的 boot 镜像（无 BL 场景=替换模拟器加载的内核+ramdisk）；退出判据 L5-R1～R6。
- **Phase 3 Zygisk + frida-server**：android-arm64 frida-server root 常驻 + TCP（adb forward）+ DenyList；退出判据 L5-F1～F8。
- **Phase 4 检测面对齐**：MIDR_EL1/ID_* 自洽、DTB compatible、Build 指纹、传感器 HAL、网络 MAC；退出判据 L5-D1～D14。
**硬边界**：Play Integrity `MEETS_DEVICE/STRONG`、Widevine L1、硬件 DRM、时序/GPU 指纹**不可伪造**，L5 不承诺（root-frida §5/§9）。详细 checklist 以 root-frida §6 为准，本计划只设分组验收线。

### 4.9 必须先还的技术债（决策 9，全部 P0）

1. **make boottest 自 2026-12-02 起失败而 README 称 PASS**：修 MEM_SIZE/DTB/CLI 一致 + 引导基址契约参数化（audit §4.2、§8.1-R1）。
2. **生产代码残留 15 处限容探针 `fprintf(stderr,...)`**（normal boot 也外泄）：改 `ARMEMU_DIAG` 环境开关（audit §5.4/§8.1-R3）。
3. **SIMD 缺独立参考模型差分**（`refmodel.py` 零 SIMD，r34–r50 新增 ~15 组只有手写断言）：扩 refmodel 或引入 capstone 编码对拍语料（audit §8.1-R2、建议 4）。
4. **perf 分支分叉**：`opt/l35-perf` ahead 2/behind 82 未决策；合并/归档二选一，并把实测基线入库（audit §2.2、§8.2-6）。
5. **无 CI**：至少提供脚本 + 干净 checkout 跑 `make check && make boottest` 的 `make audit/acceptance` 入口（audit §5.6、§8.2-2）。
6. （附加 P0）**文档口径统一**（L4a/L4b 命名、README 双状态段、HANDOFF 头部、MILESTONES/tag）与 **r50 abort 链收口**（见 TD-08）。

---

## 5. 里程碑计划（M7 起）

> 编号承接 MILESTONES.md 的 M0–M6。工作量级均为【推断】，以实际执行轮次校准。

### M7 · 技术债与可复现基线（1–2 周）
- **目标**：`make boottest` 真绿、诊断探针隔离、SIMD 差分闭环、perf 分支决策、复现/审计入口、文档口径统一、r50 abort 链收口或定性。
- **前置**：无。**关键任务**：TD-01～TD-08。
- **验收**：`make check` RC=0；`make boottest` RC=0 且 `build/boottest.log` 两阶段 PASS；`make audit` 汇总输出；默认构建 stderr 无探针泄漏。
- **风险**：abort 链写入者未定可能跨轮 → 允许先交付「定性报告 + 信号投递骨架」，其余里程碑并行。**依赖**：无。

### M8 · L4a：Debian 精简 rootfs + shell（1–2 周）
- **目标**：真实 Debian arm64 busybox init 完整序列稳定复现。
- **前置**：M7；DRAM 扩容（L4A-01）。**关键任务**：L4A-01/02/03。
- **验收**：串口出现 `tools/init-l4.sh` 全序列（echo/uname/子进程/ps）；探针 rc/err 留痕；打 tag。
- **风险**：glibc 堆/TLS 重叠与信号栈帧缺口再现（audit §6）。**依赖**：M7。

### M9 · 设备模型改造 + virtio net + framebuffer（3–5 周）
- **目标**：SP804 迁址、DRAM ≥1GiB、virtio-mmio transport + virtio-net、DTB 扩展、DIY framebuffer + dummy HWC 闭环；与 M8 合并拉通 adb over TCP。
- **前置**：M7；M8 的 shell 通道。**关键任务**：DEV-01/02/03/05、L4A-04、ISA-01/02/03（FP/NEON/SMC，为 M10/M11 铺路）。
- **验收**：guest `ping` 通宿主；`adb connect` 成功；`dumpsys SurfaceFlinger` 有主显示且宿主窗口出画面（D1）。
- **风险**：SwiftShader guest 构建不确定；GKI 对 GICv2 兼容性。**依赖**：M7、M8。

### M10 · JIT 原型（2–3 人月，可与 M9 后半并行）
- **目标**：线程化解释达标 → 块级 TCG v1 + jump-slot 直链 + SMC 页失效；三实现差分扩展 JIT 模式。
- **前置**：M7；ISA-01/02/03 全绿。**关键任务**：JIT-01/02、ISA-01/02/03。
- **验收**：整数基准 ≥100M → ≥300M insn/s；翻译块命中率 ≥80%；差分 9/9 + 新增 JIT 差分全绿。
- **风险**：SMC 失效与异常回溯语义；宿主 mprotect/SIGSEGV 委托在容器内可用性需先实测。**依赖**：M7、M9(部分)。

### M11 · L4b：ACK 内核 + GSI + binder（1–2 人月）
- **目标**：`android14-6.1` 引导 + boot image/bootconfig 协议 + 自建 device/vendor + binder/ashmem + virtio-blk + GSI 启动。
- **前置**：M9（virtio/DTB）、M7；FP/NEON/SMC 至少冒烟级可用。**关键任务**：KB-01/02/04/05、DEV-04、KB-03。
- **验收**：android-boot §7-C 六条全过；`adb install` 自研 hello-world APK 成功。
- **风险**：SurfaceFlinger 无显示崩溃 → 允许「zygote/system_server 起来 + adb 可用」为 MV 通过线（android-boot §7-C 注）【推断待实测】；VINTF/SELinux/super 首启失败面。**依赖**：M9、M10(部分)。

### M12 · L5：root + Frida（2–4 周）
- **目标**：root-frida §7 Phase 0→3。
- **前置**：M11。**关键任务**：L5-01/02/03。
- **验收**：L5-R1～R6、L5-F1～F8 全绿；hook 数据与真机失配=0（N=20）。
- **风险**：Magisk 2SI/SwitchRoot 拦截、enforcing 下域/socket 策略。**依赖**：M11。

### M13 · 反检测与度量（2–4 周，可与 M12 并行）
- **目标**：root-frida §7 Phase 4 + 性能指标落地。
- **前置**：M11；M12 产出目标 App 视图。**关键任务**：L5-04/05、ISA-06。
- **验收**：L5-D1～D14（D12 只记录真值）；冷启动/帧率/内存指标入库并双机对拍。
- **风险**：性能下界需真机才能定标；指纹一致性比单点值更难。**依赖**：M11、M12。

---

## 6. 任务分解表

> 「执行方式」列给出建议并行任务数；凡写同一文件的任务必须串行。P0 全部列出，P1/P2 按里程碑需要列出。

### 6.1 技术债（M7）

| ID | 标题 | 里程碑 | 优先级 | 依赖 | 验收判据 | 执行方式 | 风险 |
|---|---|---|---|---|---|---|---|
| TD-01 | 修复 `make boottest`：MEM_SIZE/DTB/CLI 内存三者一致；引导基址契约参数化（`linkbin --base 0x40080000` 或 boot 层按 text_offset 重定位） | M7 | P0 | — | `make boottest` RC=0，日志两阶段 PASS | 1 | 改基址影响既有 CLI 路径，需回归 fib/boot |
| TD-02 | 15 处限容探针改 `ARMEMU_DIAG` 开关，默认静默 | M7 | P0 | — | 默认构建 stderr 无 `[desc-poll55]`/`[sp0-w]` 等输出；`make check` 全绿 | 1（与 TD-01 串行改 arm64.c） | 探针是 r50 取证基础，需保留开关用法文档 |
| TD-03 | SIMD 独立参考模型差分：refmodel 扩 SIMD 子集或引入 capstone 逐指令对拍语料（含非法形式） | M7 | P0 | — | 覆盖 r34–r50 全部新增 AdvSIMD 块的双向差分全绿；差异可定位到指令 | 1 | refmodel 工作量可能被低估 |
| TD-04 | 决策 `opt/l35-perf`：合并或归档；PERF-BASELINE 入库（48–67M insn/s 实测） | M7 | P0 | — | 分支状态在 README/PLAN 明确；基线数字附日志名 | 1 | 分支含未合并 JIT 设计，决策需保留素材 |
| TD-05 | 复现入口：`make audit/acceptance` + 干净 checkout 跑 `check && boottest` 脚本；状态表强制引用日志名 | M7 | P0 | TD-01 | 新 shell 一键执行两条命令均 RC=0 并输出汇总 | 1 | 外部镜像（build/Image）需下载脚本支撑 |
| TD-06 | 文档口径统一：L4a/L4b 命名；README 双状态段、HANDOFF 头部、MILESTONES/tag 对齐 | M7 | P0 | — | 四处文档口径一致；README:22 BOOTTEST 表述更新为实测 | 1（可与 TD-01～05 并行，只改 docs） | 公开仓库文档禁含内部开发环境敏感信息，改写时核查 |
| TD-07 | 资产治理：kernel-db 移出/按需下载 + sha256 锁定；build/ 产物时间戳纪律 | M7 | P1 | — | 项目目录不再依赖 6 GB 本地资产即可 `make check && make boottest` | 1 | 下载带宽/镜像源稳定性 |
| TD-08 | r50 abort 链收口：定位 corrupted top size 写入者（堆 chunk 链插桩）、判定 `pc=0x467958` 负值合法性、补 EL0 信号投递（sigframe/sigreturn）缺口 | M7 | P0 | TD-02（探针开关） | **波4b 完成**：写入者=glibc strcpy 越界，根因=`CMEQ#0` 就地别名（strlen 短算），修复+单测；sigframe/sigreturn 经 LDTR/STTR TTBR0 修复实测打通；另补 AND/BIC imm。剩余：`0x467958` 负值合法性未定 | 1 | 根因可能跨内核/模拟器两侧，周期不可控 |

### 6.2 L4a（M8）

| ID | 标题 | 里程碑 | 优先级 | 依赖 | 验收判据 | 执行方式 | 风险 |
|---|---|---|---|---|---|---|---|
| L4A-01 | DRAM 扩容 ≥1GiB：`mkdtb.py`/后备内存/MEM_SIZE 同步 | M8 | P0 | TD-01 | DTB `/memory` size 与后备一致；有界 boot 不再触发 RAM 守卫 | 1 | 宿主 7.6G 下 JIT/帧缓冲共用内存预算 |
| L4A-02 | EL0 未定义指令注入（EC=0x00 IL=1）+ SError/debug 异常骨架，未实现指令从停机改可恢复异常 | M8 | P0 | — | 测试程序触发未实现编码 → guest 收到 SIGILL 而非整机停机；`make check` 新增用例 | 1 | 需同步 ESR/ELR/FAR 语义 |
| L4A-03 | Debian busybox init 完整序列稳定复现（tools/init-l4.sh 全序列 + tag）｜**波8：SIGSEGV 已清零、全序列达成；PID1 退出 panic 遗留** | M8 | P0 | TD-08、L4A-01/02 | 连续 3 次有界 boot 均出现完整验收序列，无 panic | 1 | glibc 长尾（SIMD/FP）缺口可能再现；本波实际 2 次 SIGSEGV=printf VLA 栈探测 `cmp sp,x0`（ADD/SUB 扩展形式 S=1 Rn=SP 误读 XZR），修复见 `build/w8-boot-{off,jit}.log`/`build/w8-diag-kern-fixed.log`；剩余 `/init` 正常结束→PID1 exit panic（非故障）待 init 常驻化 |
| L4A-04 | adb over TCP 拉通 | M9 | P1 | DEV-02 | `adb connect 127.0.0.1:5555` 成功、`getprop` 有返回 | 1 | 依赖 virtio-net 后端 |

### 6.3 设备模型（M9）

| ID | 标题 | 里程碑 | 优先级 | 依赖 | 验收判据 | 执行方式 | 风险 |
|---|---|---|---|---|---|---|---|
| DEV-01 | SP804 迁址（建议 `0x0A00_8000` 后）或删除，释放 `0x0A00_0000` | M9 | P0 | TD-01 | VIRT_MMIO 首槽可注册；timer_irq 差分与 boottest 不回退 | 1 | 迁址需同步 DTB/测试程序 |
| DEV-02 | virtio-mmio transport + virtio-net（DT 节点、IRQ SPI16+n、user-mode NIC/NAT） | M9 | P0 | DEV-01 | guest 内 `ip addr`/`ping` 通宿主；宿主端口映射到 guest 5555 | 1 | 用户态 NIC 后端选型（SLIRP 类自研 vs 宿主 socket） |
| DEV-03 | DTB 生成器扩展：bootconfig、reserved-memory(CMA/dma-buf)、多 memory、dma-coherent | M9 | P0 | L4A-01 | `fdt_check.py` 正反校验通过；内核解析出新节点 | 1 | 与 Cuttlefish 布局对齐需读源码 |
| DEV-04 | virtio-blk + loop/ext4 分区（绕开 super/lpmake） | M9 | P1 | DEV-02 | guest 挂载 ext4 根/数据分区成功 | 1 | 动态分区可后置 |
| DEV-05 | DIY Framebuffer + dummy HWC(client-only) + Gralloc 退化 + SwiftShader | M9 | P1 | DEV-03 | `dumpsys SurfaceFlinger` 出现主显示；宿主窗口/scrcpy 出画 | 1 | SwiftShader guest 构建是最大不确定项 |
| DEV-06 | PSCI/RTC/fw_cfg/GPIO/platform-bus stub；GIC 多 CPU 路由（SMP 可选） | M9 | P2 | DEV-02 | 各 stub 探测不 panic；单核路径不回退 | 1 | GKI 对 SMP 的硬需求程度【未核验】 |
| DEV-07 | USB gadget adb 物理通道 | — | P3 不做 | — | — | — | TCP 通道足够（graphics-perf §4） |

### 6.4 内核与引导协议（M11）

| ID | 标题 | 里程碑 | 优先级 | 依赖 | 验收判据 | 执行方式 | 风险 |
|---|---|---|---|---|---|---|---|
| KB-01 | 获取并引导 ACK `android14-6.1`（GICv2 兼容验证、单核、virtio/ext4/dm/selinux/cgroup 配置） | M11 | P0 | DEV-02/03 | 串口出现 `Linux version 6.1.xx-android14-x`；无 panic | 1 | gki_defconfig 未直读【未核验】，需离线拉取核对 |
| KB-02 | boot 协议解析：`ANDROID!` v3/v4、`VNDRBOOT` v3/v4、init_boot、DTB/DTBO 定位、bootconfig 拼接 | M11 | P0 | KB-01 | 串口出现 `Load bootconfig: N bytes M nodes` | 1 | v4/多 ramdisk 协议复杂，bootconfig 失败即启动失败 |
| KB-03 | 自建 device/vendor：BoardConfig、fstab、VINTF manifest、最小 HAL 骨架（参照 device/google/cuttlefish） | M11 | P1 | KB-02 | `/vendor` 挂载、manifest 校验通过、HAL 可实例化 | 2 并行（device 定义与 HAL 骨架不同文件） | VINTF 版本匹配、SELinux enforcing |
| KB-04 | binder/binderfs/ashmem(memfd) 内核接口打通 | M11 | P0 | KB-01 | `/dev/binder|hwbinder|vndbinder` 存在；servicemanager/zygote 可见 | 1 | C binder 只在 ACK 5.15/6.1 存在，选错分支即失败 |
| KB-05 | GSI system.img + generic ramdisk 打包与首启 | M11 | P0 | KB-02/03/04、DEV-04 | 六条验收（android-boot §7-C）全过 | 1 | headless 下 SurfaceFlinger 可能崩溃，MV 线待定【推断】 |

### 6.5 指令集与 JIT（M8–M10）

| ID | 标题 | 里程碑 | 优先级 | 依赖 | 验收判据 | 执行方式 | 风险 |
|---|---|---|---|---|---|---|---|
| ISA-01 | 标量 FP 全套（FADD/FMUL/FSUB/FDIV/FABS/FNEG/FCMP/FCSEL/SCVTF/FCVT/FSQRT） | M8 | P0 | — | 新增双向单测 + clang 编码对拍全绿；busybox/glibc 路径无 FP 停点 | 1 | 现存 0 命中（audit §5.3），工作量大 |
| ISA-02 | NEON 主干补齐（算术/转换/ZIP/REV/压缩族） | M8 | P0 | ISA-01 | 同上；Android 热路径（Skia/libjpeg）冒烟 | 1 | 与 SIMD 差分（TD-03）协同 |
| ISA-03 | SMC/缓存维护：`IC IALLU/IALLUIS/IVAU`、`DC CVAU`、TLBI 基本语义 | M10 | P0 | TD-01 | 自改代码测试程序在 JIT 开启下结果正确；cache 维护指令被内核接受 | 1 | 与 JIT 页失效机制强耦合 |
| ISA-04 | crypto（AES/SHA1/SHA2/SM3/SM4）+ CRC32 | M10 | P1 | ISA-01 | 双向单测 + 与 OpenSSL 自测向量对拍 | 1 | 向量来源需离线准备 |
| ISA-05 | LSE 内存原子族补全（LDADD/LDCLR/LDEOR/LDSET/LDSMIN…，解除 imm9 块排除） | M10 | P1 | TD-01 | 原排除逻辑改为正确分发；多线程冒烟（futex）通过 | 1 | 内存序语义（CrossMapping 参考） |
| ISA-06 | PAC/BTI/MTE stub + ID 寄存器特性自洽（为 M13 指纹铺垫） | M13 | P2 | ISA-01 | BTI 二进制可加载；`/proc/cpuinfo` features 与实现自洽 | 1 | 先 NOP/透明处理 |
| ISA-07 | SVE/SVE2/SME | — | P3 不做 | — | 决策记录入档 | — | 避免资源错配（arm64-emulation §7-Q3 P3） |
| JIT-01 | 线程化解释：computed-goto 分发 + 解码缓存 + 间接分支预测表 | M10 | P1 | TD-01 | 整数基准 ≥100M insn/s、访存 ≥65M；差分全绿 | 1 | 与现有 max_insns 时间片语义兼容 |
| ~~JIT-01~~ | **波5 已达成（2026-12-14）**：解码缓存+computed-goto、always_inline 小工具、内联 MMU-off 取指。紧整数 131.5M（基线 75.6M，同会话交替 79.3→136.9=1.73×）、访存 88.6M（基线 50.1M，交替 46.5→90.2=1.94×）；差分 51/51、单元 failures=0（`build/bench-baseline.log`/`build/bench-wave5-final.log`/`build/bench-wave5-interleaved.log`/`build/wave5-final-check.log`）。设计见 `docs/design/jit.md` | — | — | — | 已完成 | — |
| ~~JIT-02~~ | **波6 部分达成（2026-12-14）**：PC 键 TB 缓存 + 模板式 x86_64 发射（整数/分支/访存子集）+ jump-slot 指针槽直链 + SMC/IC 整体 flush + 未覆盖回退解释器 + 预算尾部守卫。紧整数 7 轮中位 **1218.7M insn/s**（线程化 124.6M，9.78×；纯解释 75.9M，16.1×），阈值 ≥300M 达标；`make check`/`make diff`/`make boottest` 全绿且 `ARMEMU_JIT=1` 差分 51/51、fib/test_boot 串口逐字节一致。未完成：FP/NEON 翻译、翻译块命中率统计、Android 实机验收（`build/bench-wave6-*.log`、`docs/design/jit.md`） | — | — | — | 部分完成 | — |
| ~~JIT-02a~~ | **波7a 已达成（2026-12-14）**：标量 FP + 关键 NEON 共享语义层与 JIT helper 发射（§3.7 新增两行覆盖矩阵）；`make diff` 51/51 asm（解释器与 JIT 分别对拍 ref）+ 842/842 fpvec，`make check`/`make boottest` RC=0，`ARMEMU_JIT=1` boottest 与基线日志逐字节一致；bench_fp 3.40e7 条：jit-off 9.88 / jit-old 9.38 / jit-new 10.12 M insn/s（7 轮中位，`build/bench-wave7a-final.log`；另一 5 轮 run 为 10.20/9.58/11.04，`build/bench-wave7a-all.log`）。未完成：翻译块命中率统计、FCSEL/FMLA/其余 NEON 族、Android 实机验收（`docs/design/jit.md` §3.7/§6） | — | — | — | 部分完成 | — |
| JIT-02b | JIT-02 收尾：FP/NEON 翻译子集 + 命中率/链率统计 + Android headless 验收到 `adb shell` | M10 | P1 | JIT-02、ISA-01/02/03 | ≥300M insn/s 持续；Android 启动推进 | 1 | 依赖 ISA 缺口补齐 |
| JIT-03 | SSA IR + liveness + 线性扫描寄存器分配 | M10 后 | P2 | JIT-02 | ≥600M insn/s；中轻度 APK 可交互 | 1 | 大投入，触发条件=前两档达标 |

### 6.6 L5（M12–M13）

| ID | 标题 | 里程碑 | 优先级 | 依赖 | 验收判据 | 执行方式 | 风险 |
|---|---|---|---|---|---|---|---|
| L5-01 | 最小 setuid root（Phase 1）：su/adbd root + SELinux 放行 | M12 | P1 | M11 | L5-R1/R4 通过；frida-server 冒烟注入 | 1 | 痕迹明显，仅过渡 |
| L5-02 | 类 Magisk systemless（Phase 2）：MagiskBoot 持久化修补 boot 镜像 | M12 | P1 | L5-01 | L5-R1～R6 全绿；冷启动 3/3 持久 | 1 | 2SI/SwitchRoot 拦截、enforcing 域策略 |
| L5-03 | Zygisk + frida-server + DenyList（Phase 3） | M12 | P1 | L5-02 | L5-F1～F8 全绿；hook 数据 vs 真机失配=0（N=20） | 1 | 目标 App 视图内痕迹（对抗持续） |
| L5-04 | 指纹对齐（Phase 4）：MIDR/ID_* 自洽、DTB compatible、Build 指纹、传感器 HAL、MAC | M13 | P2 | M12、ISA-06 | L5-D1～D14 达标（D12 记录真值） | 2 并行（内核标识 vs 用户态 HAL） | 一致性比单点值难；批量克隆反成聚类特征 |
| L5-05 | 真机对照 benchmark 环境（树莓派 4/5 或旧 Pixel） | M13 | P2 | M11 | 同 benchmark 双端数据入库，真机比值可复现 | 1 | 需采购/借用设备 |

---

## 7. 风险登记册（Top 10）

| # | 风险 | 等级 | 缓解 | 来源 |
|---|---|---|---|---|
| R1 | ~~L4 收口根因未收敛~~ **波8 已收口残余 SIGSEGV**：2 次 SIGSEGV=printf VLA 栈探 `cmp sp,x0` 误用 XZR（扩展寄存器形式 S=1），清零且 uname/ps 首次正常输出；`make check`/`boottest`/`stress.py` 全绿（`build/w8-*`） | 低 | 遗留 `/init` 结束触发 PID1 exit panic（非故障）：init 常驻化或实现重启；glibc 长尾继续按 diag_w8*.c 取证闭环 | HANDOFF 波8、`build/w8-diag-kern-fixed.log` |
| R2 | boottest 长期红 + 无 CI，文档状态与可复现状态脱节 | 高 | M7 强制修复 + `make audit/acceptance` + 状态表引用日志名 | audit §4.2、§8.1-R1 |
| R3 | 指令缺口（FP/NEON/crypto/SVE）阻断 ART/APP | 高 | P0 顺序投 FP/NEON/SMC；crypto P1 跟进；SVE 明确不做 | arm64-emulation §7-Q3；audit §5.6 |
| R4 | 未实现指令=整机停机，ART JIT 生成任意新编码即终止 | 高 | L4A-02 先落 SIGILL 注入与异常骨架，再谈 Android | audit §5.6、§8.1-R6 |
| R5 | 设备模型空白：virtio/binder/dma-buf/显示几乎全缺 | 高 | M9 分阶段：transport→net→blk→fb；binder 随 ACK 内核同批 | android-boot §4/§7-B |
| R6 | 性能天花板：boot 实测 ~6M insn/s、微基准 48–67M，交互不可用 | 高 | M10 三阶段 JIT 设定触发阈值；先承认「验收平台」定位 | audit §4.3；arm64-emulation §0 |
| R7 | GKI 默认 GICv3/SMP/PSCI，arm-emu 为 GICv2/单核 | 中高 | 单核先行 + PSCI stub 返回 not-supported + spin-table；逐项实测 | android-boot R3、§7-B |
| R8 | SwiftShader/图形链路构建与 fbdev 容忍度不确定 | 中高 | D0 headless 先行；准备简单 DRM/KMS 形态备选 | graphics-perf §10 |
| R9 | 资产与磁盘：kernel-db 6 GB、build/Image 外部未跟踪、时间戳误用 | 中高 | TD-07 按需下载 + sha256；产物时间戳/哈希写入验收 | audit §3、§8.1-R4 |
| R10 | 文档漂移与 L4 语义冲突导致验收口径分裂 | 中 | TD-06 统一 L4a/L4b；公开文档合规核查 | audit §1.1 |

---

## 8. 证据索引

| 报告/文档 | 本计划引用的小节 | 支撑内容 |
|---|---|---|
| docs/research/audit.md | §0/§1.1/§2.2/§3/§4.1-4.4/§5.3/§5.4/§5.6/§6/§8.1/§8.2 | 现状快照、技术债、风险、实跑数字 |
| docs/research/android-containers.md | §0/§3.1/§3.4/§4/§5 | 容器化不可行、可复用素材、mandatory 内核特性、QEMU TCG 基线 |
| docs/research/arm64-emulation.md | §0/§1/§2/§7-Q1-Q5 | 性能基线与定位、TCG 借鉴点、指令优先级、JIT 三阶段与阈值、路线取舍表 |
| docs/research/android-boot.md | §0-2/§4/§5.1-5.3/§6/§7-A-C/§7-D | ACK 选型、引导协议、地址冲突、L4a/L4b 拆分与验收、风险 |
| docs/research/root-frida.md | §0/§5/§6/§7/§8/§9 | L5 硬边界、checklist、四阶段路线、指纹对齐清单 |
| docs/research/graphics-perf.md | §0-§3/§4/§5/§6/§8/§10 | 软件渲染路径、显示路线对比与成本、adb 通道、度量方法 |
| docs/PLAN.md | L3/L4/L5、环境约束 | 旧分层与验收命令基线（已由本计划细化取代） |
| docs/MILESTONES.md | 阶段总览、M0-M6、工程纪律 | 里程碑编号承接、纪律沿用 |
| docs/ARCHITECTURE-PROPOSAL.md | §0/§2/§5 | 顶层纲领、六原则、L3.5 规划（未落地项勿计入进度） |
| README.md | :3/:4/:22/:69-78 | 状态冲突与漂移证据（audit §1.1 为准） |
| docs/HANDOFF.md | §4 ⑦-⑩t（:61-103） | r50 abort 链细节与下轮接棒点 |

---

> 执行约定：每个里程碑开工前先复核本文件 §3 对应验收行为可执行；任何 P0 任务完成后必须在 README 状态表引用当次实测日志名，禁止沿用历史 ✅。
