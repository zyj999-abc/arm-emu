# 「显示桌面 + 性能度量」可行路径调研（面向 arm-emu 自研 ARM64 模拟器）

- **调研日期**：2026-12-13（除 OASIS 规范外，所有网络来源访问日期均为 2026-12-13）
- **调研人**：技术调研员
- **约束**：宿主 x86_64 / 4vCPU / 无 GPU / 无 KVM / 无 Docker / 无 root；项目要求「理论能跑不算完成，必须本机可复现实测」。
- **标注约定**：**【官方】**＝项目官方仓库/官方文档/AOSP/Google 官方页面；**【二级】**＝非官方博客/媒体，仅作参考；**【推断】**＝本次调研的分析结论，非来源原文。

---

## 0. 结论速览（TL;DR）

1. **「显示桌面」不需要真实 GPU 即可达成**：Android 的 2D 桌面（状态栏、Launcher、设置、大部分 App 的 UI 线程绘制）可以完全走软件渲染链路（SwiftShader / LLVMpipe / lavapipe），这条链路在 Android 官方模拟器中已是成熟选项——`-gpu swiftshader`、`-gpu lavapipe` 都是 Google 文档化的模式。**真正的 GPU 需求只出现在 3D 游戏、GPU 计算和视频硬解。**
2. **最小可行路径是「DIY Framebuffer + 软件 GLES 合成 + dummy HWC + adb(TCP) + scrcpy」**：先用最便宜的帧缓冲设备把画面弄出来，再谈 virtio-gpu/venus 等加速。DIY Framebuffer 的实现与验证成本远低于任何 VirtIO GPU 后端。
3. **「真机级」不要用 Geekbench/安兔兔分数证明**：它们测的是翻译层+软件渲染的合成性能，且存在模拟器识别/硬件识别逻辑，分数不可比、易被质疑。应改用「同工作负载双机对拍（arm-emu vs 真机）」的相对比值 + 功能一致性 + 帧稳定性三类指标。
4. **adb 通道首选 TCP/IP + 用户态网卡（user-mode NIC）**；USB gadget 是重量级备选，不建议在第一阶段做。

---

## 1. Android 图形栈最小依赖（逐组件职责与可裁剪性）

| 组件 | 在图形链路中的职责（事实） | 最小实现/替代 |
|---|---|---|
| **SurfaceFlinger** | 系统服务，消费可见 Surface 并合成上屏；「唯一能修改显示内容的服务」；用 OpenGL ES + HWC 完成合成。**【官方】** [source.android.google.cn/docs/core/graphics](https://source.android.google.cn/docs/core/graphics) | 无法绕过；AOSP 自带，直接复用 |
| **Hardware Composer (HWC)** | 显示子系统 HAL 抽象；决定每层用硬件合成还是 GPU(Client) 合成；必须支持 VSync 等事件。**【官方】** 同上 | 可先写一个「永远 Client Composition」的 dummy HWC：所有合成交给 SurfaceFlinger 的 GLES，HWC 只负责把结果提交给显示设备。**【推断】** |
| **Gralloc** | 图形内存分配器 HAL，通过 allocator/mapper 两个 HIDL 接口分配带 usage flag 的缓冲区；返回句柄可跨进程经 Binder 传递。**【官方】** [BufferQueue and gralloc](https://source.android.google.cn/docs/core/graphics/arch-bq-gralloc) | 用普通匿名内存/posix mmap 缓冲即可起步；格式按 usage flag 退化到 RGBA_8888。**【推断】** |
| **BufferQueue** | 生产者/消费者之间的缓冲队列；**内容从不拷贝，只传句柄**。**【官方】** 同上 | AOSP 自带；无需改 |
| **dma-buf** | 缓冲区跨进程/跨设备共享的底层机制；Gralloc 与 GLES/Vulkan 驱动、KMS/DRM、视频编解码之间靠 dma-buf fd 传递。**【官方】** 相关接口见 [Venus 文档 Requirements](https://docs.mesa3d.org/drivers/venus.html)（Android 需 `VK_EXT_external_memory_dma_buf` 等）；dma-buf 本身见 Linux 内核文档 | 第一阶段可用 mmap+ashmem/memfd 模拟；若后续上 virtio-gpu/venus 或 VNC 抓帧，则**必须**有真实 dma-buf 语义。**【推断】** |
| **OpenGL ES** | App 与 SurfaceFlinger 合成时的 2D/3D 渲染 API；软件后端为 SwiftShader（GLES+Vulkan）或 Mesa LLVMpipe/lavapipe。**【官方】** [Android Emulator 硬件加速页](https://developer.android.google.cn/studio/run/emulator-acceleration) | 无 GPU 环境首选 SwiftShader（Google 自家）或 Mesa lavapipe/llvmpipe |
| **Vulkan** | 低开销 3D API；Android 侧由 `libvulkan.so` loader + 厂商驱动组成。**【官方】** [Vulkan 架构页](https://source.android.google.cn/docs/core/graphics/arch-vulkan) | 桌面阶段**可不用**；仅当走 virtio-gpu venus 或 GPU 计算时需要 |

**要点**：Android 桌面能点亮的最小集合 = SurfaceFlinger + Gralloc（退化实现）+ HWC（dummy/client-only）+ GLES 软件后端 + 一个能被 HWC/SurfaceFlinger 当作主显示设备的**帧缓冲**。Vulkan 不是桌面的必要条件。**【推断】**

---

## 2. 无 GPU 环境的替代方案对比

| 方案 | 原理 | 优点 | 代价/风险 | 适用阶段 |
|---|---|---|---|---|
| **SwiftShader** | Google 的 CPU 软件光栅化器，同时提供 GLES 与 Vulkan；Android 官方模拟器 `-gpu swiftshader` / `swangle`。**【官方】** emulator-acceleration 页 | 兼容性最好、AOSP 集成度高（RenderScript/emu 历史用途） | 纯 CPU，重负载慢 | **第一阶段首选**（先把 Android 桌面跑起来） |
| **lavapipe (LLVMpipe Vulkan)** | Mesa 的 CPU Vulkan 驱动，基于 LLVM JIT，多线程（最多 32 线程）。**【官方】** [docs.mesa3d.org/drivers/llvmpipe.html](https://docs.mesa3d.org/drivers/llvmpipe.html) | Vulkan 应用可跑；Venus 主机端也接受 Lavapipe ≥22.1。**【官方】** venus 文档 | 速度远低于真 GPU（例：Vulkan 光追演示仅 1 FPS，**【二级】** 媒体转述） | 需要 Vulkan 但无 GPU 时 |
| **fbdev / DRM 直通** | 虚拟显示设备暴露 `/dev/fb0` 或 DRM/KMS；guest Linux/Android 用标准 fbdev 或 DRM 驱动渲染。**【推断】** | 软件栈成熟（Linux 自带 fbdev；Android 需自写/裁剪 HWC） | Android 对 fbdev 的支持在收缩，现代 GKI 更偏向 DRM/KMS；需要写 HAL 适配 | DIY Framebuffer 阶段 |
| **headless + scrcpy 抓帧** | guest 内正常渲染（可无物理显示输出），由设备端 scrcpy server 经 `MediaProjection` 虚拟显示编码为 H.264/H.265 推流；或 droidVNC-NG 起 VNC server。**【官方】** [scrcpy README v5.1](https://raw.githubusercontent.com/Genymobile/scrcpy/master/README.md)、[virtual-display.md](https://raw.githubusercontent.com/Genymobile/scrcpy/master/doc/virtual-display.md) | 宿主机零图形栈即可看画面；scrcpy 30~120fps、1920×1080+、延迟 35~70ms；`--new-display` 建独立虚拟屏 | 需要 adb + guest 内可用的编码器；编码占用 guest CPU | **交付/演示阶段**，也用于验收截图/录屏 |

**推荐组合**：SwiftShader（guest GLES/Vulkan）+ 可选 scrcpy（宿主机查看）。lavapipe 留作 venus/GPU 计算的兜底。**【推断】**

---

## 3. 虚拟显示设备路线对比（含 DIY Framebuffer 成本）

| 路线 | 需要的协议/组件 | 事实依据 | 估算成本（自研设备模型）**【推断】** |
|---|---|---|---|
| **DIY Framebuffer** | MMIO 扫描区 + 分辨率/格式寄存器 + guest 侧 fbdev/DRM 驱动 + 宿主机窗口读取 | Android 显示链路终点是「主显示设备」，HWC 把合成结果提交给它即可；virtio-gpu 规范本身也定义了最朴素的 `SET_SCANOUT`/`TRANSFER_TO_HOST_2D`/`RESOURCE_FLUSH` 2D 通路（§5.7）。**【官方】** [OASIS VIRTIO 1.3 §5.7](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html) | **2~6 人周**做出可用闭环（2D、单分辨率、无热插拔）；含动态分辨率与多显 1~2 人月 |
| **virtio-gpu（VirGL，OpenGL ES 加速）** | PCI virtio 设备 + virtqueue（控制/光标）+ 宿主机 virglrenderer（Gallium TGSI 中间表示，宿主机 OpenGL 渲染）。**【官方】** [docs.mesa3d.org/drivers/virgl.html](https://docs.mesa3d.org/drivers/virgl.html)、[OASIS VIRTIO 1.3 §5.7.7](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html) | VirGL 是 QEMU 内的虚拟 3D GPU，guest 用 Mesa VirGL 驱动，host 用 OpenGL 执行 | **1~2 人月**（不含 host 端调优）；可复用 virglrenderer 库则协议部分减少 |
| **virtio-gpu venus（Vulkan 加速）** | virtio-gpu + `VIRTIO_GPU_CMD_*` + 宿主机 virglrenderer venus；Android 主机需 Vulkan 1.1 + `VK_EXT_external_memory_dma_buf` + `VK_EXT_image_drm_format_modifier` + `VK_EXT_queue_family_foreign`；guest 内核需 ≥5.16 或参数回移；**Lavapipe ≥22.1 可作为 host 驱动**。**【官方】** [docs.mesa3d.org/drivers/venus.html](https://docs.mesa3d.org/drivers/venus.html) | 与 Android Cuttlefish 的 venus_guest_angle 模式同族 | **季度级**；除非直接复用 virglrenderer |
| **qemu std-vga** | 传统 VGA 模拟（std/cirrus/vmware/qxl 等），`-vga std` 为标准 VGA 设备。**【官方】** [OASIS VIRTIO 1.3 §5.7.7](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html) 之外的 QEMU 设备族（QEMU 官方文档站本次被反爬拦截，**【二级】** 资料亦同此分类） | 兼容性好、成本低 | 与 ARM64 Android 图形栈不匹配（无 3D、Android 驱动适配差），**不推荐**。**【推断】** |

**结论**：桌面阶段选 DIY Framebuffer；只有确认「要跑 3D/GPU 计算」时才上 virtio-gpu。注意：即使上 virtio-gpu，**宿主机无 GPU 时 venus 可用 lavapipe 兜底**（官方文档明确列出 Lavapipe ≥22.1 为受测 host 驱动），所以「无 GPU」不构成对 virtio-gpu 路线的否决。**【官方+推断】**

---

## 4. adb 通道：模拟环境下的可实现方案

**事实**：adb 是 client/server 架构；server 在宿主监听 5037；模拟器使用成对端口（console 偶数、adb 奇数，如 5554/5555）；`adb tcpip 5555` 让 adbd 监听 TCP，`adb connect ip:5555` 连接；Android 11+ 支持无线调试配对。**【官方】** [developer.android.google.cn/tools/adb](https://developer.android.google.cn/tools/adb)

| 方案 | 可行性 | 说明 |
|---|---|---|
| **TCP/IP（推荐）** | 高 | arm-emu 只需提供 guest 网络栈 + 用户态 NIC（NAT/端口转发，把宿主某端口映射到 guest 5555）；guest 内 `setprop service.adb.tcp.port 5555 && stop/start adbd`。scrcpy 也可直接走该 TCP。**【推断】** |
| **USB gadget** | 低（阶段一） | 需模拟 USB OTG 控制器 + configfs/functionfs 语义 + adbd 的 gadget 配置，工作量远大于 TCP；仅在「要模拟真实 USB 连接行为」时才值得。**【推断】** |
| **串口/专用通道** | 不可行 | adb 协议基于 TCP，不能直接架在 UART 上。**【推断】** |

**验证命令**：`adb devices -l`、`adb shell getprop ro.build.version.sdk`、`adb connect 127.0.0.1:5555`。

---

## 5. 性能度量方法

### 5.1 解释器 insn/s

- **定义**：guest 执行的 ARM64 指令数 ÷ 墙上时间。在 arm-emu 内内置执行计数器（按 EL、按模式分类），经 MMIO/UART/semihosting 导出；或跑一条已知指令数的确定性程序反推。
- **对照**：同机跑 QEMU-TCG（`qemu-system-aarch64 -accel tcg`）执行同一 arm64 二进制作为参照系；Google 官方对无 hypervisor 的软件翻译评价为「block by block … can be quite slow」。**【官方】** emulator-acceleration 页
- **经验量级**：TCG 约为原生 ARM 的 1/4 左右（**【二级】** 博客说法，未经本次实测证实），arm-emu 解释器预期更低；因此**目标值须以本机实测校准，不可直接引用**。**【推断】**

### 5.2 TB/JIT 后的速度

- 若引入翻译块缓存/JIT（项目 A 线暂缓），度量同一工作负载「解释执行 vs TB 缓存 vs JIT」三档；报告几何均值与冷热启动分段。**【推断】**
- 参考方法：固定 benchmark 二进制 + 固定输入，取中位数与 P95，禁用频率缩放（宿主 `cpupower`/固定 governor，若权限不足则记录 `/proc/cpuinfo` 频率并在报告中声明）。**【推断】**

### 5.3 内存开销

- 宿主侧：`/usr/bin/time -v`、`/proc/<pid>/status` 的 `VmRSS/VmHWM`；guest 侧：`adb shell dumpsys meminfo`、`/proc/meminfo`。**【推断】**
- 关注点：解释器代码缓存、TB/JIT 缓存、帧缓冲（4MB@1080p RGBX）、dma-buf/gralloc 池、Android 系统基线。

### 5.4 与 QEMU-TCG / 真机的对比 benchmark

| 对象 | 方法 | 备注 |
|---|---|---|
| **QEMU-TCG** | 同机、同 guest rootfs/benchmark 二进制，`qemu-system-aarch64 -accel tcg` vs arm-emu | 最直接、可复现的对照组；本环境若无 qemu 包则退化为「参考文档数据」**【推断】** |
| **真机（树莓派/手机）** | 同一 arm64 benchmark（CoreMark/sysbench/vkcube 等），同版本、同编译参数；记录芯片型号、频率、核数 | 真机是「真机级」的唯一裁判；没有真机时不得宣称真机级。**【推断】** |
| **Android 侧** | 用 `adb shell am start -W` 计时 App 冷启动；`dumpsys gfxinfo <pkg> framestats` 取帧间隔与 jank 比例；`dumpsys SurfaceFlinger --latency <layer>` | 这些才是可对拍的移动端指标。**【官方工具，推断用法】** |

### 5.5 Geekbench / 安兔兔是否可用

- **Geekbench**：能安装运行，但其分数混合了「ARM64 翻译开销 + 软件渲染」，与真机不可比；Primate Labs 近版本已加入模拟器/BOT 检测与 Android 硬件识别改进（**【官方产品页】** primatelabs.com，**【二级】** 转述）。**结论：不作验收指标，只作回归参考。** **【推断】**
- **安兔兔**：含模拟器检测与厂商 GPU/编解码校验，在无 GPU/无真实 sensor 的模拟环境大概率判为无效或低分。**【推断】**
- **替代**：用第 5.4 节的自选 benchmark + 帧统计 + 功能一致性。**【推断】**

---

## 6. 产出 1：桌面显示最小路径建议

**里程碑路线（每步都有可实测的验收动作）**

| 阶段 | 内容 | 依赖清单 | 验收动作 | 工作量级**【推断】** |
|---|---|---|---|---|
| **D0** | headless 引导 Android（无显示输出） | Linux 内核 + initramfs/rootfs + adb(TCP) | `adb shell getprop` 有响应 | 已有基础 |
| **D1** | DIY Framebuffer 设备 + guest 显示驱动 + dummy HWC(client-only) + Gralloc 退化实现 + SwiftShader GLES | 内核 fbdev/DRM、Mesa SwiftShader、gralloc HAL、hwcomposer HAL | guest 内 `dumpsys SurfaceFlinger` 出现主显示；宿主机窗口出现桌面画面（可由 arm-emu 自己读帧缓冲渲染） | 2~6 人周 |
| **D2** | 分辨率/格式协商 + 双缓冲/三缓冲 + VSync 注入 | 同上 + 定时器中断已有 | `dumpsys SurfaceFlinger --latency` 有稳定帧间隔 | 1~2 人周 |
| **D3** | scrcpy 抓帧/录屏（演示与验收留痕） | adb + guest MediaCodec/编码器 + scrcpy server | `scrcpy --new-display=1920x1080 --record=file.mp4` 出画 | 几天（依赖 D1/D2） |
| **D4**（可选） | virtio-gpu 2D scanout（替代 DIY FB，获动态分辨率/多显） | PCI virtio + `SET_SCANOUT`/`TRANSFER_TO_HOST_2D`/`RESOURCE_FLUSH` | guest `/dev/dri/card0` + modetest | 1~2 人月 |
| **D5**（可选） | venus（Vulkan 加速）/ VirGL（GLES 加速） | virtio-gpu + virglrenderer + Lavapipe(host) | `vulkaninfo`/`vkcube` 在 guest 内运行 | 季度级 |

**关键依赖清单（D1）**：① 帧缓冲 MMIO 设备模型；② guest 显示驱动（fbdev 或简单 DRM）；③ Gralloc HAL（退化到 mmap/ashmem）；④ HWComposer HAL（client-only dummy）；⑤ SurfaceFlinger 主显示绑定；⑥ Mesa SwiftShader（GLES/Vulkan）；⑦ 宿主窗口读取（SDL/X11/终端皆可）。**【推断】**

---

## 7. 产出 2：性能指标定义表

> 阈值均为**建议初值**，须在本机首次实测后校准；未给出实测基线的项目标 N/A。测量命令尽量可直接复制。

| 指标 | 测量方法 | 当前基线 | 目标阈值（建议） | 验收命令 |
|---|---|---|---|---|
| 解释器吞吐 insn/s | arm-emu 内计数器 ÷ 墙上时间（固定 benchmark，取中位数） | **N/A** | ≥ 80M insn/s（单核，待校准）**【推断】** | `./build/armemu bench tools/bench/insn_loop.bin`（需在 arm-emu 增加 bench 子命令）**【推断】** |
| TB/JIT 相对加速 | 同一负载 解释 vs TB缓存 vs JIT 耗时比 | **N/A**（A 线暂缓） | TB ≥ 2× 解释；JIT ≥ 3× 解释 **【推断】** | 内置 `--mode interpret|tb|jit` + `hyperfine` **【推断】** |
| 宿主内存开销 | `/usr/bin/time -v`、`/proc/<pid>/status` VmHWM | **N/A** | 空闲 Android 桌面 ≤ 1.5GiB RSS（4vCPU 宿主）**【推断】** | `/usr/bin/time -v ./build/armemu run ...` |
| guest 内存 | `dumpsys meminfo` / `/proc/meminfo` | **N/A** | 系统空闲 ≤ 600MiB **【推断】** | `adb shell cat /proc/meminfo` |
| 冷启动到 Launcher | `boot_progress_*` 事件时间差 / `am start -W` 补启 Launcher | **N/A** | ≤ 120s（软件渲染下）**【推断】** | `adb logcat -d -b events \| grep boot_progress_enable_screen` **【推断】** |
| 帧率/卡顿 | `dumpsys gfxinfo <pkg> framestats`、`dumpsys SurfaceFlinger --latency` | **N/A** | 静止桌面 ≥ 30fps 且 jank 帧 < 20%；滚动/动画不追求 60fps **【推断】** | `adb shell dumpsys gfxinfo com.android.launcher3 framestats` **【推断】** |
| 功能一致性 | 固定 APK 列表 + 截图哈希比对（与真机/模拟器参照） | **N/A** | 关键用例 100% 通过，像素 diff < 1%（同分辨率）**【推断】** | `adb exec-out screencap -p > shot.png` + 脚本比对 **【推断】** |
| 真机相对性能 | 同 benchmark（sysbench/CoreMark/vkcube）双机对拍 | **N/A** | CPU 类 ≥ 真机的 25%；GLES 类 ≥ 真机 10%（软件渲染天花板）**【推断】** | `sysbench cpu --threads=4 run` 双端同参 **【推断】** |
| adb 可用性 | `adb devices`、shell 往返时延 | **N/A** | `adb shell echo ok` 往返 p50 ≤ 100ms **【推断】** | `adb shell echo ok` |
| 图形后端 | `dumpsys SurfaceFlinger`、`getprop ro.hardware.egl`、`vulkaninfo` | **N/A** | `ro.hardware.egl=swiftshader`（或 mesa）；无 GPU 报错 | `adb shell getprop ro.hardware.egl` |

---

## 8. 产出 3：结论——图形是否需要真实 GPU？

**不需要。** 分三层回答：

1. **2D 桌面（本项目的「显示桌面」目标）**：SwiftShader / LLVMpipe 等 CPU 软件光栅化足以驱动 Launcher、设置、浏览器等常规 UI；Android 官方模拟器自身就提供 `-gpu swiftshader`、`-gpu lavapipe` 两种纯软件模式，属于被官方文档背书的成熟路径。**【官方】**
2. **3D/游戏/GPU 计算**：软件后端可用但慢（lavapipe 光追演示 1FPS 级别），此时需要「加速」，但加速源可以是 **virtio-gpu(VirGL/venus) + 宿主机 lavapipe**——即**不需要宿主机真实 GPU** 也能获得远超纯 CPU 解释执行的图形吞吐；只有对标真机 3D 游戏体验时才需要宿主 GPU 或 GPU 直通。**【官方+推断】**
3. **最小可行方案**：`DIY Framebuffer + SwiftShader(GLES/Vulkan) + dummy HWC(client composition) + Gralloc 退化实现 + adb(TCP) + 宿主机窗口/scrcpy 抓帧`。这套方案每一个环节都不依赖真实 GPU，且都能在本机复现实测，符合项目「理论能跑不算完成」的纪律。**【推断】**

**对「真机级」的最终定义建议**：真机级 ≠ 跑分接近真机，而是同时满足——
① **功能一致**：真实 Android 能跑的 App/用例在 arm-emu 上行为一致（截图/日志可对拍）；
② **性能可解释**：自选 benchmark 相对真机的比值公开、可复现，且瓶颈归因清楚（解释器 / 设备模型 / 软件渲染）；
③ **体验下限可量化**：桌面可交互（≥30fps、jank<20%、冷启动≤120s）。
达不到①时，不得使用「真机级」表述；达不到②时，只能表述为「功能等效，性能待优化」。**【推断】**

---

## 9. 来源清单（含日期）

1. **【官方】** AOSP 图形总览：SurfaceFlinger/HWC/BufferQueue/Gralloc 职责。<https://source.android.google.cn/docs/core/graphics>（访问 2026-12-13）
2. **【官方】** AOSP BufferQueue 与 Gralloc（句柄传递、usage flag、HIDL 接口）。<https://source.android.google.cn/docs/core/graphics/arch-bq-gralloc>（访问 2026-12-13）
3. **【官方】** AOSP Vulkan 架构（loader/驱动/BufferQueue 扩展）。<https://source.android.google.cn/docs/core/graphics/arch-vulkan>（访问 2026-12-13）
4. **【官方】** Android Emulator 硬件加速页：`-gpu auto|host|software|lavapipe|swiftshader|swangle`；无 hypervisor 时逐块翻译很慢；旧模式弃用表。<https://developer.android.google.cn/studio/run/emulator-acceleration>（访问 2026-12-13）
5. **【官方】** Mesa LLVMpipe 文档（软件光栅化、LLVM JIT、多线程至多 32、Android 构建）。<https://docs.mesa3d.org/drivers/llvmpipe.html>（访问 2026-12-13）
6. **【官方】** Mesa VirGL 文档（QEMU 内虚拟 3D GPU、Gallium TGSI、宿主机 OpenGL 渲染）。<https://docs.mesa3d.org/drivers/virgl.html>（访问 2026-12-13）
7. **【官方】** Mesa Venus 文档（Android 平台要求 dma_buf 等扩展、guest 内核 ≥5.16、受测 host 驱动含 Lavapipe ≥22.1、QEMU/crosvm/Cuttlefish 用法）。<https://docs.mesa3d.org/drivers/venus.html>（访问 2026-12-13）
8. **【官方】** OASIS Virtual I/O Device (VIRTIO) Version 1.3（2023-10-06），§5.7 GPU Device、§5.7.7 VGA Compatibility、Device ID 16。<https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html>（访问 2026-12-13）
9. **【官方】** scrcpy README v5.1（USB/TCP/IP、API 21+、30~120fps、延迟 35~70ms、`--new-display`、录制、HID）。<https://raw.githubusercontent.com/Genymobile/scrcpy/master/README.md>（访问 2026-12-13）
10. **【官方】** scrcpy Virtual display 文档（`--new-display`、flex display、系统装饰、退出销毁策略）。<https://raw.githubusercontent.com/Genymobile/scrcpy/master/doc/virtual-display.md>（访问 2026-12-13）
11. **【官方】** Android adb 官方文档（5037/5554-5555 端口对、`adb tcpip 5555`、无线调试）。<https://developer.android.google.cn/tools/adb>（访问 2026-12-13）
12. **【官方/二级】** Primate Labs 产品页（Geekbench 7、6.6 起加入检测与硬件识别改进）。<https://www.primatelabs.com/>（访问 2026-12-13；细节转述自 **【二级】** 页面）
13. **【二级】** 腾讯云开发者社区：Mesa lavapipe Vulkan 光追演示约 1FPS。<https://cloud.tencent.com/developer/news/1325209>（访问 2026-12-13）
14. **【二级】** CSDN/博客：QEMU TCG 约为原生 1/4 性能的说法（未实测证实）。<https://blog.csdn.net/weixin_31776191/article/details/166970571>（访问 2026-12-13）

> 未能获取的官方页面：`source.android.com/docs/core/connect/adb`（404）、`wiki.qemu.org`（反爬验证拦截）、`docs.mesa3d.org/drivers/lavapipe.html`（404，正确路径已在第 5 条）。涉及这些主题的内容均已改用可访问的官方镜像/一手仓库，或在文中标注为推断。**【事实】**

---

## 10. 风险与后续动作

1. **SwiftShader 在 guest 内的构建/加载**是 D1 最大不确定项：需交叉编译或复用 AOSP 预编译产物；建议先在 x86 容器里用 redroid 镜像验证 SwiftShader 路径，再移植到 arm-emu guest。**【推断】**
2. **Android 对纯 fbdev 的容忍度**随版本上升而下降；若目标 Android 版本较新，D1 可能需直接上「简单 DRM 驱动 + `kms`**」形态。**【推断】**
3. **软件渲染下的帧率目标不要定 60fps**：应先保证「可交互 + 可复现」，再谈提升。**【推断】**
4. **性能对拍必须有真机**：建议在 D1 之后尽快采购/借用一台树莓派 4/5 或旧 Pixel，建立同 benchmark 的基线，否则第 7 节的「真机相对性能」一行永远是 N/A。**【推断】**
5. **验收留痕**：所有指标跑分输出重定向到 `build/` 下日志（遵循项目稳定分析工作流），报告中附命令与原始数字，禁止只报汇总。**【项目纪律】**
