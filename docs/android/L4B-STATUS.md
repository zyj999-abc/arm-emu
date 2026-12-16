# 波11 L4b：Android 引导准备 — 状态与证据

> 日期：2026-12-17。HEAD=06bfb15。执行者：arm-emu 实现工程师。
> 口径：**事实**＝当次命令输出/日志/文件一手证据；**推断**＝多源归纳；**未核验**＝未完成实测。
> 本文件与 `docs/research/android-boot.md` 配套；调研前提见该文。

---

## 0. TL;DR

| 里程碑 | 状态 | 一句话 |
|---|---|---|
| L4b-1 产物齐备并可解析/装载 | **PASS** | boot v4 / init_boot v4 / vendor_boot v4 / bootconfig 打包-解包双向自检；C 侧解析+装载单测 `ANDROID BOOTIMG PASS` |
| L4b-2 真实 Android 内核启动到串口 | **PARTIAL/BLOCKED** | ACK `android14-6.1`（`6.1.23-android14-4-00257`）真实 Image 已执行进入 `start_kernel`，日志缓冲出现 "Booting Linux…/linux_banner"；在 `setup_machine_fdt` 的 DTB fixmap 校验处死循环（`fixmap_remap_fdt` 返回 NULL），串口从未注册 |
| L4b-3 init/早期用户态 | **NOT STARTED** | 依赖 L4b-2 打通；且 GSI 无 vendor/HAL，需另建 device/vendor |

本波顺带修复了两个真实模拟器缺陷（见 §5）：32 位 ADD/SUB 进位标志、ACK/GKI 高位内核 VA 回落映射。

---

## 1. 可获取性探测（事实）

网络环境：x86_64 容器，无 root/KVM/Docker。所有 curl 均为当次实测。

| # | 来源 | URL | 体积 | 许可 | 可达性 |
|---|---|---|---|---|---|
| S1 | AOSP GSI Android 14 arm64 (udc) | `https://dl.google.com/developers/android/udc/images/gsi/aosp_arm64-exp-UQ1A.231205.015-11084887-e291b838.zip` | 935,880,656 B | AOSP(Apache-2.0 为主) | **可达**（HTTP 200，7.8MB/s） |
| S1' | 同路径镜像 | `https://googledownloads.cn/developers/android/udc/images/gsi/...` | 同上 | 同上 | **可达**（Google 下载国内镜像） |
| S2 | Android emulator sysimg arm64 API34 r11（含 ACK `kernel-ranchu`） | `https://dl.google.com/android/repository/sys-img/google_apis/arm64-v8a-34_r11.zip` | 1,588,261,013 B | Android SDK Terms | **可达**（HTTP 200，62MB/s） |
| S3 | Android CI 分支元数据 | `https://ci.android.com/builds/branches.json`、`/builds/branch/<b>/last-build-id` | KB 级 | — | **可达**；`aosp_kernel-common-android14-6.1`、`aosp-android14-gsi` 均存在 |
| S3' | Android CI 构建产物下载 | `/artifact/build/<bid>/<target>/latest/<name>` | — | — | **不可公开下载**（404/401，需 OAuth） |
| S4 | GitHub raw / api | `raw.githubusercontent.com`、`api.github.com` | KB 级 | — | 间歇可达；api 后续触发匿名速率限制 |
| S5 | TUNA / USTC 镜像站 | 首页 HTTP 200 | — | — | 可达，但无 GSI/ACK 二进制分发 |
| S6 | android.googlesource.com gitiles 具体路径 | `?format=TEXT` | — | — | **超时**（≥60s）；无法直读源码 |

**ACK 内核选型结果**：采用 S2 中 emulator API34 的 `kernel-ranchu`，gzip 解压后为 ARM64 Image，版本串
`Linux version 6.1.23-android14-4-00257-g7e35917775b8-ab9964412`（`android14-4` 子分支，属 ACK android14-6.1 线），
且嵌入 config 证实 `CONFIG_ANDROID_BINDER_IPC=y / CONFIG_ANDROID_BINDERFS=y / CONFIG_ASHMEM=y`——满足 GSI 的内核侧前提。
备选 `android13-5.15` 未取（先打通 android14 线）。

### 资产落盘（均在 .gitignore 覆盖范围内）

```
tools/assets/gsi-aosp_arm64-udc-UQ1A.231205.015.zip     935,880,656
tools/assets/sysimg-google_apis-arm64-v8a-34_r11.zip   1,588,261,013
build/assets/kernel-ranchu                                12,784,248   (gzip)
build/assets/kernel-ack.img                               31,545,856   (解压后 Image)
build/assets/ramdisk.img                                   1,791,633   (lz4-legacy cpio)
build/android/generic.cpio.gz                              1,547,408
```
新增资产合计约 **2.5GiB**（预算 ~4GiB 内）。

---

## 2. 工具链完成度（L4b-1）

代码：
- `tools/android/bootimg.py` — boot v0–v4 / vendor_boot v3,v4 / init_boot v4 结构定义（对齐 AOSP `bootimg.h`）、pack/unpack/info/selftest；bootconfig footer 生成与剥离；vendor||generic ramdisk 组合语义。
- `tools/android/ramdisk.py` — gzip / **LZ4 legacy**（Android ramdisk 常用 `lz4 -l`，magic `0x184C2102`）解码、cpio newc 解析/打包。
- `tools/android/simg2raw.py` — Android sparse image（system.img/vendor.img）→ raw ext4。
- `tools/android/make_android_boot.sh` — 一键组装 boot/init_boot/vendor_boot 三件套。
- `core/boot.c` + `core/arm64.h` — `armemu_android_parse()`、`armemu_boot_android_setup()`；按 generic boot 协议装载内核+DTB+组合 initramfs，并回填 `/chosen/linux,initrd-*`。
- `cli/main.go` — `armemu androidboot <boot.img> [--vendor-boot ..] [--init-boot ..]`。
- `tests/test_bootimg.c` — C 侧合成镜像端到端验收。

验收（当次命令）：
```
python3 tools/android/bootimg.py selftest        -> SELFTEST PASS
make android_check                              -> ANDROID BOOTIMG PASS (kernel=512 vendor_rd=22 generic_rd=23 bc=30)
./build/armemu androidboot build/android/script-out/boot.img \
    --vendor-boot ... --init-boot ...            -> 正常解析并装载（entry=0x41afac10）
```
关键语义实现说明（推断以 AOSP/Magisk 打包器为准）：多 vendor ramdisk 段**顺序拼接不插页对齐空隙**
（避免内核 cpio 解包遇到 padding 垃圾）；`bootconfig` footer = `size(le32,含padding) + checksum(le32,
对文本逐字节求和) + "#BOOTCONFIG\n"`，与 Linux `include/linux/bootconfig.h` 一致。

---

## 3. 最小引导实验

### L4b-1 PASS
证据：§2 三条命令输出；C 测试断言段偏移、`vendor||generic` 无空隙、bootconfig size/checksum/magic 一致。

### L4b-2 PARTIAL/BLOCKED（真实 ACK 内核）
复现：
```
python3 tools/android/bootimg.py pack-boot --kernel build/android/kernel-ack-cmdline.img -o build/android/boot-cmdline.img
./build/armemu androidboot build/android/boot-cmdline.img \
    --vendor-boot build/android/vendor_boot.img --init-boot build/android/init_boot.img --max 20000000
# build/l4b-boot-6.log：rc=1 err=0，无串口输出
```
诊断（`tools/diag_android_boot.c`）：内核已执行到 `start_kernel`，printk 环形缓冲可见
```
[0.000000] Booting Linux on physical CPU 0x0000000000 [0x410fd080]
[0.000000] Linux version 6.1.23-android14-4-00257-g7e35917775b8-ab9964412 ...
Error: invalid device tree blob at physical address 0x0000000042eb0000
       (virtual address 0x0000000000000000). The dtb must be 8-byte aligned and
       must not exceed 2 MB in size. Please check your bootloader.
```
对应 `arch/arm64/kernel/setup.c::setup_machine_fdt()` 的失败分支（`fixmap_remap_fdt` 返回 NULL 时
`while(true) cpu_relax();`，即 PC 停在的 `yield;b .`）。

补充事实：该 ACK 内核内嵌 `.config`（Image 内 `IKCFG_ST/IKCFG_ED` gzip 段）显示
`CONFIG_CMDLINE="console=ttynull ... bootconfig ..."` 且 **`# CONFIG_CMDLINE_FROM_BOOTLOADER is not set`**，
故 `/chosen/bootargs` 被忽略——这是我们额外把 console/earlycon/nokaslr 直接补进 Image 内置 cmdline 的原因；
即便如此仍未越过 DTB fixmap 闸门。

阻塞定位（推断）：Debian 6.1（VA_BITS=48）在同一模拟器上 fixmap/串口正常（§6），ACK 为
`CONFIG_ARM64_VA_BITS=39` + `CONFIG_KASAN_HW_TAGS` + `CONFIG_RANDOMIZE_BASE`。故障点在
`create_mapping_noalloc(fixmap VA)` 或随后的 PUD/PMD 块描述符遍历未命中。下一步建议：
① 探针记录 `__primary_switched`→`early_fdt_map`→`fixmap_remap_fdt` 期间对 swapper 页表的写入，
对照 guest 实际 PTE；② 用带符号 vmlinux/System.map（需从能访问 CI 产物的宿主取回）；
③ 换 `CONFIG_CMDLINE_FROM_BOOTLOADER=y` 的 GKI 构建比对。

### L4b-3 NOT STARTED
依赖 L4b-2。且 GSI 仅 `system.img`，Android 14 还需自建 vendor/HAL/VINTF（见 android-boot.md §4/§6），
本波未完成 device/vendor 构建，不做「已引导 Android」表述。

已完成 L4b-3 素材核验（事实）：GSI zip 内 `system.img` 为**raw ext4**（非 sparse，`simg2raw.py` passthrough 验证），
`debugfs -R "stat /system/bin/init"` 实测：
```
Inode: 375  Type: regular  Mode: 0755  Size: 2770616   （/system/bin/init）
根目录含 apex/ bin(->system/bin) etc/ init  init.environ.rc  linkerconfig …
```
即 Android 用户态二进制齐备；只差内核侧 fixmap 闸门与挂载/挂载点方案（initramfs 化或 virtio-blk）。
（核验用的 2GiB raw 镜像为派生产物，已删除，资产总量仍约 2.4GiB。）

---

## 4. 来源清单（供网络放开后补齐）

优先级 P0：
1. ACK `android14-6.1` 预编译 Image：Android CI 分支 `aosp_kernel-common-android14-6.1`，target `kernel_aarch64`
   （last_build_id 可经 `/builds/branch/<b>/last-build-id` 取得；产物下载当前需认证）。
2. GSI `gsi_arm64-user`（S1 同类 URL，codename `udc`/`vic`/`baklava`）；Android 13 兼容可用 `tm`。
3. Cuttlefish 参照产物（若 Google 重新开放 GCS 桶）。

---

## 5. 本波修复的模拟器缺陷（实证）

| 缺陷 | 根因 | 证据 |
|---|---|---|
| 32 位 ADD/SUB 进位标志错误 | `res &= mask` 前用未截断 u64 `res<a` 判进位，32 位溢出进位恒 0；触发 ACK `skip_atoi` 的 `cmn w11,#0xb` 误判，内核格式化 "Booting Linux…" 时撞 `BUG()` | 微测试 `tools/diag_flags.c`：修复前 `x0=0x55`（HI 不成立，错误），修复后 `x0=0xaa`；`tools/diag_skipatoi_min.c`：修复前 `result_i=1 ptr=0x3001`，修复后 `result_i=10 ptr=0x3002('l')`；`make diff`/`check` 不回退 |
| ACK/GKI 高位内核 VA 无回落映射 | 原 `mmu_boot_translate` 只识别 Debian 的 `0xFFFF8000_0800_0000`；ACK VA_BITS=39 链接基址 `0xFFFFFFC0_0800_0000`，`br x8` 跳 stext 后取指失败 | 修复后内核正常执行至 start_kernel（见 §3）；`bug_lookup` 同步增加该基址以识别 WARN/BUG 表项 |

---

## 6. 回归计数（当次）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | **0** | 单元 failures=0；差分 asm 51/51、fpvec 842/842；enc 53/53；fdt 正向20节点+反向3例；memguard failures=0；android_check PASS | `build/l4b-make-check.log` |
| `make diff` | **0** | 51/51 asm；842/842 fpvec | `build/l4b-make-diff.log` |
| `make boottest` | **0** | BOOTTEST PASS；真实 Image PARSE-ONLY PASS | `build/l4b-make-boottest.log` |
| Debian 真核串口回归（2e9 预算，运行至 872M 被时限中止） | — | UART 输出 13,428 字符；含 "Booting Linux"/"Kernel command line: console=ttyAMA0 earlycon=pl011,mmio,0x09000000…" | `build/l4b-debian-regress.log`、`build/l4b-debian-serial.txt` |

结论：本波改动未破坏既有 Debian 路径（check/diff/boottest 全绿）。

---

## 7. 复现手册（网络放开后）

```bash
# 1) 取 GSI（Android 14 arm64）
curl -O https://dl.google.com/developers/android/udc/images/gsi/aosp_arm64-exp-UQ1A.231205.015-11084887-e291b838.zip
# 2) 取带 ACK 内核的 emulator 镜像
curl -O https://dl.google.com/android/repository/sys-img/google_apis/arm64-v8a-34_r11.zip
# 3) 解压内核/ramdisk，重封 gzip cpio
python3 - <<'PY'
import zipfile,gzip
z=zipfile.ZipFile('sysimg-google_apis-arm64-v8a-34_r11.zip')
open('build/assets/kernel-ranchu','wb').write(z.read('arm64-v8a/kernel-ranchu'))
open('build/assets/ramdisk.img','wb').write(z.read('arm64-v8a/ramdisk.img'))
PY
python3 -c "import gzip;open('build/assets/kernel-ack.img','wb').write(gzip.decompress(open('build/assets/kernel-ranchu','rb').read()))"
python3 tools/android/ramdisk.py repack build/assets/ramdisk.img -o build/android/generic.cpio.gz
# 4) 组三件套
make dtb
tools/android/make_android_boot.sh build/assets/kernel-ack.img build/android/generic.cpio.gz build/board.dtb build/android/out
# 5) 引导
./build/armemu androidboot build/android/out/boot.img --vendor-boot build/android/out/vendor_boot.img --init-boot build/android/out/init_boot.img
```
当前阻塞：第 5 步内核停在 §3 的 DTB fixmap 闸门；网络放开主要解决「ACK 预编译产物官方化 + 带符号 vmlinux」，
不直接解除该模拟器缺口。

## 8. 新增/改动文件

```
tools/android/{bootimg.py, ramdisk.py, simg2raw.py, make_android_boot.sh}
core/boot.c, core/arm64.h, core/arm64.c, cli/main.go, tests/test_bootimg.c, Makefile
docs/android/L4B-STATUS.md
诊断（保留作证据）：tools/diag_android_boot.c, diag_skipatoi_min.c, diag_flags.c
```
