# arm-emu 引导真实 Android 内核 + Android 用户态：技术前提与缺口评估

> 调研日期：2026-12-13（UTC）。方法：web_search / web_fetch 直读 source.android.com(google.cn) 官方文档、
> QEMU 官方文档与源码、Linux mainline 源码镜像（raw.githubusercontent / api.github.com）。
> 标注约定：**事实**＝有权威 URL 直接支撑；**推断**＝基于多源归纳，未获单一权威原文；
> **未核验**＝未能直读一手文件（如 android.googlesource.com 多次抓取被中止）。
> 输出限容，只列与 arm-emu L4 直接相关项。

---

## 0. 结论摘要（TL;DR）

1. **mainline kernel.org 不能直接当 GSI 内核**：mainline master 的 binder 只剩 Rust 驱动
   （`CONFIG_ANDROID_BINDER_IPC_RUST`），C binder 已于 2026-09-17 被删除；ashmem 早在 2022-03-15
   从 mainline staging 移除。Android 必须使用 ACK/GKI 分支（android13-5.15 … android17-6.18）。
2. **「mainline 内核 + GSI userland」无法单独启动**：GSI 只是 `system.img`（纯 AOSP），不含 vendor
   HAL/内核模块；必须自带一个类 Cuttlefish 的 device/vendor（VINTF manifest + 最小 HAL +
   vendor_boot/init_boot/super 布局），或先在 Android 12 及以下的 ramdisk 布局上验证。
3. **arm-emu 现有地址映射存在硬冲突**：SP804 放在 `0x0A00_0000`，而 QEMU virt 的
   `VIRT_MMIO`（virtio-mmio transport）基址正是 `0x0a000000`，每槽 `0x200`。上 Android/virtio
   前必须迁移或删除 SP804（Linux/Android 用 ARM arch timer，SP804 非必需）。
4. **AVB/dm-verity 在自建 bootloader 场景不是拦路虎**：完全可以不做验证；真正的门槛是
   分区内容、first-stage init 装载与 vendor HAL/VINTF 匹配。
5. **推荐路径**：L4a = mainline/Debian 6.1 内核 + 精简 rootfs 到 shell + virtio-net + adbd over TCP；
   L4b = ACK 内核 + GSI（`system.img`）+ 自建 device/vendor。逐环前提见 §7。

---

## 1. 内核侧现状：mainline vs ACK/GKI

### 1.1 mainline（kernel.org / torvalds/linux master）

| 项目 | 现状 | 来源（事实） |
|---|---|---|
| binder | `drivers/android/Kconfig` 仅有 `ANDROID_BINDER_IPC_RUST`（`depends on MMU NET RUST`）；C 驱动删除提交 `fd2bc059ed46`（2026-09-17，commit message：「binder: rm -f binder.c … dropping the legacy C implementation … in favor of its Rust version」） | https://raw.githubusercontent.com/torvalds/linux/master/drivers/android/Kconfig ；https://api.github.com/repos/torvalds/linux/commits/fd2bc059ed466bdd95347a4f7891d150d94e7de2 |
| ashmem | `drivers/staging/android/ashmem.c` 删除提交 `721412ed3d81`（2022-03-15，「The mainline replacement for ashmem is memfd」）；master 的 `drivers/staging/android/` 目录已不存在（API 404） | https://api.github.com/repos/torvalds/linux/commits?path=drivers/staging/android/ashmem.c&per_page=3 ；contents API 404 |
| virtio-mmio | `CONFIG_VIRTIO_MMIO` = tristate，`depends on HAS_IOMEM && HAS_DMA`，属成熟主线子系统 | https://raw.githubusercontent.com/torvalds/linux/master/drivers/virtio/Kconfig |
| binderfs | mainline 有独立 binderfs（`/sys/fs/binderfs`），Android 12+ 常用 | 同上 Kconfig（binder 目录内含 `rust_binderfs.c`） |
| dma-buf heap / DRM-virtio-gpu / ION | mainline 有 dma-buf heaps 与 `DRM_VIRTIO_GPU`；ION 为 Android 树外/ACK 补丁 | **未核验**（未逐条取证，列入风险 R9） |

**推断**：把 mainline `defconfig` 直接用于 Android 会缺 binder/ashmem（及 ACK 补丁），不可行；
必须用 ACK/GKI 分支或对 mainline 做 Android 配置改造。

### 1.2 ACK / GKI / GSI 版本线

- 术语（事实，https://source.android.google.cn/devices/architecture/kernel/llkd ）：
  ACK = LTS + Android 专用补丁；GKI = ≥5.10 的 aarch64 ACK；`android-mainline` 为主开发分支。
- GKI 发布分支（事实，https://source.android.google.cn/docs/core/architecture/kernel/gki-release-builds）：
  android12-5.10、android13-5.10/5.15、android14-5.15/6.1、android15-6.6、android16-6.12、android17-6.18。
- **给 arm-emu 的选型建议（推断）**：优先 `android14-6.1`（与 arm-emu 已实测的 Debian 6.1 内核同族，
  语义/寄存器经验可复用）；若追求 Android 12 及更早的简单引导（无 init_boot、cmdline 传参），
  可选 `android13-5.15` 对应的 Android 12 GSI。
- **未核验**：`gki_defconfig` / `android-base.config` 具体选项（android.googlesource.com 抓取被中止），
  落地前需在能联网的宿主上 `repo init -u https://android.googlesource.com/kernel/manifest` 拉取核对。

---

## 2. Android 引导协议逐环前提

### 2.1 boot image header v0–v4（事实，https://source.android.google.cn/devices/bootloader/boot-image-header）

- v0/v1/v2：含 `kernel_addr/ramdisk_addr`、v2 增 `dtb_size + dtb_addr`；v1/v2 支持 recovery DTBO/ACPIO。
- v3（Android 11）：删除 second-stage、recovery 段、**DTB 字段**；DTB 移入 `vendor_boot`；
  GKI 架构下 boot 只含 GKI 组件（内核 + generic ramdisk）。
- v4（Android 12+）：新增 `signature_size`；GKI 主引导镜像；Android 13 允许 v3/v4，且 GKI 设备
  `os_version` 必须为 0，版本信息改从 AVB properties 读取。
- **arm-emu 含义**：我们的 `core/boot.c` 只解析 Linux `Image`（magic `ARM\x64`）；要引导 Android，
  需新增 `ANDROID!` boot header（v3/v4）与 `VNDRBOOT` vendor_boot header 解析、页对齐与段拼装。

### 2.2 vendor_boot / init_boot / generic ramdisk（事实，同上 + generic-boot 页）

- `vendor_boot` v3 = header(2112B) + vendor ramdisk + DTB；v4 = header(2128B) + vendor ramdisk 片段
  + DTB + vendor ramdisk table + **bootconfig**。
- generic ramdisk 必须紧跟 vendor ramdisk 尾部直接拼接（不得页对齐插入空隙），且两者压缩格式一致
  （GKI 用 lz4）；合并后成为 initramfs，generic ramdisk 覆盖 vendor ramdisk。
- **Android 13+**：generic ramdisk 从 boot 移到独立 `init_boot`（header v4），`boot` 只剩 GKI 内核；
  Android 12 及以下的升级设备保留旧布局。
- `aosp_arm64` 只产 GKI（不含 vendor_boot/recovery），**不是完整目标**；完整目标用 `generic_arm64`。

### 2.3 bootconfig（事实，implementing-bootconfig 页）

- Android 12 起 `androidboot.*` 从 kernel cmdline 迁入 bootconfig；内核需 `CONFIG_BOOT_CONFIG`；
  首个支持内核为 12-5.4。bootloader 把 bootconfig 放在 initramfs 末尾（含 `#BOOTCONFIG\n` magic、
  size、checksum）。
- **风险**：若 bootconfig 加载失败且 cmdline 无 `androidboot.*`，设备可能无法启动；Google 明确建议
  渐进式迁移（先并存，再搬迁）。
- 验收现象：`adb logcat | grep bootconfig` → `Load bootconfig: N bytes M nodes`。

### 2.4 DTB / DTBO / ACPI

- DTBO：recovery 的 DT overlay，v1/v2 boot header 携带；v3 不支持 recovery 镜像段。
- ACPI（ACPIO）仅用于 x86 或特殊 ARM 平台；arm-emu 走 DT 路线成本最低，**不要**上 ACPI。

---

## 3. Treble / 分区 / AVB

- **Treble/VINTF**（事实，GSI 页）：GSI 仅支持 Treble（AIDL/HIDL）设备，替换 `system.img` 后用
  VTS/CTS-on-GSI 验证 vendor 接口。系统要求设备已 Treblized。
- **分区**（事实，dynamic_partitions 页）：动态分区用 `super` 逻辑分区承载 `system/system_ext/
  product/vendor` 等；Android 10 起内核不再直接挂载逻辑分区，改由 first-stage init 处理。
  Android 13+ 强制 `system_dlkm` 分区（gki-partitions 页）。
- **AVB/dm-verity 可否关闭**（事实 + 推断）：
  - dm-verity 仅在 fstab 带 `verify` flag 且存在 verity metadata 时生效；
  - AVB 由 bootloader 侧 libavb 验证，arm-emu 的「bootloader」就是模拟器本体，**可直接不做验证**；
  - GSI 刷机文档：仅需解锁设备，`fastboot --disable-verification flash vbmeta` 可选。
  - 推断：模拟器内最省事做法是构建期 `BOARD_AVB_ENABLE := false` 且 fstab 不加 `verify`，
    并用 loop/virtio-blk 上的 ext4 代替真实 super 分区（避开 lpmake/lpunpack）。

---

## 4. 最小系统构成：需要什么驱动

分层：内核（ACK/GKI）→ init/ramdisk（generic + vendor）→ vendor HAL（binder/ashmem 之外还有
graphics/audio/network 等）→ framework。

| 层 | 必需项 | 说明 |
|---|---|---|
| 内核 | PL011 UART、GICv2/v3、ARM arch timer | arm-emu 已有；Android GKI 默认面向 GICv3，GICv2 需验证 |
| 内核 | binder + binderfs + `binder,hwbinder,vndbinder` | Android 全栈 IPC 基础，servicemanager/zygote 依赖 |
| 内核 | ashmem **或** memfd（`androidboot.use_memfd=1`） | mainline ≥5.18 无 ashmem；Android 13+ 倾向 memfd |
| 内核 | virtio-mmio + virtio-net/blk（/console） | 存储与网络唯一现实路径；QEMU/Cuttlefish 均以 virtio 为准 |
| 内核 | EXT4、`CONFIG_DM_*`（若用 dm-linear/dm-verity）、OverlayFS、cgroup v2、SELinux、seccomp | Android init/framework 强依赖 |
| 内核/用户态 | dma-buf heaps、DRM（virtio-gpu）或 fbdev | gralloc/hwc 是 **userspace HAL**，不是内核驱动；缺显示可能 SurfaceFlinger 崩溃 |
| 用户态 | VINTF manifest/compatibility matrix、至少最小 HAL（composer/gralloc 等） | GSI 不含 vendor，必须自建 device |

**结论**：「mainline 内核 + GSI userland」≠ 可启动；GSI 必须配 vendor 实现。Cuttlefish
（`aosp_cf_arm64_only_phone-userdebug`，支持 GSI 分支）是唯一官方可复制的「通用 ARM64 整机」参照
（事实，https://source.android.google.cn/docs/devices/cuttlefish/get-started）。

---

## 5. arm `virt` 机型 vs 自建设备树；arm-emu 当前差距

### 5.1 QEMU virt 官方地址映射（事实，qemu hw/arm/virt.c `base_memmap`）

```
VIRT_FLASH   0x00000000 (128MB)      VIRT_GIC_DIST 0x08000000  VIRT_UART0 0x09000000
VIRT_GIC_CPU 0x08010000              VIRT_RTC      0x09010000  VIRT_FW_CFG 0x09020000
VIRT_GPIO    0x09030000              VIRT_MMIO     0x0a000000（每槽 0x200，最多 32 个）
VIRT_PLATFORM_BUS 0x0c000000         VIRT_PCIE_MMIO 0x10000000  RAM 起于 0x40000000
```

- **没有 SP804**。virtio transport IRQ 从 SPI 16 起（`a15irqmap[VIRT_MMIO]=16`）。
- QEMU 会为 PL011 生成 `/apb-pclk` fixed-clock（24MHz）——这正是 arm-emu r29 踩过的坑。

### 5.2 arm-emu 现状与冲突（本地代码证据）

- `core/machine.c`：UART `0x09000000`、GICD `0x08000000`、GICC `0x08010000`、SP804 `0x0A000000/0x100`。
- `tools/mkdtb.py`：`/memory` 基址 `0x40000000`、`/chosen(bootargs,rng-seed,stdout-path,linux,initrd-*)`、
  `/cpus/cpu@0`（spin-table）、`/soc/uart0(clocks=apb_pclk)`、`/soc/timer@0a000000`、`/timer(arm,armv8-timer)`、
  `/soc/intc(GICv2)`。
- **硬冲突**：SP804 `0x0A00_0000` 与 `VIRT_MMIO` 首槽完全重叠。上 virtio 前必须迁走（如
  `0x0A00_4000` 之后）或删除；Linux/Android 用 arch timer，SP804 只服务早期裸机测试。
- 其他缺口：无 RTC/fw_cfg/GPIO/platform-bus、无 virtio、单核、默认 DRAM 仅 64MB
  （`mkdtb.py --mem-mb 64`，Android 至少 1GiB 起）。

### 5.3 Android 对设备树的硬性要求

- 事实（由 Linux binding + 本项目实测归纳，**推断**）：
  `/memory`、`/chosen`（`bootargs`、`stdout-path`、`linux,initrd-start/end`、`rng-seed`）、
  `/cpus`（MPIDR 拓扑）、`arm,armv8-timer` 节点、GIC `interrupt-controller` 节点、
  PL011（`apb_pclk`）为启动最低集。
- 事实（本项目 r20/r29）：缺 `arm,armv8-timer` → panic「Unable to initialise architected timer」；
  缺 `clocks` → pl011 probe 静默 defer、ttyAMA0 不注册。
- binder 与 DT 无关（misc/binderfs 字符设备），**不要**试图用 DT 节点描述 binder。

---

## 6. 替代路径逐环前提：L4a → L4b

### L4a：mainline/Debian 6.1 内核 + 精简 rootfs 到 shell + adb over TCP

| 环 | 前提 | arm-emu 状态 |
|---|---|---|
| 1 | UART TX/RX 中断驱动 | TX（TXRIS）已实现；RX FIFO/RXIM 已实现（machine.c） |
| 2 | MMU/PTE 权限、异常模型 | 已有（EL0 缺页、AP[1] 语义闭环） |
| 3 | DTB：chosen/initrd/rng-seed/apb_pclk/arch timer | 已有 |
| 4 | initramfs 装载（boot.c 运行期回填 initrd 地址） | 已有占位，r26 在用 |
| 5 | virtio-mmio 设备模型 + Linux `CONFIG_VIRTIO_MMIO` probe | **缺**（且与 SP804 地址冲突待解） |
| 6 | 存储/网络后端：virtio-blk + virtio-net（或 9p/hostfs 过渡） | **缺** |
| 7 | adb over TCP：需 adbd（Bionic）或独立移植版；最小验收可用串口 shell 替代 | **缺** |
| 8 | RAM ≥ 512MB–1GB | 需扩容（现 64MB 默认） |

### L4b：ACK 内核 + GSI userland

| 环 | 前提 |
|---|---|
| 1 | 选定 ACK 分支（建议 `android14-6.1`）与 config（binder/binderfs/ashmem-or-memfd/virtio/ext4/dm/selinux/cgroup） |
| 2 | boot 协议解析：`ANDROID!` v3/v4、`VNDRBOOT` v3/v4、`init_boot`（Android 13+） |
| 3 | bootconfig 生成与拼接（vendor_boot 尾 + `#BOOTCONFIG\n` trailer） |
| 4 | 自建 AOSP device（`device/armemu/armemu`）：BoardConfig、fstab、manifest/compatibility-matrix、最小 HAL 骨架；参照 `device/google/cuttlefish` |
| 5 | 分区策略：先用 virtio-blk + loop/ext4（绕开 super/lpmake），后期再做 `super` 动态分区 |
| 6 | 显示：先尝试 headless/最小 composer HAL；否则 SurfaceFlinger 可能崩溃（风险 R5） |
| 7 | 验收：serial + logcat/adb（见 §7-C） |

---

## 7. 额外产出

### A. 引导链路逐环前提清单（内核配置 / DT / 驱动 / 固件）

| # | 环节 | 必需项 | 级别 |
|---|---|---|---|
| 1 |  Boot ROM/装载 | Image/boot.img 头解析、x0=DTB、页对齐、initrd 就位 | 已有（Linux 协议）/需扩展（Android 头） |
| 2 | 内核早期 | PL011、GICv2/v3、arch timer、`/chosen rng-seed`、`apb_pclk` | 已有 |
| 3 | 内核基础 | MMU/缓存、SMP（PSCI 或 spin-table）、时间子系统 | 单核可用；多核待补 |
| 4 | Android IPC | `CONFIG_ANDROID_BINDER_IPC`/`_BINDERFS`（ACK 5.15/6.1 仍有 C binder）；`use_memfd` 过渡 | 需重编内核 |
| 5 | 存储/网络 | `CONFIG_VIRTIO_MMIO` + `VIRTIO_BLK/NET` + EXT4 | 需新建设备模型 |
| 6 | 完整性 | fstab 不加 `verify`；不生成 vbmeta 或 `BOARD_AVB_ENABLE:=false` | 构建侧 |
| 7 | init | generic ramdisk（first-stage init）+ vendor ramdisk（fstab/DLKM）+ bootconfig | 需打包 |
| 8 | vendor | VINTF manifest、HAL 骨架、`/vendor` 挂载 | 需新建 device |
| 9 | framework | servicemanager→zygote→system_server；logcat 可用 | GSI 自带，受 4/7/8 制约 |
| 10 | 图形（可延后） | virtio-gpu/DRM 或 fbdev + composer/gralloc HAL | 风险项 |

### B. arm-emu 需新增的设备模型 / 驱动 stub（分级）

**必须有**
- virtio-mmio transport 框架：`0x0a000000` 起、每槽 0x200、IRQ SPI 16+n；至少 virtio-net/blk/console。
- SP804 迁址（释放 `0x0a000000`）或删除（arch timer 已够）。
- DTB 生成器扩展：`/chosen` 补 `bootconfig`、`reserved-memory`（CMA/dma-buf heap 预留）、多 `memory` 节点、`dma-coherent`。
- boot image 解析器：boot header v3/v4、vendor_boot v3/v4、init_boot、DTB/DTBO 定位。
- 内存扩容到 ≥1GiB（`mkdtb.py`/后备内存同步）。
- （Android SMP）GIC 多 CPU 路由 + PSCI stub/spin-table 多核启动。

**可 stub**
- PSCI（返回 not-supported，靠 spin-table 起多核）、RTC、fw_cfg、GPIO、platform-bus。
- goldfish/ranchu 设备、传感器/电池/音频/摄像头、WiFi/BT 属性。
- `ashmem`（用 memfd 语义 stub 或内核配置切换）。

**可后期**
- virtio-gpu/DRM、virtio-input、virtio-snd、USB gadget（adb 物理口）、vsock、TPM、GICv3/ITS、PCIe。

### C. 「最小可行 L4」定义

- **内核**：ACK `android14-6.1`（首选）或 `android13-5.15`，含 §1.2/§4 配置。
- **rootfs**：Android 14 GSI `system.img`（ext4）+ generic ramdisk（init_boot/boot，含
  `first_stage_ramdisk`）+ 自建最小 vendor（manifest + HAL 骨架）；载体用 virtio-blk 或 initramfs 合并。
- **DT**：QEMU-virt 兼容布局（UART/GIC/arch timer/chosen/virtio-mmio），SP804 移出 `0x0a000000`。
- **验收命令/现象**：
  1. 串口出现 `Linux version 6.1.xx-android14-x`。
  2. `Load bootconfig: N bytes M nodes`（内核 CONFIG_BOOT_CONFIG 生效）。
  3. `init: init first stage started!` 且无 `Cannot open '/dev/console'`。
  4. `/dev/binder`、`/dev/hwbinder`、`/dev/vndbinder` 存在；`ps -A` 可见 `servicemanager`、`zygote`。
  5. `adb connect <ip>:5555` 成功；`adb shell getprop ro.build.type` 返回 `userdebug`。
  6. 无 `Kernel panic`、无 AVB `Verification failed`/`STATE: RED`。
- **L4a 降级判据**（无 Android 时）：串口出现 `Run /init` → shell 提示符 → `ping` 通宿主。
- **注意**：headless 无显示时第 4–5 步可能因 SurfaceFlinger/composer 缺失而失败，届时要么补
  最小 composer HAL，要么以「zygote/system_server 起来 + adb 可用」为 L4-MV 通过线（推断，待实测）。

### D. 风险清单与不确定性

| ID | 风险 | 性质 |
|---|---|---|
| R1 | mainline binder 已 Rust 化（2026-09 删 C 版），GKI/ACK 与 mainline ABI/配置持续漂移 | 事实，影响内核选型 |
| R2 | ashmem 在 mainline ≥5.18 不存在；Android 13+ 依赖 `androidboot.use_memfd=1` 的可用性需逐版核实 | 事实+推断 |
| R3 | GKI 默认面向 GICv3；arm-emu 仅 GICv2、单核，PSCI/SMP 未实现 | 推断 |
| R4 | SP804@0x0A000000 与 VIRT_MMIO 冲突 | 事实（本地代码+QEMU 源码） |
| R5 | 缺 gralloc/hwc/composer 时 SurfaceFlinger 可能崩溃，headless 启动线未定 | 推断 |
| R6 | bootconfig/vendor_boot v4/多 ramdisk 协议复杂；bootconfig 失败且无 cmdline 兜底会无法启动 | 事实 |
| R7 | VINTF/HAL 版本匹配、SELinux enforcing、super 逻辑分区/dm-linear 会增加首启失败面 | 推断 |
| R8 | 默认 DRAM 64MB 远低于 Android 需求 | 事实 |
| R9 | `gki_defconfig`/`android-base.config`、`mkbootimg/include/bootimg/bootimg.h`、external/avb README 未直读核验（googlesource 抓取被中止） | 未核验 |
| R10 | 检索到的「未来」提交（如 2026-09 binder 移除）需以本地可拉取源码/补丁列表复核 | 未核验 |

---

## 8. 主要来源

访问日期均为 2026-12-13。

1. Android boot image header（v0–v4）— https://source.android.google.cn/devices/bootloader/boot-image-header?hl=en
2. Vendor boot partitions — https://source.android.google.cn/docs/core/architecture/bootloader/partitions/vendor-boot-partitions?hl=en
3. Generic boot / GKI boot-img 架构与 init_boot — https://source.android.google.cn/docs/core/architecture/bootloader/partitions/generic-boot?hl=en
4. Implement bootconfig — https://source.android.google.cn/docs/core/architecture/bootloader/implementing-bootconfig?hl=en
5. GKI 项目 — https://source.android.google.cn/docs/core/architecture/kernel/generic-kernel-image?hl=en
6. GKI release builds 分支列表 — https://source.android.google.cn/docs/core/architecture/kernel/gki-release-builds?hl=en
7. 内核概览（ACK/GKI/KMI 术语）— https://source.android.google.cn/devices/architecture/kernel/llkd?hl=zh-cn
8. GSI 配置/差异/刷机（含 `--disable-verification`）— https://source.android.google.cn/docs/setup/build/gsi?hl=en
9. Dynamic partitions — https://source.android.google.cn/docs/core/ota/dynamic_partitions?hl=en
10. system-as-root / dm-verity — https://source.android.google.cn/docs/core/architecture/partitions/system-as-root?hl=en
11. dm-verity — https://source.android.google.cn/docs/security/features/verifiedboot/dm-verity?hl=en
12. Verified boot / AVB — https://source.android.google.cn/docs/security/features/verifiedboot?hl=en ；https://source.android.google.cn/docs/security/features/verifiedboot/avb?hl=en
13. Cuttlefish（arm64 target / GSI 参照）— https://source.android.google.cn/docs/devices/cuttlefish/get-started?hl=en
14. QEMU 'virt' 平台文档 — https://www.qemu.org/docs/master/system/arm/virt.html
15. QEMU virt 源码内存映射 — https://raw.githubusercontent.com/qemu/qemu/master/hw/arm/virt.c
16. mainline binder Kconfig — https://raw.githubusercontent.com/torvalds/linux/master/drivers/android/Kconfig
17. binder C 驱动删除提交 — https://api.github.com/repos/torvalds/linux/commits/fd2bc059ed466bdd95347a4f7891d150d94e7de2
18. ashmem 移除提交 — https://api.github.com/repos/torvalds/linux/commits?path=drivers/staging/android/ashmem.c&per_page=3
19. mainline virtio Kconfig — https://raw.githubusercontent.com/torvalds/linux/master/drivers/virtio/Kconfig
20. 本地证据：`core/machine.c`、`core/boot.c`、`tools/mkdtb.py`、`docs/MILESTONES.md`、`docs/ARCHITECTURE.md`、`README.md`

> 未直读的一手文件（需离线补证）：`kernel/common` 的 `build/kernel/configs/gki_defconfig`、
> `system/tools/mkbootimg/include/bootimg/bootimg.h`、`external/avb/README.md`。

---

## 9. 波11 L4b 实测更新（2026-12-17）

状态与证据见 `docs/android/L4B-STATUS.md`。要点：

1. **实际取到并验证的 ACK 内核**：emulator API34 镜像内 `kernel-ranchu` = gzip → ARM64 Image，版本
   `6.1.23-android14-4-00257-g7e35917775b8-ab9964412`；嵌入 `.config` 证实 binder/binderfs/ashmem 齐备。
   该内核 `CONFIG_CMDLINE="console=ttynull ... bootconfig ..."` 且 **`CMDLINE_FROM_BOOTLOADER=n`**——
   `/chosen/bootargs` 被忽略，引导方必须把 console/earlycon 写进内核内置 cmdline 或另建 GKI。
2. **mainline 不可用结论仍成立**（C binder 已删、ashmem 移出 staging），实测内核确为 ACK。
3. arm-emu 实测发现并修复两个缺陷：**32 位 ADD/SUB 进位标志**（原实现 `res<a` 在 mask 前判进位恒 0，
   ACK `skip_atoi` 的 `cmn w11,#0xb` 因此误判，格式化 "Booting Linux…" 撞 BUG）；
   **ACK/GKI VA_BITS=39 高位 VA 回落映射**（`0xFFFFFFC0_0800_0000` 基址）。
4. **当前阻塞**：ACK 内核进入 `start_kernel` 后停在 `setup_machine_fdt()`——`fixmap_remap_fdt`
   对 boot DTB 校验返回 NULL（内核 log：invalid device tree blob @PA 0x42eb0000 / VA 0x0），
   串口因此从未注册。Debian(VA_BITS=48) 同路径正常；缺口定位在 `create_mapping_noalloc`/页表遍历，
   需带符号 vmlinux 与页表写入探针继续（详见 L4B-STATUS §3）。
