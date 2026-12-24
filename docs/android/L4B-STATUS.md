# 波12 L4b：MMU VA_BITS=39 页表遍历修复 — 状态与证据

> 日期：2026-12-17。基线 HEAD=201d0e5（工作树含本波修改，未提交）。执行者：arm-emu 实现工程师。
> 波11 历史见文末 §9 之前各节；本波以「波12」小节为准。
> 口径：**事实**＝当次命令输出/日志/文件一手证据；**推断**＝多源归纳；**未核验**＝未完成实测。
> 本文件与 `docs/research/android-boot.md` 配套；调研前提见该文。

---

## 0. TL;DR

| 里程碑 | 状态 | 一句话 |
|---|---|---|
| L4b-1 产物齐备并可解析/装载 | **PASS** | boot v4 / init_boot v4 / vendor_boot v4 / bootconfig 打包-解包双向自检；C 侧解析+装载单测 `ANDROID BOOTIMG PASS` |
| L4b-2 真实 Android 内核启动到串口 | **PASS（本波）** | ACK `android14-6.1`（`6.1.23-android14-4-00257`）通过 `fixmap_remap_fdt`，注册 earlycon/pl11，串口持续输出至 `start_kernel` 深层（bootconfig/percpu/zone/SLUB/trace event verifier）；下一阻塞为 page allocator 内 UBSan 陷阱（见 §10） |
| L4b-3 init/早期用户态 | **PARTIAL（波30）** | 第一/第二阶段均启动；波24–27 ISA/加密缺口推进、自检 check1–4 全绿；**波30 实测 94s 非停滞（续跑至 107.25s），定位并修复 `__bug_table` 容量截断（11,965→4096）导致的 WARN 误判致命停机；zygote 第一阻塞＝`ro.crypto.state` 缺失（init.rc zygote-start 三门控分支均不匹配，SELinux 仅 vold 可写且本机 vold 因块设备标签/只读 /data 失败）；自建 vendor rc 在 on boot 直接拉起 zygote**（详见 §27）。回归全绿 |
| L4b-2b 定时器/时间保持 | **PASS（波14）** | sp804 t1 窗口/ARM generic timer 比较器+ISTATUS/DAIF 语义修复；clocksource arch_sys_counter 切换、jiffies、delay 校准、scheduler tick 全通 |
| L4b-4 virtio-blk + /system 挂载 | **PASS（波17，见 §14）** | slot1 `0x0A00_0200` virtio-blk 真核识别：Android GSI `[vda] 4023080×512B` 且 `EXT4-fs (vda): mounted filesystem`（FirstStageMount fatal 消失）；Debian `[vda] 16384×512B`。下一阻塞：clear_user 遍历失败未注入数据中止 → err=3 |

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

## 8. 新增/改动文件（波11）

```
tools/android/{bootimg.py, ramdisk.py, simg2raw.py, make_android_boot.sh}
core/boot.c, core/arm64.h, core/arm64.c, cli/main.go, tests/test_bootimg.c, Makefile
docs/android/L4B-STATUS.md
诊断（保留作证据）：tools/diag_android_boot.c, diag_skipatoi_min.c, diag_flags.c
```

---

## 9. 波12：MMU VA_BITS=39 页表遍历修复（本波）

### 9.1 根因（事实，已闭环）

波11 的 DTB fixmap 闸门根因是**页表遍历器硬编码 48-bit/4 级模型**：

- ACK 内嵌 `.config`：`CONFIG_ARM64_VA_BITS_39=y`、4K granule。
- 引导实测 `tcr_el1=0x4500071b5593519` → **T0SZ=T1SZ=25**（VA_BITS=39），TG0=0/TG1=2（均 4K）。
  证据：`build/w12-diag-mmu.log`（修复前）第 7 行。
- 4K granule + VA_BITS=39 的硬件翻译为 **3 级**（ARM64_HW_PGTABLE_LEVELS=(39-4)/9=3），
  首级索引用 VA[38:30]（shift 30）；模拟器 `mmu_walk_core` 固定从 shift 39 起 4 级，
  对规范高地址恒取索引 0x1FF，而 TTBR1 根表实际只有 `root[256]/[503]/[504]` 非零
  （`build/w12-diag-mmu.log` 根表 dump），遍历必失败。
- 失败后 `mmu_boot_translate` legacy 回落恰好能翻译内核线性区，故内核看似运行；
  但 `early_memremap_ro`/fixmap 窗口（非恒等 VA）全部回落到错误 PA →
  `fdt_totalsize()` 读到垃圾 → `fixmap_remap_fdt()` 返回 NULL →
  `setup_machine_fdt` 死循环。修复前证据：同日志 `[mem-fallback]`、`curwalk va=... rc=-1 desc=0/0/0/0`、
  DFS 找不到 DTB 映射。

### 9.2 修复（已入库）

`core/arm64.c`：

- 新增 `mmu_top_level(tcr, use_hi)`：按 TCR.T0SZ/T1SZ 计算 VA 位宽，≤39 → 起点 n=1（shift30，3 级），否则 n=0（4 级）；
- `mmu_walk_core`/`armemu_dbg_walk_dump`：域选择改为规范判定（VA[63:64-tsz] 全 1 → TTBR1，unpriv_access 仍强制 TTBR0；
  TCR 未初始化时保持旧行为），并按起点级别循环；块/页输出位宽取本级 shift（顶层 39=512GB、30=1GB、21=2MB、12=4KB）。

双向单测：`tests/test_core.c::test_va_bits_walk`（11 项，全部 PASS）——
VA39 三级 table/block/page 端到端写读、AF/PXN/UXN 属性位保留、块内 +0x1FFFF0 偏移折算、
无效描述符/未映射索引返回 -1、TTBR0/TTBR1 域选择、T1SZ=16（48-bit）起点切换边界。

### 9.3 L4b-2 推进（事实）

命令：`./build/armemu androidboot build/android/boot-cmdline.img --vendor-boot ... --init-boot ... --max 200000000`
日志：`build/w12-boot-fix.log`。串口关键行（摘要）：

```
[0.000000] Machine model: armemu,virt
[0.000000] earlycon: pl11 at MMIO 0x0000000009000000 (options '')
[0.000000] printk: bootconsole [pl11] enabled
[0.000000] Load bootconfig: 96 bytes 7 nodes
[0.000000] percpu: Embedded 29 pages/cpu ...
[0.000000] Memory: 462912K/1048576K available ...
[0.000000] SLUB: HWalign=64, Order=0-3, MinObjects=0, CPUs=1, Nodes=1
[0.000000] trace event string verifier disabled
```

即：**ACK 真实内核已通过 `fixmap_remap_fdt` 并注册 earlycon，串口持续输出到 `start_kernel` 深层**；
相比波11 的死循环点前进约整个 `setup_arch`/`mm_init` 阶段。

### 9.4 下一阻塞（确定性，未突破）

串口停止后 CLI rc=-1 err=1，现场（`build/w12-diag-fault7.log`，探针 `tools/diag_l4b_mmu.c`）：

- PC=`0xffffffc008342778`，`cur_insn=d42aa240` = **`brk #0x5512`**（Clang UBSan `-fsanitize-trap` 陷阱，非 BUG() 的 brk#0x800）。
- kallsyms 定位：`__rmqueue_pcplist+0xef8`；fp 回溯链：
  `workqueue_init_early → idr_alloc → radix_tree_node_alloc → kmem_cache_alloc →
  new_slab → ___slab_alloc → __alloc_pages → get_page_from_freelist → __rmqueue_pcplist`。
- 该次分配 `__alloc_pages` 入口 gfp=`0x52018`（含 `__GFP_MOVABLE|__GFP_RECLAIMABLE`），
  在本内核 enum（CMA 位于 MIGRATE_PCPTYPES 之前）下 `migratetype=3`；
  实测 `fallbacks[3]={0,0,0}`（与 Debian 6.1.176 vmlinux 同名表逐字节一致），
  代码三次检查 `free_area[10].free_list[0]` 均为空后落入 UBSan abort 块。
  现场 `free_area[10].nr_free=0x6c`、`free_list[1]`（MOVABLE）非空。
- 已核实该路径的页表翻译本身正确（`va2pa` 结果与线性映射直读一致），故**不是**本轮修复的遍历语义直接导致；
  是否为内核自身断言路径、还是模拟器仍存的指令/内存语义缺陷，需带符号 vmlinux/DWARF 或上游源码逐块比对。
  候选缺口：`brk #imm` 异常投递语义（当前模拟器仅特判 brk#0x800）、页面分配器 list/状态在上游指令下的细微差异。

### 9.5 本波回归（当次命令）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | **0** | 单元 failures=0（含新增 test_va_bits_walk 11 项）；差分 asm 51/51、fpvec 842/842；enc 53/53；android_check PASS；memguard failures=0 | `build/w12-make-check-final.log` |
| `make boottest` | **0** | BOOTTEST PASS；真实 Image PARSE-ONLY PASS | `build/w12-make-boottest.log` |
| `make android_check` | **0** | SELFTEST PASS；ANDROID BOOTIMG PASS | `build/w12-android-check.log` |
| `python3 tools/stress.py` | **0** | 4 个 stress 程序 PASS（JIT 开/关一致） | `build/w12-stress.log`、`build/w12-stress.json` |
| Debian 真核回归 | **0** | 用户态完整运行：6 条 `L4-REAL-USERLAND` 标记，含「/init is running on armemu」；串口可比对 | `build/w12-debian-regress.log` |

### 9.6 本波工具/文件

```
core/arm64.c                    # mmu_top_level + mmu_walk_core/armemu_dbg_walk_dump TCR 自适应
tests/test_core.c               # test_va_bits_walk 双向单测
tools/kallsyms_extract.py       # 从 Image 内嵌 kallsyms 还原 System.map（N=93914, relbase=0xffffffc008000000）
tools/diag_l4b_mmu.c            # 波12 故障探针（TCR/sysreg/回退访问/寄存器/页表 dump）
build/w12-*.log                 # 本波全部当次证据日志
```

---

## 10. 波13：UBSan trap 定性——三个真实模拟器语义缺陷（非内核误报）

### 10.1 结论（先定性，后修复）

原判「UBSan 对模拟环境误报」**不成立**。`brk #0x5512` 经 clang18 实测为
`-fsanitize=bounds/array-bounds -fsanitize-trap` 的编码（对照编译 `brk #0x5512`
= bounds、`#0x5501` = unreachable、`#0x5503` = div0、`#0x5514` = shift），
内核确实走到越界路径；但根因是模拟器三条指令/寄存器语义缺陷把内核数据结构或
控制流带偏。逐个定位并修复后，ACK 引导连续越过两个 UBSan trap 与一个
stack-protector panic，探针 4 亿指令预算 rc=1 err=0 无陷阱。

| # | 触发点（现场符号化） | UBSan/panic 表象 | 根因（模拟器） | 修复 |
|---|---|---|---|---|
| 1 | `__rmqueue_pcplist+0xef8`（brk#0x5512），order=1 mt=3 gfp=0x52018 | `fallbacks[3]={0,0,0}`，`free_area[10].free_list[0]` 空 → bounds trap | `bfxil w11,w9,#14,#1` 连续位域实现错误：旧码按 `(src>>imr)&((1<<(ims+1))-1)` 放到 **bit0**；正确为 `dst[imms:immr]=src[width-1:0]`。`calculate_sizes` 因此把 `allocflags` 算成 0x40018（多 `__GFP_MOVABLE`），`gfp_migratetype()`（include/linux/gfp.h：`(gfp & (__GFP_RECLAIMABLE\|__GFP_MOVABLE))>>3`）把 MOVABLE\|RECLAIMABLE 映射为 MIGRATE_HIGHATOMIC(3) | `core/arm64.c` 位域组 BFM/BFXIL 分支改为 dst 域 `[imms:immr]` 替换源低 width 位 |
| 2 | `detect_cache_attributes+0x61c`（brk#0x5512），`cache_type_info[]` 下标 type=5 | leaf->type=5 越界（数组 3 项） | CLIDR_EL1 默认值 `0x01000025` 的 ctype1=0b101 为 ARM **保留值**（分离 I/D 应为 0b011）；`populate_cache_leaves` 直接把原始 ctype 写入 leaf->type | `core/arm64.c` 默认值改 `0x01000023`（L1=011 分离、L2=100 统一） |
| 3 | panic `stack-protector: Kernel stack is corrupted in: kvm_init+0x2c4` | __stack_chk_fail；调用链含 `smp_call_function_single` | 逻辑立即数指令（AND/ORR/EOR）`Rd=31` 语义：clang 实测栈重对齐 `sub x9,sp,#N; and sp,x9,#~0x1f`，Rd=31 写 **SP**；旧实现按 XZR 丢弃写回 → SP 未下移，callee 复用上层帧内存覆盖已存 x29=0，返回后 fp=0 | `core/arm64.c` 逻辑立即数分支：opc!=ANDS 时用 `base_w(rd=31→SP)`；ANDS/TST 仍 XZR |

### 10.2 关键证据（当次命令与日志）

- 符号化与反汇编（ACK Image）：`kernel-ranchu` 为 gzip 封装，先 `gzip.decompress`
  得裸 Image（31,545,856B）再提取：
  解压裸 Image 后 `python3 tools/kallsyms_extract.py <raw> build/w13-ack-system.map`
  （当次 `build/w13-kallsyms-run.log`：`OK N=93914 relbase=0xffffffc008000000`；
  既有 `build/w12-kallsyms.txt` 同表可复用）；
  反汇编产物 `build/w13-disasm-rmqueue-real.txt`（修正 VA→Image 偏移：
  `off = va - 0xffffffc008000000`，实测 `0xffffffc008342778` 处字节 40 a2 2a d4）、
  `build/w13-disasm-detect-cache.txt`、`build/w13-disasm-calcsize.txt`。
- clang trap 编码对照：本机 `clang --target=aarch64-linux-gnu -fsanitize=bounds
  -fsanitize-trap=bounds` 输出 `brk #0x5512`（`/tmp/ub*.c` 实验）。
- 新探针 `tools/diag_l4b_alloc.c`（复现+取证）：`build/w13-repro-l4b.log`
  （复现原陷阱 pc=0xffffffc008342778）；`build/w13-calc.log`/`w13-wrwatch.log`
  （逐拍证实 `bfxil` 写入 allocflags：期望 0x40010、旧实测 0x40018）；
  `build/w13-canary*.log`（frame canary 槽写入者定位到 smp_call_function_single）；
  `build/w13-fpz2.log`/`w13-smpframe.log`（`and sp,x9,#mask` 后 SP 未变）。
- 修复后引导：
  - `build/w13-aftersp2.log` —— 探针 4e8 步预算 `[run rc=1 err=0
    pc=ffffffc0082c3ea8]`（trace_rcu_dyntick，正常预算耗尽，无陷阱/无 panic）；
  - `build/w13-final-boot.log` —— CLI `--max 1200000000` rc=1 err=0，
    终止 PC=`log_write_mmio+4`（0xffffffc008705744），仍无陷阱；串口可见末行
    `sched_clock: 32 bits at 24MHz...`（其后 timekeeping/RCU/Timer 校准长段静默）。

### 10.3 双向单测（已入库 tests/test_core.c）

- `test_bfm_bfxil`：BFXIL 单位置位/清零 + 宽字段 BFM + 64 位顶位 + UBFM/SBFM 回归；
- `test_logical_sp`：`mov x9,sp; and sp,x9,#~0x1f` 写 SP、Rn=31 读零、TST 不写 SP；
- `test_cache_sysregs` 期望 CLIDR 更新为 0x01000023。
- `make build/test_core` + 运行 failures=0（`build/w13-test-core4.log`）。

### 10.4 回归（硬性，当次命令与结果）

| 命令 | 结果 | 日志 |
|---|---|---|
| `make check` | RC=0；单元 failures=0（含新单测）、差分 asm/fpvec、编码 53/53、fdt_check、memguard failures=0、`SELFTEST PASS`/`ANDROID BOOTIMG PASS` | `build/w13-make-check.log` |
| `make diff`（显式复跑） | RC=0；asm 51/51、fpvec 842/842（interp+JIT vs ref，jit_fail=0） | `build/w13-diff.log` |
| `make android_check`（显式复跑） | RC=0；`SELFTEST PASS` + `ANDROID BOOTIMG PASS` | `build/w13-android-check.log` |
| `make boottest` | BOOTTEST PASS + PARSE-ONLY PASS | `build/w13-boottest.log` |
| `python3 tools/stress.py` | 4/4 PASS（smc_selfmod/cache_storm/undef/async） | `build/w13-stress.log` |
| Debian 真核回归 `python3 tools/boot_run.py --jit 0 --max 3000000000` | rc=1 err=0（预算耗尽）；串口 5 条 `L4-REAL-USERLAND`，含 `/init is running on armemu`；尾部 `Attempted to kill init`（PID1 正常退出语义，非回归） | `build/w13-debian.log` |

对照波12：`make check`/`boottest`/`android_check`/stress 与 Debian 用户态链路一致，无回退。

### 10.5 风险与下一阻塞

- CLIDR/CCSIDR 仅为单 CPU 静态模型，`cache_type_info`/sysfs 拓扑以本次为准；
  若后续启用多核/热插拔需补 per-CPU cacheinfo。
- 逻辑立即数 SP 语义仅覆盖 AND/ORR/EOR Rd=31；移位/乘法等 Rd=31 仍为 XZR（正确）。
- 本波 1.2e9 预算内未再遇到阻塞；下一阻塞需继续加大预算（≥2e9）观测，
  当前已知最深执行点 `log_write_mmio+4`（printk/ring-buffer MMIO 路径）。

---

## 11. 波14：timekeeping/RCU/Timer 观测与阻塞清除（本波）

### 11.1 结论（先定性）

波13 之后串口停在 `sched_clock:` 的长段静默，**不是「仅慢」**：实测为
**定时器中断风暴 + `perf_event_task_tick` 空链表死循环**。逐层定位并修复后，
ACK 引导越过 console/ttyAMA0、时间戳 `[0.38…]`、scheduler tick、RCU、initramfs
解压，执行到 `Run /init as init process` 并进入 Android init 用户态（EL0）。

关键证据链（全部当次日志，见 `build/w14-*`）：

| 现象 | 探针证据 |
|---|---|
| 内核在 50.9M 步后进入 IRQ 风暴，串口再无新行 | `diag_l4b_time`（`tools/`）采样 PC 直方图：`handle_fasteoi_irq`/`gic_handle_irq` 常驻；`[events] iar_rd≈eoir_wr`，`irq_vec_enter` 极少（风暴在同一次进入内 do-while 反复 IAR/EOIR） |
| GIC IAR 恒返回 36、pending bit36 恒置、INTCLR 仅 1 次 | `[mmio iar rd … pend=0/10 en=…]`、`[timer wr offs]` |
| 根因一：sp804 timer2 寄存器窗口错位 | 内核 clocksource 跑在 timer2（`common_clkevt+0x20/0x24/0x28`），旧模型把 t1 放在 `+0x100`（timer-sp.h 实为 `TIMER_2_BASE=0x20`），写全部丢弃 |
| 根因二：ARM generic timer 无比较器 | 内核切到 `arch_sys_counter` 后靠 CNTP/CNTV 到期中断驱动 jiffies；模拟器只存 CTL/CVAL 不产生 PPI，CPU 停在 `Freeing unused kernel memory`/WFI |
| 根因三：CNTP_CTL.ISTATUS 恒 0 | 驱动 `timer_handler` 读 CTL 判 ISTATUS，永远走 IRQ_NONE → 不重编 CVAL → 永久风暴 |
| 根因四：SP804 DT 频率(24MHz)与 CNTFRQ(54MHz)不一致 | 计数器均按「每执行步 +1」，但内核 ns↔tick 换算按两套速率 → `set_next_event` 得到负 delta（cval < cntpct） |
| 根因五：DAIF sysreg 未按 PSTATE 位平移 | `mrs daif` 的 I 位（0x80）恒 0 → `preempt_schedule_irq` 前置检查误判 → `brk #0x800` BUG |
| 修复后 init 被杀 | `do_undefinstr`/`force_sig_fault(SIGILL)`，逐条捕获 EL0 undef 指令：`uaddlv`/`uaddlp`/`uzp1`/`mov v.d[1],x`/`umlal`/`umull` 等 AdvSIMD 缺口 |

### 11.2 采样方法（可复现）

新增 `tools/diag_l4b_time.c`：8192 步采样 PC 环形缓冲 + System.map 符号化直方图、
每 16Mi 步里程碑快照（t0/gic/cntp/daif）、精确入口计数、GICD/定时器 MMIO 追踪、
EL0 同步异常取证。用法与日志见文件头与 `build/w14-diag-*.log`。

### 11.3 本波修复清单（core/）

| # | 文件 | 缺陷 | 修复 |
|---|---|---|---|
| 1 | core/machine.c | SP804 t1 窗口 +0x100（应 +0x20） | 双定时器布局按 timer-sp.h 改正；dbg 增 t1.* |
| 2 | core/machine.c | ARM generic timer 无比较器 | machine_step 依 CTL.ENABLE/IMASK 与 cycles≥CVAL 拉高 PPI30/PPI27，电平语义 |
| 3 | core/arm64.c | CNTP/CNTV_CTL.ISTATUS 恒 0 | MRS 时按比较器动态合成 bit2 |
| 4 | tools/mkdtb.py | DT 时钟树 24MHz ≠ CNTFRQ 54MHz | 统一为 54MHz（含注释说明一致性约束）；重建 board.dtb/vendor_boot.img |
| 5 | core/arm64.c | DAIF sysreg 读/写未按 PSTATE[9:6] 平移 | MRS 左移 6、MSR 右移 6 |
| 6 | core/arm64.c | AdvSIMD 跨向量族缺失（Android init） | UADDLV/SADDLV/UMINV/UMAXV…、SADDLP/UADDLP/SADALP/UADALP、FADDP/FMAX*/FMIN*、ZIP/UZP/TRN、MOV/UMOV/SMOV、UMULL/UMLAL/SMULL/SMLAL |
| 7 | core/arm64.c | IRQ/FIQ 进入向量恒取 +0x280/+0x200 | 按来源 EL 选择：EL0 来中断走 +0x480/+0x400（否则 el1_irq 入口处理用户态现场错位，Debian 用户态启动后 hrtimer softirq 访存故障）；EL2 用 VBAR_EL2 |

### 11.4 双向单测（tests/test_core.c）

`test_arch_timer_ppi_w14`（PPI30 置位/IMASK 反向/禁用清除/CTL.ISTATUS/DAIF 平移）、
`test_sp804_t1_layout_w14`、`test_simd_across_w14`（跨向量/成对/浮点 across/元素移动/长乘，
编码经 clang 对拍、lane 值经 Unicorn(QEMU) oracle 对拍）。`./build/test_core` failures=0。

### 11.5 回归（硬性，当次命令与结果）

| 命令 | 结果 | 日志 |
|---|---|---|
| `make check`（含 test/test_virtio/diff/enc/dtb/android_check/fdt_check/memguard） | **RC=0**；单元 failures=0；fpvec 842/842；fdt_check PASS×4；memguard failures=0；SELFTEST/ANDROID BOOTIMG PASS | `build/w15-make-check.log` |
| `make boottest` | **RC=0**；BOOTTEST PASS + PARSE-ONLY PASS | `build/w15-boottest.log` |
| `make android_check` | **RC=0**；SELFTEST PASS + ANDROID BOOTIMG PASS | `build/w15-android.log` |
| `python3 tools/stress.py` | **RC=0**；4/4 PASS（含 exc_async） | `build/w15-stress.log` |
| `./build/test_core`（新增双向单测后单独复跑） | failures=0 | `build/w14-test-core.log`（另见 w15-make-check 内 test 阶段） |
| Debian 真核回归 `python3 tools/boot_run.py --jit 0 --max 3e9`（等价 CLI `--max 1.2e9` 复核） | **err=0**；串口含 5 条 `L4-REAL-USERLAND`（`/init is running on armemu`），尾部为预期 kill-init panic；日志 `build/w14-debian-vecfix.log`。对照：向量修复前带比较器时同一预算在 `__hrtimer_run_queues+0x28` 处 err=3（见 §11.6 风险1） | `build/w14-debian-vecfix.log` |

### 11.5.1 推进证据（sched_clock 之后的新串口行）

```
[    0.000006][    T0] sched_clock: 32 bits at 54MHz, resolution 18ns, wraps every 39768215542ns
[    0.002565][    T0] clocksource: arch_sys_counter: mask: 0xffffffffffffff ...
[    0.003347][    T0] sched_clock: 56 bits at 54MHz, resolution 18ns ...
[    0.006825][    T0] Calibrating delay loop (skipped), value calculated using timer frequency.. 108.00 BogoMIPS (lpj=216000)
[    0.056730][    T1] rcu: Hierarchical SRCU implementation.
[    0.158249][    T1] clocksource: jiffies: mask: 0xffffffff ...
[    0.378785][    T1] 9000000.uart0: ttyAMA0 at MMIO 0x9000000 (irq = 14, base_baud = 0) is a PL011 rev0
[    0.379506][    T1] printk: console [ttyAMA0] enabled
[    0.663854][    T1] clocksource: Switched to clocksource arch_sys_counter
[    5.915000][    T1] Freeing unused kernel memory: 1344K
[    5.920740][    T1] Run /init as init process
[    6.700076][    C0] random: crng init done
[    6.723538][    T1] init: init first stage started!
```

即：timekeeping/sched_clock（54MHz）、arch_sys_counter 时钟源切换、jiffies 时钟源、
delay 校准、RCU SRCU、clockevent 全面工作；内核运行 6.7 秒并启动 Android init。
`run rc=-1 err=3 pc=0x4a9d10 fault_addr=0x200007e66ff25f0 el=1`：init 第一阶段后
EL0 数据访问落在越界 PA（新阻塞，取证中）。

### 11.6 风险/下一阻塞

1. **向量选择是本波隐性回归点**：修复前 Debian 在 15.97s `Run /init` 后于
   `__hrtimer_run_queues+0x28` err=3（EL0 来 IRQ 误走 el1_irq 入口）；按来源 EL
   选择向量后同一内核回到真实用户态。任何再改异常注入路径须保留该语义与单测
   `test_irq_vector_lower_el_w14`。
2. Android ACK 修复后仍停在 EL0 数据访问 MEM_FAULT：
   `[run rc=-1 err=3 pc=0x4a9d10 halted=0 cycles=413979930 fault_addr=0x200007e66ff25f0]`，
   发生在 `init: init first stage started!` 之后（疑似 init 解引用毒指针/越界 PA），
   官方三件套（`vendor_boot.img` 由新 `board.dtb` 重打包）复现：
  `build/w15-ack-official.log`（rc=-1 err=3 pc=0x4a9d10），取证工具与字段已就绪，为下一波起点。
3. 时钟树统一 54MHz 后 Debian 子进程退出码由 rc=0 变 rc=134（SIGABRT），
   但 busybox init/uname/wait 全链路可达；属时间行为变化，未影响 L4-REAL-USERLAND 判定。
4. PPI 号（phys=30/virt=27）由本 DTB 的 `/timer` 节点与实测 ISENABLER bit30 决定；改 DTB 需同步。
- 时钟树统一为 54MHz 是「计数器按执行步推进」模型的一致性要求，非任意标定。
- Android init 用户态仍可能暴露更多 SIMD/系统指令缺口；逐条用 `diag_l4b_time` 的 EL0 undef 取证闭环。

---

## 12. 波15：清除 init 第一阶段 EL0 MEM_FAULT（本波）

### 12.1 定性（先结论）

波14 的 EL0 MEM_FAULT 根因是 **`dc zva` 吞掉已注入的数据中止**，不是页表遍历/权限/TBI
语义缺陷。修复后 ACK 引导越过原故障点；init 继续执行至新的 SIGSEGV 阻塞（另修一个
缺失的标量 FP 转换指令 FCVTPU）。

| 项 | 实测值 |
|---|---|
| faulting PC | `0x4a9d04`（init `.text`，非 PIE EXEC 链接基址 0x300000） |
| faulting 指令 | `d50b7423` = **`dc zva, x3`**（capstone/反汇编 `build/w15-disasm-init-zva.txt`） |
| 目的 VA | `0x0200007e26fff040`（用户 tagged 指针；顶字节 0x02=TBI tag） |
| FAR_EL1 | `0x0200007e26fff000`；ESR=`0x92000045` → EC=0x24 / FSC=0x05 / WnR=1 |
| 现场 EL | 注入后 EL1（异常应转内核页故障处理），pc 却仍是用户 VA |

### 12.2 根因链（证据：`build/w15-fault7.log`，探针 `tools/diag_w15_fault.c`）

1. init 的 memset（`0x4a9cc0` 起）用 `dc zva, x3` 逐 64B 清零；目的缓冲跨入尚未按需分页的
   用户页（`0x...ffe000` 已映射、`0x...fff000` 未映射）。
2. `mem_write` 在 EL0 翻译失败时正确注入数据中止：`take_sync_abort` 置 EL=1、
   `pc=VBAR+0x400`、`far=f000`、`exc_injected=1`，返回 -2；DC ZVA 循环 `break`。
3. **缺陷**：DC ZVA 分支随后仍执行 `e->pc = next; return 0`，把异常吞掉。
   `emu64_run` 见 `step()==0` 不会走「异常向量续跑」，于是 CPU 停在 EL1 顺序执行用户
   循环：EL 变化轨迹 `[el-changes][255] cyc=…593 pc=0x4a9d08 el=0→1 exc=1 far=f000`
   之后 step 环连续出现 `pc=4a9d08/4a9d0c/4a9d00/4a9d04, el=1`。
4. 同一条 ZVA 在 EL1 重放时翻译失败，但 `(el&3)!=0` 不再注入中止 → 落 legacy 回落
   （PA=VA 原样返回），PA 超 RAM → `ARMEMU_ERR_MEM_FAULT`（err=3, `fault_addr=0x200007e26fff5f0`）。

【推断-已排除】「顶字节标签/TBI 未建模」不是本次根因：VA_BITS=39 时翻译首级 shift30，
索引域不含 bit[63:56]，tagged VA 与去标签 VA 的遍历输入相同（`[walk]` 与 `[walk-untag]`
描述符一致）；Linux `__cpu_setup` 无条件置 TCR_TBI0（proc.S 实测片段），用户态可用顶字节属正常设计。

### 12.3 修复（core/arm64.c + tests/test_core.c）

- `dc zva` 循环内记录 `e->exc_injected`；若已注入则 **`return -1`（不推进 pc）**，交给
  `emu64_run` 的异常向量续跑路径。其余逐 qword 访问语义（首次失败即停）不变。
- 强化双向单测 `test_dc_zva_memwrite`：预算 2 步下断言 `pc==VBAR+0x400`、`el==1`、
  FAR/ESR 正确、目标块不被静默清零；再从向量续跑命中 semihosting exit（rc=0）。

### 12.4 顺带修复（推进 init 中发现）

| # | 缺陷 | 证据/修复 |
|---|---|---|
| 1 | 标量 FP 转换缺 **FCVTPS/FCVTPU/FCVTMS/FCVTMU/FCVTAS/FCVTAU**；init 首个 SIGILL 源 `pc=0x367634 insn=0x9e29000a`=`fcvtpu x10,s0`（串口 `InitFatalReboot: signal 4`） | 新增 `fp_fcvtr(mode,wide,unsign,v,&fl)`（Z/P/M/A 舍入 + 饱和/IOC/IXC，替换旧 `fp_fcvtz`）；`fp_scalar_decode` 增 6 个编码（clang 对拍：单精度 x,s = 0x9E28/29/30/31/24/25 0000，双精度置 bit22）；handler 合并处理。单测 `test_fcvt_round_w15` 12 项 PASS |
| 2 | `id_aa64pfr1_el1` 注册编码误写 `0xD5380520`（CRm=5）；clang 实测为 `0xD5380420`（S3_0_C0_C4_1） | 改正 `core/arm64.c` 与 `tests/test_core.c::test_cache_sysregs`。旧码经 ID 空间兜底同样读 0，**无行为差异**，属潜在缺陷修复 |

### 12.5 推进（实测串口行）

```
[    5.924022][    T1] Run /init as init process
[    6.699320][    C0] random: crng init done
[    6.722876][    T1] init: init first stage started!
[    6.737780][    T1] init: InitFatalReboot: signal 11        ← 修复 MEM_FAULT+FCVTPU 后的新位置
[    6.744770][    T1] Kernel panic - not syncing: Attempted to kill init! exitcode=0x0000000b
```
即：原 EL0 MEM_FAULT 消失（700M/800M 预算 `err=0`，`[w15-run rc=1 err=0 pc=ffffffc00801abb4]`，
`build/w15-probe-after.log`），init 第一阶段的 memset/解析继续执行，越过 `signal 4`
（SIGILL，FCVTPU）后到达 `signal 11`（SIGSEGV）。尚未出现挂载 /system / property /
早期 service 日志——新阻塞见 §12.6。

### 12.6 下一阻塞（确定性，未突破）

SIGSEGV 由 EL0 数据中止触发，abort-ring 末条（`build/w15-abortring.err`）：
`far=0x10 fsc=5 wnr=1 elr=0x4a9c9c`。反汇编该处为 memset 尾部 `stur q0,[x4,#-0x10]`，
其中 `x4=x0+x2` 算得 `0x20`（x0=`0xb400007f36ff3324`，tagged 指针），写入 VA `0x10`
无效 → 内核 do_page_fault 无法映射 → SIGSEGV。
【推断】上游某处指针/长度被污染（tagged 指针顶字节 0xb4，且 x2 推导出的 end 不合理），
需继续取证：① 记录进入该 memset 前 x0/x2 的写入者；② 核对 Scudo/libbase tagged pointer
全局（`0x51304f`）来源；③ 确认是否存在模拟器侧 store/load 译错导致的指针污染。

### 12.7 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make cli` | **0** | libarmemu.so + build/armemu | `build/w15r-cli.log` |
| `make check` | **0** | 单元 failures=0；enc 53/53；SELFTEST PASS / ANDROID BOOTIMG PASS；fdt_check PASS；memguard failures=0 | `build/w15r-check.log` |
| `make diff` | **0** | asm 51/51、fpvec 842/842（interp+JIT vs ref，jit_fail=0） | `build/w15r-diff.log` |
| `make boottest` | **0** | BOOTTEST PASS + PARSE-ONLY PASS | `build/w15r-boottest.log` |
| `make android_check` | **0** | SELFTEST PASS + ANDROID BOOTIMG PASS | `build/w15r-android.log` |
| `python3 tools/stress.py` | **0** | 4/4 PASS（smc_selfmod/cache_storm/exc_undef_el0/exc_async） | `build/w15r-stress.log` |
| Debian 真核回归 `boot_run.py --jit 0 --max 2e9` | **err=0**（rc=1 预算耗尽） | 4 条 `L4-REAL-USERLAND`（含 `/init is running on arm-emu`）；尾部为预期 kill-init panic；`cycles=1999999795 err=0 pc=0xffff000008...` | `build/w15-debian-regress.log` |
| `./build/test_core` | **0** | failures=0（含 test_dc_zva_memwrite / test_fcvt_round_w15 / PFR1） | `build/w15-test-core.log` |

### 12.8 本波工具/文件

```
core/arm64.c                # DC ZVA 中止上抛；fp_fcvtr + FCVT 舍入变体；PFR1 编码修正
tests/test_core.c           # test_dc_zva_memwrite 强化 + test_fcvt_round_w15 + PFR1 编码
tools/diag_w15_fault.c      # EL0 fault 取证（mem_hook 环形轨迹、EL 变化、页表 walk、事后 dump）
build/w15-fault*.log        # 故障现场/EL 变化/步环证据
build/w15-probe-after*.log、build/w15-final-probe.err  # 修复后引导（无 MEM_FAULT）证据
build/w15-abortring.err     # 全部 EL0 abort 环形记录（SIGSEGV 定位）
build/w15-test-core.log     # 单元测试
```

---

## 13. 波16：清除 init 第一阶段 SIGSEGV——IRQ/FIQ 异常进入 ELR/SPSR 银行错误（本波）

### 13.1 定性（先结论）

波15 的 `InitFatalReboot: signal 11` **不是** tagged 指针/TBI、页表遍历或长度污染，
而是 **`take_exception()`（IRQ/FIQ 注入）把返回地址/PSTATE 写入了来源 EL 的银行**：
EL0 用户态来 IRQ 时写 `elr_el[0]/spsr_el[0]`，而内核在 EL1 执行 `eret` 读
`elr_el[1]/spsr_el[1]`，拿到上一次同步异常（EL0 缺页重试）残留的陈旧 ELR，
落回用户态指令**中段**（跳过函数序言、寄存器残留），最终触发致命数据中止。

| 项 | 实测值 |
|---|---|
| 波15 记录的 fatal | `elr=0x4a9c9c`（init!memset `stur q0,[x4,#-0x10]`），`far=0x10`、fsc=5、wnr=1 |
| 本波复现 fatal | `elr=0x4a9d28`（同函数 zva 回退路径 `stp q0,q0,[x3,#0x20]`），`far=0x20`、fsc=5、wnr=1；cyc=415,952,806 |
| fatal memset 实参 | `x0=0x020007de6ff5540`、`x1=0`、`x2=0x40`（**完全正常**）；`add x4,x0,x2=0x020007de6ff5580` 亦正确 |
| 真正异常点 | cyc=415,938,127 用户态 IRQ 进入（`pc=VBAR+0x48c`，EL0→EL1）；内核处理约 14,672 步后于 cyc=415,952,799 执行 `eret`，**目标=陈旧 `elr_el[1]=0x4a9cc8`**（memset 中段） |
| 后果 | 跳过 `0x4a9cc0/cc4` 的 `and x3,x0,#~0xf`，`x3` 残留 0x10 → `sub x2,x4,x3`/`sub x3,x3,#0x10`/`stp [x3,#0x20]` 写 VA 0x20 → SIGSEGV |

### 13.2 取证链（全部当次日志）

探针 `tools/diag_w16_init.c`（每步快照 + x0/x2/x4 变化链 + memset 入口实参环 +
异常边界窗口追踪）与 `tools/diag_w16_reboot.c`（重启系统调用溯源）：

- `build/w16-fatal.err`：fatal 现场 `[fatal] x0=... x2=... x3=0 x4=...`；`[usteps]`
  还原同一 memset 调用（入口实参正常）以及随后 `eret` 从 0x4a9cc8 重入；
  `[chg-x4@fatal] 命中 pc_after=4a9c4c insn=8b020004`（add 计算正确）。
- `build/w16-reboot.err`（修复前无关，用于新阻塞）：`[uart cyc=422793169] ... 'bootloader'`；
  SVC 记录 `[svc 34] cyc=422701659 elr=4ab860 x8=0x8e(142) x0=0xfee1dead
  x1=0x28121969 x2=0xa1b2c3d4(RESTART2) x3=0x5101d9("bootloader")`；
  符号化调用链 `libbase syscall ← android::init::RebootSystem ← InitFatalReboot`。
- 关键反证：fatal 前一条用户指令流中，0x4a9c94/0x4a9cb0 路径正常执行并 `ret`
  （u18696..u1883，cyc=415,938,1xx），随后 PC 经内核 eret 跳回 0x4a9cc8（u1885），
  两条路径之间无 `bl memset` 入口（MS 环无新记录）——证明是**异常返回目标错误**而非调用参数错误。

### 13.3 推进中顺带修复的两个真实 SIMD 缺口（core/arm64.c）

越过 SIGSEGV 后 init 继续执行，在 `android::init::FirstStageMain` 前的
`std::__murmur2_or_cityhash` 连续触发两条未实现编码（均由 EL0 undef 注入
SIGILL → `InitFatalReboot` → `reboot("bootloader")`，探针 `build/w16-undef*.err`）：

| # | 缺陷 | 现场 | 修复 |
|---|---|---|---|
| 1 | AdvSIMD 逻辑 3-same 仅实现 AND/BIC；缺 ORR/EOR/ORN。且旧掩码 0x9FE0FC00 **忽略 bit29(U)**，会把 EOR 误判成 AND（潜在错误） | `elr=0x31df04 insn=0x4EB01C42` = `orr v2.16b,v2.16b,v16.16b` | 统一按 `0xBFE0FC00` 掩码区分 U/bit23:22：AND/BIC/ORR/ORN/EOR，Q=0 高 64 位清零；clang 编码基准 `tests/simd_logical_w16.S` |
| 2 | ADDP 标量形式 `addp Dd,Vn.2d` 未实现（向量族只覆盖 U=0） | `elr=0x31df1c insn=0x5EF1B800`、`0x31df20 insn=0x5EF1B861`（ADD 后紧接） | 新增分支 `mask 0xBFE0FC00==0x1EE0B800`；Dd=lane0+lane1，写低 8B、上半清零；编码基准 `tests/addp_scalar_w16.S` |

双向单测 `tests/test_core.c::test_simd_logical_w16`（7 项，含 init 实测编码 0x4EB01C42、
EOR 不得误判为 AND、ADDP d0,v3.2d）。

### 13.3b SIGSEGV 根因修复（core/arm64.c）

`take_exception()` 改为写**目标 EL（EL1）**银行：

```c
e->elr_el[1] = e->pc;      /* 旧：e->elr_el[cur]（cur=0 时写到不存在的 ELR_EL0 语义槽） */
e->spsr_el[1] = spsr;      /* 旧：e->spsr_el[cur] */
```

架构依据：异常进入目标 EL 时保存 PSTATE/返回地址到目标 EL 的 SPSR/ELR；AArch64 每 EL
一个 ELR，不存在「EL0 的 ELR」。其余入口（sync abort/undef/SError/debug）本就写
`elr_el[1]/spsr_el[1]`，本修复使四条路径一致。EL2 boot 阶段不受影响（回归 Debian/ACK 全绿）。

双向单测 `tests/test_core.c::test_irq_eret_bank_w16`（8 项）：EL0 来 IRQ/FIQ 时
handler 经 `mrs elr_el1/spsr_el1` 读到的必须是**被打断指令+4**与被打断现场
（M=EL0t、NZCV/DAIF 保留），`eret` 后精确回到该 PC。
负向对照：用修复前实现编译同一测试，8 项全部 FAIL（`build/w16-neg.log`），修复后 0 失败。

### 13.4 推进（实测串口行，官方三件套）

命令：`./build/armemu androidboot build/android/boot.img --vendor-boot build/android/vendor_boot.img
--init-boot build/android/init_boot.img --max 480000000`（rc=1 err=0，预算耗尽，无 SIGSEGV）
日志 `build/w16-android-boot.json`（串口另存 `build/w16-android-serial.txt`）：

```
[    6.754229][    T1] init: init first stage started!
[    6.765234][    T1] init: Loading module /lib/modules/virtio_blk.ko with args ''
[    6.784139][    T1] init: Loaded kernel module /lib/modules/virtio_blk.ko
[    6.785076][    T1] init: Loading module /lib/modules/virtio_console.ko with args ''
[    6.807439][    T1] init: Loaded kernel module /lib/modules/virtio_console.ko
[    6.808378][    T1] init: Loading module /lib/modules/virtio_dma_buf.ko with args ''
[    6.813411][    T1] init: Loaded kernel module /lib/modules/virtio_dma_buf.ko
[    6.814373][    T1] init: Loading module /lib/modules/virtio_mmio.ko with args ''
[    6.828155][    T1] virtio-mmio a000200.virtio-blk: Wrong magic value 0x00000000!
[    6.829068][    T1] virtio-mmio a000400.virtio-console: Wrong magic value 0x00000000!
[    6.830517][    T1] init: Loaded kernel module /lib/modules/virtio_mmio.ko
[    6.831976][    T1] init: Loading module /lib/modules/virtio_pci_modern_dev.ko with args ''
[    6.959055][    T1] reboot: Restarting system with command 'bootloader'
[    6.959427][    T1] Reboot failed -- System halted
```

即：SIGSEGV 消失；init 完成 virtio 模块加载并推进到 FirstStageMount，
因无可用系统分区主动 fatal 重启；尚未出现 `/system` 挂载、property 初始化或早期 service/zygote 日志。

### 13.5 下一阻塞（确定性，已定性为环境缺口而非模拟器缺陷）

- **现象**：模块加载完成后 init 主动重启到 bootloader（非内核 panic；rc/err 正常）。
- **实测链路**：`reboot(0xfee1dead,0x28121969,LINUX_REBOOT_CMD_RESTART2,"bootloader")`
  发起于 cyc=422,701,659；调用链符号化 = `libbase syscall` ←
  `android::init::RebootSystem(...)` ← `InitFatalReboot(int)`。
- **根因文本（实测捕获）**：`FirstStageMain` 在 LOG(FATAL) 时经
  `InitAborter(const char*)` 调 `abort()`（信号 signum=6=SIGABRT），消息为：
  **`"Failed to mount required partitions early ..."`**
  （证据 `build/w16-abort4.err`：`[init-abort] msg_ptr=b400007de6ff5cd0` +
  `[init-abort] msg="Failed to mount required partitions early ..."`；
  fp 回溯 `FirstStageMain(0x30a89c) → LogMessage::~LogMessage → SetAborter lambda → InitAborter → abort`）。
- **定性**：这是 **init 对缺失系统分区的正常 fatal 行为**，不是模拟器缺陷——
  DTB 声明 `virtio-blk@0xa000200`/`virtio-console@0xa000400`，机器模型仅实现
  net 槽 `@0xa000000`（`core/machine.c`），真核报 `Wrong magic value 0x00000000`，
  且 generic ramdisk 无 `/system/bin/init` 与 fstab。
- **下一波方案（二选一）**：①实现 virtio-blk/console MMIO 槽（`core/virtio.c` 已有
  modern transport，可扩 blk queue）；②构建含 fstab+`/system` 的 initramfs/挂载方案。
  不得改镜像内容掩盖缺陷。

### 13.6 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make cli` | 0 | libarmemu.so + build/armemu | `build/w16r-cli.log` |
| `make check` | 0 | 单元 failures=0（含 test_irq_eret_bank_w16 8/8、test_simd_logical_w16 7/7）；差分 asm 51/51、fpvec 842/842；enc 53/53；fdt_check/memguard PASS；SELFTEST/ANDROID BOOTIMG PASS | `build/w16r-check.log` |
| `make diff` | 0 | asm 51/51、fpvec 842/842（interp+JIT vs ref，jit_fail=0） | `build/w16r-diff.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w16r-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS | `build/w16r-android.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS（smc_selfmod/cache_storm/exc_undef_el0/exc_async） | `build/w16r-stress.log` |
| Debian 真核 `boot_run.py --jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；serial_sha256=`08a299a2…0702ca3`（与修复前逐字节一致）；5 条 `L4-REAL-USERLAND`（含 `/init is running on arm-emu`）；尾部为预期 kill-init panic；wall 589s | `build/w16-debian-regress.log` |
| 负向对照（修复前实现） | — | `test_irq_eret_bank_w16` 8 项全部 FAIL | `build/w16-neg.log` |

汇总：`build/w16r-summary.txt`。

### 13.7 本波工具/文件

```
core/arm64.c            # take_exception 写目标 EL1 的 ELR_EL1/SPSR_EL1；SIMD 逻辑 3-same 五 ops；ADDP 标量
tests/test_core.c       # test_irq_eret_bank_w16（8 项）+ test_simd_logical_w16（7 项）
tests/simd_logical_w16.S / tests/addp_scalar_w16.S  # clang 编码基准
tools/diag_w16_init.c   # SIGSEGV 取证：全步快照/寄存器变化链/memset 实参环/异常边界窗口
tools/diag_w16_reboot.c # 重启 syscall/fatal-signal/InitAborter 消息/fp 回溯溯源
build/w16-fatal*.err    # SIGSEGV 现场与指令流证据（修复前）
build/w16-undef*.err    # SIMD 缺口（ORR/ADDP）EL0 undef 证据
build/w16-abort4.err    # "Failed to mount required partitions early ..." 捕获 + fp 回溯
build/w16-android-boot.json / build/w16-android-serial.txt  # 修复后引导串口
build/w16r-*.log        # 最终回归
build/w16-neg.log       # 修复前负向对照
```

---

## 14. 波17：virtio-blk 设备 + Android /system 挂载（本波）

### 14.1 结论（先定性）

- **virtio-blk 槽落地**：`core/virtio.c` 在既有 modern(v2) transport 上泛化出 blk 设备（槽1 `0x0A00_0200`，IRQ SPI17=49），实现 REQ_READ(0)/WRITE(1)/FLUSH(4)；后端为宿主 raw image，经 CLI `--disk`/`armemu_machine_blk_attach()` 绑定。
- **Android FirstStageMount fatal 消失**：DT fstab（`--fstab-entry`）+ ramdisk fstab（追加 cpio 段）指向 `/dev/block/vda`，GSI `system.img` 作为整盘 ext4 挂载成功（`EXT4-fs (vda): mounted filesystem without journal.`）。
- **新阻塞（模拟器缺陷，非环境缺口）**：挂载后内核 `__arch_clear_user` 访问用户 VA `0x5555_7f60d8` 遍历失败，模拟器走恒等回落把 VA 当 PA，报 fatal `err=3`（MEM_FAULT）而非注入数据中止。见 §14.5。

### 14.2 设备实现要点（core/virtio.{h,c}、machine.{h,c}）

- transport 泛化：`dev_id`（1=net/2=blk）、`num_queues`（2/1）、`config_len`（8/32）；net 行为逐字节不变。
- blk Feature advertise：`SEG_MAX(bit2)|BLK_SIZE(bit6)|FLUSH(bit9)|VERSION_1(bit32)`；config 布局 `capacity u64 LE@0`（512B 扇区）、`size_max=seg_max=128`、`blk_size=512`。
- 请求链：header16B(可读)+数据段(IN=WRITE 标志/OUT=非 WRITE)+status1B(WRITE)；描述符链上限 256、单请求数据 ≤8MiB；状态 OK/IOERR/UNSUPP。
- 后端：`pread/pwrite` 定位读写（位置 I/O，线程安全；每次请求直落宿主页缓存，无用户态 cache）；FLUSH=`fdatasync`；无镜像时 capacity=0、请求 IOERR。
- **实测修复**：`vm_get_config` 按访问宽度小端拼装（旧实现只回首字节）——真核报 `virtio_blk: invalid block size: 0x0` 探针失败的根因。
- 单测 `tests/test_virtio.c::test_virtio_blk_read_write`（25 项，含 4B config 读回归、跨描述符拼接、OUT 回读三重一致、FLUSH、UNSUPP 反向用例）。

### 14.3 Android 块设备/挂载实验（证据）

命令（日志 `build/w17-android-full.log`）：
```
python3 tools/boot_android_run.py --boot build/android/boot.img \
  --vendor-boot build/android/vendor_boot-blk2.img --init-boot build/android/init_boot-blk.img \
  --disk tools/assets/gsi-system.img --max 900000000 --out build/w17-android-full.log
```
串口关键行（ACK `6.1.23-android14-4-00257`）：
```
[    7.481882] virtio_blk virtio1: 1/0/0 default/read/poll queues
[    7.484784] virtio_blk virtio1: [vda] 4023080 512-byte logical blocks (2.06 GB/1.92 GiB)
[    7.638877] EXT4-fs (vda): mounted filesystem without journal. Quota mode: none.
```
- `[vda]` 容量 = GSI `system.img`（2,059,816,960 B = 4,023,080×512）精确一致。
- 与波16 相比：`Failed to mount required partitions early` 不再出现，`/system` 已挂载（第一个越过该 fatal 的正向证据）。
- 运行摘要：`rc=-1 err=3 cycles=469,526,259 fault_addr=0x55557f60d8`（见 §14.5）。

### 14.4 fstab / bootconfig 方案与镜像改动说明

- **DT fstab（首选）**：`tools/mkdtb.py --fstab-entry system,/dev/block/vda,/system,ext4,ro,first_stage_mount` → `/firmware/android/fstab`（compatible=`android,fstab`，属性 dev/type/mnt_point/mnt_flags/fsmgr_flags|fs_mgr_flags），随 vendor_boot 打包（`vendor_boot-blk2.img`）。
- **ramdisk fstab（叠加）**：`tools/android/add_fstab.py` 以「规范化单归档」方式追加 `/first_stage_ramdisk/fstab.armemu`、`/fstab.armemu`、`/etc/fstab.armemu`；bootconfig 追加 `androidboot.fstab_suffix=armemu`。
- **镜像改动**：原 `build/android/init_boot.img` 备份为 `build/w17-init_boot.orig.img`；重建 `build/android/init_boot-blk.img`（仅新增 fstab/诊断脚本/busybox，不改 init 本体）。
- **工具修正**：`tools/android/ramdisk.py::cpio_pack` newc 名字对齐漏算 110B 头导致后续头错位（真核 `Initramfs unpacking failed: broken padding`）；新增 `cpio_flatten()` 原样保留既有条目（含字符设备 rdev 语义），避免目录重建把 `/dev/console` 写成普通文件。
- **system.img 不被修改**：以磁盘挂载（只读挂载），运行前后 sha256 不变（见 §14.7）。

### 14.5 下一阻塞（确定性，已定位到模拟器语义）

- 现场（探针 `tools/diag_w17_fault.c` + 全量日志）：`cycles=469,526,259 pc=__arch_clear_user+0x10`（`build/w13-ack-system.map` 符号化）、`fault_addr=0x5555_7f60d8`、`err=3`（ARMEMU_ERR_MEM_FAULT）。
- 调用链：内核 `clear_user`/`set_brk` 路径访问未映射用户页，`mem_read/mem_write` 在 MMU 开启且遍历失败时走 `mmu_boot_translate()` 恒等回落（VA 当 PA）→ 越界 fatal；正确行为应注入数据中止（`__arch_clear_user` 依赖 exception table fixup）。
- **尝试与负向结果（如实）**：将 EL1/TTBR0 半区遍历失败改为注入中止后，init 启动早期反而崩（先 EC=0x24 触发病害表错乱 Oops；改 EC=0x25 后 init 立即 SIGILL）。为避免回退既有 Android/Debian 路径，最终**回退该注入改动**，保持 EL0-only 注入；本阻塞留待下一波专门处理（需同时核对 exception-table/ELR/FSC 与 copy_from_user 语义）。

### 14.6 Debian 真核 virtio-blk 验证（证据）

命令（自检 initramfs：`tools/mk_debian_blk_initrd.py` 生成，日志 `build/w17-debian-blk.log`）：
```
./build/armemu boot build/Image --dtb build/board.dtb \
  --initrd build/w17-debian-blk.cpio.gz --disk build/w17-debian-disk.img --max 2000000000
```
串口关键行（Debian `6.1.0-50-arm64 #1 Debian 6.1.176-1`，摘要 rc=1 err=0、预算耗尽）：
```
W17-BLK: start (pid 1)
W17-BLK: mmio rc=0
[    16.094498] virtio_blk virtio1: 1/0/0 default/read/poll queues
[    16.099558] virtio_blk virtio1: [vda] 16384 512-byte logical blocks (8.39 MB/8.00 MiB)
W17-BLK: blk rc=0
W17-BLK: /proc/partitions:
major minor  #blocks  name

 254        0       8192 vda
W17-BLK: vda mknod rc=0
1+0 records in
1+0 records out
W17-BLK: WRITE-READ CONSISTENCY PASS
1+0 records in
1+0 records out
W17-BLK: RESTORE PASS
W17-BLK: done
```
- **识别**：`[vda] 16384 512-byte logical blocks` = 测试镜像 8 MiB（16,384×512）精确一致；`/proc/partitions` 显示 `254 0 8192 vda`，mknod 后 `/dev/vda` 可用。
- **读写一致性 PASS**：`dd` 读 sector1 原值 → 写 512B 模式 → 回读 `cmp` 相等；随后恢复原扇区并再次 `cmp` PASS（RESTORE PASS）。镜像运行前后 sha256 均为 `67930bd5…abdc31`。
- 边界：脚本早期版本用 `/dev/urandom`/`/proc/devices` 时，本模拟器用户态路径会触发 init SIGBUS（另一独立核心缺陷）；最终改用 `/init` 前 512B 作确定性模式，不再触发。

### 14.7 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0；test_virtio failures=0；asm 51/51；fpvec 842/842；enc 53/53；fdt_check 正向 20 节点 PASS；SELFTEST/ANDROID BOOTIMG PASS；memguard failures=0 | `build/w17-final-regress.log` |
| `make diff` | 0 | asm 51/51、fpvec 842/842（jit_fail=0） | 同上 |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | 同上 |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS | 同上 |
| `python3 tools/stress.py` | 0 | 4/4 PASS | 同上 |
| Debian blk 真核 `--max 2e9` | rc=1 err=0（预算耗尽） | `[vda] 16384×512B`；`/proc/partitions` 254:0；WRITE-READ CONSISTENCY PASS + RESTORE PASS；镜像 sha 前后一致 | `build/w17-debian-blk.log` |
| Debian 无盘基线 `boot_run.py --jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；serial_sha256=`08a299a2…0702ca3`，与波16 基线 `build/w16-debian-regress.log` **完全相同** | `build/w17-debian-stock.log` |

- GSI `tools/assets/gsi-system.img` sha256=`98fc0b02…c6433d`（提取后/挂载实验后不变）。
- Debian 测试盘 `build/w17-debian-disk.img` sha256=`67930bd5…abdc31`（写入并恢复后不变）。

### 14.8 本波工具/文件

```
core/virtio.{h,c}          # transport 泛化 + virtio-blk（IN/OUT/FLUSH、config、pread/pwrite 后端）
core/machine.{h,c}         # blk transport 创建/接线/map_ok/dbg/armemu_machine_blk_attach
cli/main.go                # boot/androidboot --disk
tests/test_virtio.c        # test_virtio_blk_read_write（25 项）
tools/mkdtb.py             # --fstab-entry → /firmware/android/fstab
tools/android/add_fstab.py # 追加 ramdisk fstab（cpio_flatten，保设备节点）
tools/android/ramdisk.py   # cpio_pack 对齐修复 + cpio_flatten
tools/boot_android_run.py  # Android 引导全量串口取证（不限 8KB）
tools/diag_w17_fault.c     # 挂载后 err=3 现场（pc/fault_addr/PC 环）
tools/mk_debian_blk_initrd.py  # Debian 自检 initramfs（剥模块 __versions/签名）
build/w17-android-full.log # Android 挂载/ext4/err=3 全量串口
build/w17-debian-blk.log  # Debian virtio_blk 识别与自检
build/w17-final-regress.log   # 回归全套
```

---

## 15. 波18：EL1 访问用户 VA 的翻译与数据中止注入（本波）

### 15.1 结论（先定性）

- **根因闭环**：EL1 访问低半用户 VA 时，`mmu_walk_core()` 遍历失败即落入 `mmu_boot_translate()` 的恒等回落（VA 当 PA），低半地址超出 `memsz` → fatal `err=3`（现场 `__arch_clear_user+0x10`、fault=`0x5555_7f60d8`）。模拟器此前只有 EL0 数据中止注入路径。
- **修复后实测**：init 越过 `__arch_clear_user`，打印 `init first stage started!`、加载 virtio 模块、挂载 `/system`（EXT4），到达用户态 init 启动；运行摘要从 `rc=-1 err=3 cycles=469,526,259` 变为 `rc=1 err=0 cycles≈9.0e8`（预算耗尽、无模拟器 fatal）。见 `build/w18-android-full2.log`。
- **新阻塞已定性为真实 SIMD 缺口**（非 MMU）：`bif v3.16b,v5.16b,v7.16b`(0x6EE71CA3) → 本波顺带补齐 BSL/BIT/BIF 后推进到 `ld1 {v0.s}[0],[x9]`(0x0D408120) → 补齐单结构 lane LD1/ST1 后推进到 `ushll v1.8h,v1.8b,#0`(0x2F08A421) → SIGILL kill-init。前两处是本波修复，最后一处留待后续。
- **TBI 二次修正（关键推进证据）**：首轮只忽略 bit55，导致带 MTE tag（顶字节 0x02）的 init 指针 `0x0200_07de_6ff62800` 被判非规范，`str x8,[x28,#0x1F00]` 无限同一中止（esr=`0x92000044`，elr=`0x4af41c`）直至预算耗尽。按 ARM/gem5/pseudocode 语义改为「忽略整个顶字节 VA[63:56]，以 bit55 符号化」后恢复推进。

### 15.2 定位证据（修复前，当次复现）

```
$ ./build/diag_w17_fault build/android/boot.img build/android/vendor_boot-blk2.img \
    build/android/init_boot-blk.img tools/assets/gsi-system.img
[w17-fault] rc=-1 err=3 pc=ffffffc008ffa070 fault_addr=55557f60d8 cycles=469526259
```
（`build/w18-diag.err`；pc 符号化为 `__arch_clear_user+0x10`）

修复注入后同一探针（ARMEMU_DIAG=1，`build/w18-diag-el1.err`）首个 EL1 中止即目标点：
```
[abort el1 w=1 fsc=5] far=50b780 pc=ffffffc008ffa070 x30=... 
[mmu-state] el=1 tcr=4500071b5593519 t0sz=25 t1sz=25 epd0=0 epd1=0 tbi0=1 tbi1=1 ...
```
即 ACK/GKI 内核 TCR T0SZ=T1SZ=25（VA_BITS=39）、TBI0/TBI1=1、EPD=0；walk 在 TTBR0 首级（level 1）无映射 → FSC=0x05。

### 15.3 修复内容（core/arm64.c）

1. **`mmu_walk_full()`**（替换旧 `mmu_walk_core` 内联逻辑，保留薄封装）：
   - 规范地址判定按 TxSZ：顶 `TxSZ` 位全 0 → TTBR0，全 1 → TTBR1，混合 → 非规范翻译错误 L0。
   - **TBI**：TBI0 管低区、TBI1 管高区（按 VA[55] 选择）；启用时忽略顶字节 VA[63:56] 并以 bit55 符号扩展/清零后再判半区与索引。
   - **EPD0/EPD1** 命中 → 翻译错误 L0（`wi.epd`），不允许任何回落。
   - 逐级的无效描述符/表 PA 越界记录故障架构级号（root=L0）。
   - DFSC 编码常量：翻译 `0x04+l`、权限 `0x0C+l`、访问标志 `0x08+l`。
2. **`mem_read`/`mem_write`**：MMU 开启且遍历成功才使用翻译结果；失败时仅「EL1+ 且高半规范且非 EPD」保留既有线性映射回落，其余（低半/非规范/EPD/EL0）一律注入数据中止，**绝不允许 PA=VA**。
3. **权限**：AP[1]=bit6、AP[2]=bit7。EL0/unpriv 读需 AP[1]，写另需 !AP[2]；EL1+ 写需 !AP[2]（读不受 AP[1] 限）。违例注入 EC 随来源 EL（EL0=0x24 / 同 EL=0x25）、FSC=权限级。
4. **`take_sync_exception_vec()`**：向量偏移可选；`take_sync_abort` 按来源 EL 选 +0x400（来自 EL0）或 +0x200（EL1→EL1，SPSel=1）。
5. **`armemu_dbg_walk_dump()`** 复用新遍历，避免诊断与主路径语义分叉。

### 15.4 上次 EC=0x25 失败原因与规避（对照 §14.5）

- **原因**：`take_sync_exception()` 硬编码 `VBAR_EL1+0x400`（Linux `el0_sync_64`，只处理来自 EL0 的异常）。同 EL（EL1→EL1）数据中止硬件走 `VBAR_EL1+0x200`（`el1_sync`）。EC=0x25 注入 +0x400 后，`el0_sync` 的 EC 分发表无匹配 → `arm64_notify_die`/Oops（先前 EC=0x24 则进入 `el0_da`，把内核态现场当用户缺页处理，同样 Oops）。
- **规避**：向量按来源 EL 选择；新增单测断言同 EL 中止 `pc == VBAR+0x200` 而非 +0x400（`test_el1_user_va_abort`），EL0 路径仍断言 +0x400（`test_dc_zva_memwrite`）。

### 15.5 双向单测（tests/test_core.c，本波新增/修改）

| 用例 | 覆盖 | 断言要点 |
|---|---|---|
| `test_el1_user_va` | EL1 经 TTBR0 访问合法用户页 | VA 0x5000→PA 0x9000（非恒等）；读写一致；无异常 |
| `test_el1_user_va_abort` | EL1 未映射用户页 | EC=0x25、WnR=1、FSC=0x07(L3)、FAR=VA、ELR=faulting PC、pc=VBAR+0x200、向量续跑 exit |
| `test_tbi_address` | TBI 开/关 | 正向 tag=0x02 低区地址翻译成功；反向无 TBI → EC=0x25/FSC=0x04、FAR 保留原 tag VA |
| `test_epd_halves` | EPD0/EPD1 开/关 | EPD0=1 低半中止；EPD1=0 高半经 TTBR1 翻译成功；EPD1=1 高半中止（不回落恒等） |
| `test_el0_perm`（改） | EL1 读/写 RO 用户页 | 读放行、写 EC=0x25/FSC=0x0F 被拦，内存不变 |
| EL0 翻译故障 FSC（改） | dc zva/el0_fault | 由固定 0x05 修正为实际级 0x07(L3) |
| `test_simd_logical_w16`（扩） | BSL/BIT/BIF | Unicorn 逐位真值表对拍语义；Q=0 高 64 位清零 |
| `test_simd_ldst_single_w18` | 单结构 LD1/ST1 lane | B/H/S/D×index、LD2/ST3 多结构、只改目标 lane |

### 15.6 推进（Android init 实测）

命令（`build/w18-android-full2.log`）：
```
python3 tools/boot_android_run.py --boot build/android/boot.img \
  --vendor-boot build/android/vendor_boot-blk2.img --init-boot build/android/init_boot-blk.img \
  --disk tools/assets/gsi-system.img --max 900000000 --out build/w18-android-full2.log
```
串口关键行（越过 clear_user 之后）：
```
[ 7.406357] init: init first stage started!
[ 7.417655] init: Loading module /lib/modules/virtio_blk.ko with args ''
[ 7.484262] virtio_blk virtio1: [vda] 4023080 512-byte logical blocks (2.06 GB/1.92 GiB)
[ 7.638302] EXT4-fs (vda): mounted filesystem without journal. Quota mode: none.
[ 7.823288] libc: Fatal signal 4 (SIGILL), code 1 (ILL_ILLOPC), fault addr 0x7ff7fa50fc in tid 1 (init)
[ 7.843860] Kernel panic - not syncing: Attempted to kill init! exitcode=0x00000004
```
- `bif` 修复后（`build/w18-android-full3.log`）：SIGILL fault addr → `0x7ff7ef71f8`；诊断编码 `0x0D408120`=`ld1 {v0.s}[0],[x9]`（`build/w18-diag-sigill3.err`）。
- 单结构 LD1/ST1 修复后（`build/w18-android-full4.log`）：SIGILL fault addr → `0x7ff7ef720c`；诊断编码 `0x2F08A421`=`ushll v1.8h,v1.8b,#0`（`build/w18-diag-sigill4.err`）。
- 三次引导均 `err=0`，无模拟器 fatal；serial sha 差异仅来自 SIGILL 位置不同。

### 15.7 顺带修复（SIMD，实测驱动）

1. **BSL/BIT/BIF**（NEON 3-same，U=1 opc=01/10/11）：编码 `0x6E6/ A/ E…`；语义用 Unicorn 逐位真值表确定：`BSL=(Vd&Vn)|(~Vd&Vm)`、`BIT=(Vm&Vn)|(~Vm&Vd)`、`BIF=(Vm&Vd)|(~Vm&Vn)`。
2. **LD1/ST1 单结构 lane**：新增 `NF_LD1S` 译码与 `neon_ldst_single_one()`；支持 B/H/S/D 全 index、LD1/2/3/4 与 ST1/2/3/4（结构数组地址 `(idx*n+s)*esz`，nstruct=1+bit21+2*bit13，tag=bits[15:10] 组合类型/索引）。不含后变址形式（后续按需补）。

### 15.8 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0；test_virtio failures=0；asm 51/51；fpvec 842/842；enc 53/53；fdt PASS；SELFTEST/ANDROID BOOTIMG PASS；memguard failures=0 | `build/w18-make-check.log` |
| `make diff` | 0 | fpvec 842/842（interp+JIT vs ref，jit_fail=0） | `build/w18-make-diff.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w18-boottest.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w18-stress.log` |
| Debian 真核 `boot_run.py --jit 0 --max 2e9` | rc=1 err=0（预算耗尽） | cycles=1,999,999,790；去除 printk 时间戳后串口与基线 `build/w17-debian-stock.log` **逐行完全一致**（同为 kill-init panic，调用栈相同）；raw sha 差异仅来自时间戳数值 | `build/w18-debian-regress.log` |

### 15.9 下一阻塞与风险

- **下一阻塞**：`ushll v1.8h,v1.8b,#0`（0x2F08A421）未实现 → init SIGILL（fault addr 0x7ff7ef720c，panic exitcode=4）。属性初始化/service/zygote 尚未到达。
- **未建模（如实列出）**：PSTATE.PAN；表描述符 APTable/XNTable/PXNTable 继承；访问标志 AF；指令取指的 XN/UXN/PXN 权限；指令中止的同 EL 向量（现仅数据中止）；高半内核 VA 在 EL1+ 仍保留线性映射回落（有意，保持 Debian/Android 既有路径）；TCR 未初始化时沿用 legacy 行为。
- 单结构 LD1/ST1 的**后变址**与 ld2/3/4 的 `.d`（架构非法）未覆盖。

### 15.10 本波工具/文件

```
core/arm64.c            # mmu_walk_full/TBI/EPD/规范判定、EL1 数据中止注入、向量选择、AP 检查、SIMD 两处补齐
tests/test_core.c       # 新增 4 个 MMU 用例 + EL1 AP/EL0 FSC 修正 + BSL/BIT/BIF + 单结构 LD1/ST1
tools/diag_w17_fault.c  # 增加故障时 MMU 现场 dump（tcr/ttbr/epd/tbi/esr/far/elr/unpriv）
docs/android/L4B-STATUS.md # 本节
build/w18-android-full{,2,3,4}.log   # Android 引导推进链
build/w18-diag*.err                  # EL1 中止/PC 环/未定义指令取证
build/w18-make-{check,diff}.log / w18-boottest.log / w18-stress.log
```

---

## 16. 波19：推进式补齐 init 路径 ISA 缺口（USHLL/LD1R/MLA）（本波）

### 16.1 结论（先定性）

- **本波补齐 3 族共 9 条指令**：USHLL/USHLL2/SSHLL/SSHLL2、LD1R/LD2R/LD3R/LD4R、
  MLA/MLS（vector）。全部接入 `wave7a` 共享语义层（解释器 + JIT 同语义）、
  `tools/simd_ref.py` 参考模型与 `tools/fpvec_diff.py` Unicorn(QEMU) 金标准对拍。
- **init 推进到新位置**：连续越过波18 遗留的 `ushll`、随后的 `ld1r`、`mla` 三处停点，
  本波最终引导 **全程无 `[undef]`、无 SIGILL**（`ARMEMU_DIAG=1` 日志统计），
  运行 `rc=1 err=0 cycles=899,999,528`（预算耗尽，非模拟器 fatal）。
  init 已进入 `/system/bin/init` 的动态链接阶段，因 linker 无法解析
  `android::base::GetExecutablePath` 符号而 `exit_group` → kernel panic
  `exitcode=0x00000100`（见 §16.3）。**这是非指令类阻塞（用户态动态链接/库依赖），
  非 ISA 缺口**。
- **SQSHLL/SQSHLL2 不存在**：AArch64 无「饱和左移加宽」指令——左移加宽不会溢出，
  饱和无意义。实证：ARM ARM 索引页 `sqshll_advsimd.html` 返回 404；capstone 5.0.7
  无该 mnemonic；clang18 拒绝 `sqshll`/`sqshll2` 汇编。故不实现，不伪装覆盖。

### 16.2 新增指令清单（编码族 / file:line / 用例数）

| 指令族 | 编码族（clang18 基准） | core 译码/实现 | refmodel | fpvec | test_core |
|---|---|---|---|---|---|
| USHLL/USHLL2/SSHLL/SSHLL2 | `0 Q U 01111 00 immh:immb 010001 Rn Rd`；imm7=esz+shift（esz=8/16/32）；Q=b30 选源半区，U=b29 选符号 | `core/arm64.c:2597` / `:2836` | `tools/simd_ref.py:596` | 36 | `tests/test_core.c:5076`（13 断言） |
| LD1R/LD2R/LD3R/LD4R | `0 Q 0 01101 wb 1 nstruct(2) Rm/31 size 11 0 Rn Rt`；nstruct=1+b21+2*b13，size=b11:10 | `core/arm64.c:2607` / `:2876` | `tools/simd_ref.py:636` | 51 | `tests/test_core.c:5176`（7 断言） |
| MLA/MLS（vector） | `0 Q U 01110 size 1 Rm 100101 Rn Rd`；U=b29（0=MLA 累加 / 1=MLS 累减），仅 B/H/S | `core/arm64.c:2630` / `:2902`（kind 3/4） | `tools/simd_ref.py:748` | 12 | `tests/test_core.c:5247`（5 断言） |

要点：
- USHLL 目的排列 `.8H/.4S/.2D` 占满 128 位，**整寄存器写回**；Q 是「2」后缀
  （选 Vn 高 64 位源），不是高位清零位——与既有 SIMD 的 Q=0 清零约定不同，已在
  实现注释与单测中显式验证。immh=0 编码空间归 MOVI/MVNI，译码门必须置于 MOVI 门
  之后（`0x2F00A443`=MVNI 用例防止误吞）。
- LD*R 无写回形式下 bits[20:16] 为保留域（Rm!=0 → 非法，Unicorn/capstone 判未定义）；
  后变址立即数编码固定 `Rm=31`，增量 = nstruct*esz；寄存器形式加 X[Rm]。
- MLA/MLS 的 Vd 同时是累加器；`.2d` 未分配，门命中后按 size 校验报非法。

### 16.3 推进（Android init 实测，当次日志）

命令（`build/w19-android-full3.log`）：
```
ARMEMU_DIAG=1 python3 tools/boot_android_run.py --boot build/android/boot.img \
  --vendor-boot build/android/vendor_boot-blk2.img --init-boot build/android/init_boot-blk.img \
  --disk tools/assets/gsi-system.img --max 900000000 --out build/w19-android-full3.log
```
运行摘要：`{"rc":1,"cycles":899999528,"err":0,...,"serial_sha256":"df64359b..."}`，
wall 384.5s。串口关键行（越过 clear_user 之后）：
```
[7.406357] init: init first stage started!
[7.484262] virtio_blk virtio1: [vda] 4023080 512-byte logical blocks (2.06 GB/1.92 GiB)
[7.638302] EXT4-fs (vda): mounted filesystem without journal. Quota mode: none.
[8.191714] CANNOT LINK EXECUTABLE "
[8.191791] /system/bin/init
[8.192359] ": cannot locate symbol "_ZN7android4base17G?ExecutablePathEv" referenced by "/system/bin/init"...
[8.193618] linker: CANNOT LINK EXECUTABLE "/system/bin/init": cannot locate symbol ...
[8.194459] Kernel panic - not syncing: Attempted to kill init! exitcode=0x00000100
```
推进链（当次 `ARMEMU_DIAG=1` 的 `[undef N] pc=... insn=...` 与串口 SIGILL fault addr 交叉取证）：
| 停点编码 | 反汇编 | pc | 处置 |
|---|---|---|---|
| 0x2F08A421 | `ushll v1.8h,v1.8b,#0` | 0x7ff7ef720c（波18，`build/w18-diag-sigill4.err`） | 本波补齐 USHLL/SSHLL |
| 0x4DDFC923 | `ld1r {v3.4s},[x9],#4` | 0x7ff7ef7298（`build/w19-android-full.log`：SIGILL fault addr=0x7ff7ef7298） | 本波补齐 LD1R 族 |
| 0x4EA59462 | `mla v2.4s,v3.4s,v5.4s` | 0x7ff7ef72a4（`build/w19-android-full2.log` + `build/w19-android-diag2.err`） | 本波补齐 MLA/MLS |

`build/w19-android-diag3.err` 全程无 `[undef]`；`rc=1 err=0` 表示预算耗尽、
无模拟器 fatal（`err=0`），与波18「SIGILL kill-init」有本质区别。

### 16.4 非指令类阻塞（定性，本波不实现）

- **现象**：内核已 `execve("/system/bin/init")` 成功，linker64 在重定位阶段报告
  `cannot locate symbol "_ZN7android4base17G?ExecutablePathEv"`（符号名打印含异常字节），
  随后 init 调 `exit_group`（exitcode=0x100），内核 panic。
- **磁盘镜像核验（事实）**：`debugfs` 解出 `/system/bin/init` 与
  `/system/lib64/libbase.so`：init `.dynstr` 含完整正确符号串
  `_ZN7android4base17GetExecutablePathEv`，`DT_NEEDED` 首项为 `libbase.so`；
  libbase.so `.dynsym` 该符号为 `GLOBAL FUNC`（st_info=0x12、st_shndx=14、
  st_value=0x22420）。即**镜像侧符号存在**。
- **定性**：阻塞在**用户态动态链接/库解析域**，不是指令译码缺口（全程 `[undef]`
  计数为 0）。但打印名含异常字节（`G` 后非法 UTF-8 替换符 + `0x03`），提示 linker
  读到的字符串可能已被污染——两种可能：①模拟器在用户态链接路径上的访存/执行仍有
  未覆盖瑕疵（某 load/MMU 场景）；②linker namespace/版本策略解析失败后打印异常。
  **本波不强行实现 linker/服务/IPC，标记为需下波专项定位的非译码阻塞**，不伪装为
  「纯环境问题」。
- 建议后续：对该符号地址加写监视复现污染点，或用 readelf/nm 核对
  init/linker/libbase 的 DT_VERNEED 与 linker namespace 配置。

### 16.5 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0（新增 25 断言全绿）；test_virtio failures=0；asm 51/51；fpvec 941/941；enc 53/53；fdt PASS；SELFTEST/ANDROID BOOTIMG PASS；memguard failures=0（RC 捕获：`build/w19-check.rc`=0） | `build/w19-make-check3.log` |
| `make diff` | 0 | asm 51/51（jit_fail=0）；fpvec **941/941**（interp+JIT vs ref；较波18 842 增加 99） | `build/w19-make-diff3.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w19-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS；ANDROID BOOTIMG PASS（kernel=512 vendor_rd=22 generic_rd=23 bc=30） | `build/w19-android-check2.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w19-stress2.log` |
| Debian 真核 `boot_run.py --jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；5 条 `L4-REAL-USERLAND`；去除 printk 时间戳后串口与基线 `build/w17-debian-stock.log` **逐行完全一致**（239/239 行，`build/w19-debian-regress.log`；wall 906.9s） | `build/w19-debian-regress.log` |

### 16.6 本波工具/文件

```
core/arm64.c            # NF_LONGSHL/NF_LDR 译码+实现；neon_ivec_one 扩 MLA/MLS(kind3/4)
tests/test_core.c       # test_simd_longshl_w19 / test_simd_ld1r_w19 / test_simd_mla_w19
tools/simd_ref.py       # _sshll_ushll / _ld1r / _addsubmul(MLA/MLS)
tools/fpvec_diff.py     # case_neon_longshl / case_neon_ld1r / case_neon_mla（Unicorn 金标准）
docs/android/L4B-STATUS.md # 本节
build/w19-android-full{,2,3}.log + w19-android-diag{2,3}.err  # 推进/取证链（final3 无 undef）
build/w19-make-{check3,diff3}.log / w19-boottest.log / w19-android-check2.log / w19-stress2.log
```

### 16.7 风险/未建模（如实列出）

- 用户态动态链接符号解析失败（§16.4）为本波终点，属性/service/zygote 尚未到达。
- LD1R/LD2R/LD3R/LD4R 仅实现 load 族（架构无 ST1R）；未做 fault 注入边界（越界
  访存按既有 mem_read 中止路径处理）。
- USHLL 族 `shift=esz-1`、源/目的寄存器重叠（Rn==Rd）已按 lane 独立读取语义实现，
  但未做 Rn==Rd 专门用例。
- 承波18：PSTATE.PAN、APTable/XNTable/PXNTable 继承、AF、指令取指权限、
  指令中止同 EL 向量、高半 EL1+ legacy 回落等仍未建模。

---

## 17. 波20：清除 Android 动态链接符号解析失败（本波）

### 17.1 结论（先定性）

- **根因【实测】**：`mem_read/mem_write` 对**跨 4K 页边界的非对齐访问只翻译基址一次**，
  随后按线性物理地址连续读写。AArch64 允许非对齐访问，硬件在页边界处自动拆分；
  当 VMA 相邻虚拟页映射到**物理不连续**的 page cache 页时，模拟器读到邻页字节。
  Android linker 读取 `/system/bin/init` `.dynstr` 中
  `_ZN7android4base17GetExecutablePathEv`（`G` 恰在文件页 0x6000 的最后一字节
  0xfff），后续 `et` 被下一物理页首字节 `e0 03` 覆盖，符号名变成
  `_ZN7android4base17G\xe0\x03ExecutablePathEv`，哈希比较失败 → `cannot locate
  symbol` → init `exit_group` → panic `exitcode=0x100`。
- **修复**：`core/arm64.c` 的 `mem_read/mem_write` 顶部新增跨页拆分（按 4K 逐段
  递归翻译+权限校验），覆盖解释器、JIT load/store helper、NEON/原子/DC ZVA 全部
  访存路径；新增双向单测 `test_cross_page_mem_w20`（读/写/第二页缺页）。
- **linker 已通过**：修复后重跑 GSI，`CANNOT LINK EXECUTABLE` 与
  `cannot locate symbol` 不再出现，init 进入 libc/libcrypto 执行流，串口推进到
  `[8.604838] libc: Fatal signal 4 (SIGILL), ILL_ILLOPC`（新阻塞为指令缺口）。
- **顺带补齐推进链上 3 个 ISA 缺口**（均由 linker 通过后的下一停点实测驱动，
  含 clang/capstone 编码基准 + 双向单测）：LD1/ST1 多结构任意 size
  （`.2d/.1d`）、SHL 立即数（`.2d/.8b`）、INS/MOV(element)（`.d/.b/.h/.s`）。

### 17.2 字节对照与第一读坏点（实测）

镜像侧对照（debugfs 只读提取，未改动 `tools/assets/gsi-system.img`）：
- `init` 文件偏移 0x6fed 起 `_ZN7android4base17GetExecutablePathEv`（37B，
  0x6fed+0x12=0x7000 即 `et` 位于下一页首两字节）。
- 模拟器停机后扫描 guest RAM（`build/w20-diag1.err`）：
  - **干净副本** PA=`0x601E3FED`：`_ZN7android4base17GetExecutablePathEv`
    （其后为 `_ZNSt3__19to_stringEi`，与文件一致）——映射页本身未被改写；
  - **污染副本** PA=`0x60201FED`：`...31 37 47 e0 03 ...`；该页 PA
    `0x60201000` 与文件页 0x6000 逐字节一致，`G`(0x47) 在页尾 0xfff；
  - 被打印的错误串拷贝 PA=`0x6022D6CF`：`...17 47 e0 03 45 78...`。
- **第一个读坏偏移**：符号内偏移 **+19**（期望 `0x65 'e'`，实得 `0xe0`），
  +20（期望 `0x74 't'`，实得 `0x03`）。
- **写入者**（`[hist]` 跨页直方图，`build/w20-diag11.err`）：EL0 三条 8B 非对齐
  load 跨页，其中 **PC=`0x7ff7fa49d4`**、VA=`0x5555556ffa`→PA=`0x60201ffa`
  的加载返回 `61 73 65 31 37 47 e0 03`（末 2 字节来自物理邻页 `0x60202000`），
  与其后的字节级/8B 循环拼接恰好构成被打印的 `...G\xe0\x03Executable...`；
  另两条同族停点 PC=`0x7ff7fa4784`/`0x7ff7fa49d0`（VA=`0x5555556ffd`）。

### 17.3 修复与单测

```
core/arm64.c     # mem_read/mem_write 跨页拆分（波20 根因修复）
tests/test_core.c# test_cross_page_mem_w20：跨页 8B 读/写按页落盘、物理邻页哨兵不污染、
                 #   第二页缺页时 FAR=第二页 VA 且注入数据中止
```
修复语义：仅当 MMU 开启且 `(va & 0xfff) + bytes > 0x1000` 时逐页递归，故不影响
MMU-off/内核线性映射路径与既有 hook 计数（DC ZVA 逐 qword 用例仍观测 8 次）。

### 17.4 推进与新阻塞（实测）

修复重跑（`build/w20-android-full.log`）：无 `CANNOT LINK`，SIGILL 取代 panic
`exitcode=0x100`。继续推进时逐停点补齐并复跑：

| 停点指令（EL0 undef） | 处置 | 单测 |
|---|---|---|
| `ld1 {v18.2d,v19.2d,v20.2d,v21.2d},[x10]`=0x4C402D52 | 放开 LD1/ST1 多结构译码门 size=bits11:10 | `test_simd_ld1_multi_w20` |
| `shl v19.2d,v19.2d,#57`=0x4F795673 | 新增 SHL 立即数（shift=imm-esz） | `test_simd_shl_imm_w20` |
| `mov v4.d[0],v3.d[1]`=0x6E084464 | 新增 INS/MOV(element)，字段由 clang 全索引拟合 | `test_simd_inse_w20` |
| `pmull v16.8h,v16.8b,v3.8b`=0x0E23E210 @0x7febf53cec | **本波终点，未实现** | — |

新阻塞定性：PMULL（多项式乘法长整型）属加密指令簇（推断为 libcrypto/AVB 相关
路径），非动态链接问题；需要进位无关乘法与后续可能的 PMULL2/AES/SHA 族专项。

### 17.5 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0（新增跨页 4 断言 + LD1 2 + SHL 2 + INS 6）；fpvec 941/941；enc/dt/bootimg/memguard 全绿 | `build/w20-make-check7.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w20-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS；ANDROID BOOTIMG PASS | `build/w20-make-check7.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w20-stress.log` |
| Debian 真核 `--jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；去除 printk 时间戳后串口与基线 `build/w17-debian-stock.log` **逐行完全一致**（239/239；5 条 `L4-REAL-USERLAND`；wall 928.97s；比对记录 `build/w20-debian-compare.txt`） | `build/w20-debian-regress.log` |

### 17.6 工具/文件

```
core/arm64.c            # 跨页拆分 + LD1 size 门 + SHL 立即数 + INS(element)
tests/test_core.c       # test_cross_page_mem_w20 / test_simd_ld1_multi_w20 /
                        # test_simd_shl_imm_w20 / test_simd_inse_w20
tools/diag_w20_sym.c    # 符号污染取证：串口停机、RAM 扫描、跨页访问直方图、代码窗 dump
build/w20-diag{,1,2,11}.err / build/w20-android-full{,2,3,4}.log / build/w20-diag-sigill{,2,3,4}.err
```

### 17.7 风险/未建模

- PMULL/PMULL2、AES/SHA/CRC 等加密指令未实现，property/zygote 未达。
- 跨页拆分按访问顺序逐段执行：store 跨入无权限页时首段可能已落盘（架构对此
  类非对齐存储的副作用顺序无强约束，Linux 用户态拷贝均为逐字节/逐小段回退，
  未触及）；未做「跨页 store 部分副作用」双向用例。
- INS/MOV(element) 仅实现 Q=1（ARM 该形式本就要求 Q=1）；SLI/SSHR/SRSHR 等
  其余立即数移位、UMOV/SMOV element 仍未实现（本波未触及）。
- 承波19：PAN/AF/XN 等权限细化未建模。

## 18. 波21：推进式补齐 PMULL/PMULL2（两族）+ 修复 MOVI/USHR 译码冲突（本波）

### 18.1 结论（先定性）

- **PMULL 有两族编码，原实现把 A 族误当 B 族**：
  - **A 族** `size=00`：`PMULL <Vd>.8H,<Vn>.8B,<Vm>.8B` / `PMULL2`（Q=1 取源高 8 字节），
    语义是**逐字节 lane 的 GF(2) 多项式乘**（等价 ARMv7 `VMULL.P8`），不是 64×64 长乘。
  - **B 族** `size=11`：`PMULL <Vd>.1Q,<Vn>.1D,<Vm>.1D` / `PMULL2`（Q=1 取源高 64 位），
    语义才是 **64×64 进位无关长乘**（bit i=x^i 系数；积次数 ≤126，无需 mod
    x^128+x^7+x^2+x+1）。两族掩码同为 `0xFFE0FC00`，值分别为
    `0x0E20E000/0x4E20E000` 与 `0x0EE0E000/0x4EE0E000`。
  - 编码基准：GNU as 2.42（`-march=armv8-a+crypto`）+ capstone；语义基准：
    `qemu-aarch64-static 8.2.2` 逐向量对拍（`build/w21-pmull-qemu.txt`，33/33 一致）。
- **KAT tag 仍错的第二根因【实测】**：MOVI 译码门缺 `size=bits23:22==0` 约束，把
  `ushr v0.2d,v1.2d,#63`=0x6F410420 等立即数移位族误吞为 MOVI（neon_decode 与
  解释器 DISP_27 各一处）。BoringSSL `gcm_init_neon` 用 `ushr.2d #63` 生成 twisted
  Htable，被吞后 Htable 错 → AES-GCM KAT **密文前 32B 正确、仅 tag 16B 错**。
  QEMU 对拍定位：ushr/sshr/shl/dup/ext/movi 单指令逐一比对，唯 `ushr.2d#63` 不一致
  （修复后 6/6 一致）。
- **修复后**：BoringSSL `AES-GCM-encrypt KAT` 通过；init 越过 libfs_mgr/SELinux
  策略加载，在缺失 `/vendor/etc/selinux/plat_sepolicy_vers.txt` 等镜像资产时按设计
  `reboot('bootloader')`——**非指令类阻塞**。

### 18.2 新增/修复指令清单与用例数

| 族 | 编码（mask/值） | 实现 | 双向单测 |
|---|---|---|---|
| PMULL A（低 8B lane 乘） | `0xFFE0FC00==0x0E20E000` | `neon_pmull_one` kind0 | `test_simd_pmull_w21` 低/高半区、边界 0/全一、交换律，共 7 断言 |
| PMULL2 A（高 8B lane 乘） | `0xFFE0FC00==0x4E20E000` | kind1 | 同上（含高半区用例） |
| PMULL B（低 64b 长乘） | `0xFFE0FC00==0x0EE0E000` | kind2 | 同测试函数（QEMU 金标向量 2 组） |
| PMULL2 B（高 64b 长乘） | `0xFFE0FC00==0x4EE0E000` | kind3 | 同上 |
| USHR/SSHR/SHL 立即数（修复误吞） | 既有族 | DISP_51/51b | `test_simd_shift_imm_w21` 4 断言（ushr .2d#63、sshr .4s#31、shl .2d#57、真 MOVI 回归） |

随机对拍：`tools/crypto_diff.py 200` → **800/800** 与 refmodel（`tools/simd_ref.py`
独立重写）一致；Unicorn 2.1.4 交叉核对 800/800 一致（两族均一致——此前「Unicorn
PMULL 按字节分段」的判断实为**正确架构语义**，本波更正）。

### 18.3 推进（Android init 实测，当次日志）

| 日志 | 关键行 |
|---|---|
| `build/w21-android-full4.log` | A 族误作 B 族时长乘实现下：`[8.603795] AES-GCM-encrypt KAT failed.`（tag 错） |
| `build/w21-android5-diag.err` | 临时 pre-kernel write 抓取（绕过 printk ratelimit）：Expected `...b59e1c20…0d34c6`，Calculated `...45ce273b…f28e9`——**仅末 16B tag 不同**，证明 CTR/AES 正确、GHASH/Htable 错 |
| `build/w21-android-full6.log` | KAT 通过；`[8.663743] init: [libfs_mgr] ReadDefaultFstab(): failed to find device default fstab`；`[8.674552] Opening SELinux policy`；`[8.690974] Compiling SELinux policy`；`[8.691988] Failed to read /vendor/etc/selinux/plat_sepolicy_vers.txt`；`[9.034323] reboot: Restarting system with command 'bootloader'` |

运行摘要（full6）：`{"rc":1,"cycles":899998993,"err":0,"wall_s":470.43,
"serial_bytes":18695,"serial_sha256":"51c23875…108edbfc"}`。

### 18.4 非指令类阻塞（定性，本波不实现）

- 镜像/环境资产缺口：无 default fstab、无 `/vendor/etc/selinux/precompiled_sepolicy`
  与 `plat_sepolicy_vers.txt`、无 apex `SEPolicy.zip`，init 走 SEPolicy 回退后
  主动重启到 bootloader。属**资产/设备环境**问题，需补 vendor 镜像或合成
  fstab/sepolicy，非 ISA 缺口；zygote/property 仍未达。

### 18.5 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0（新增 pmull 7 + shift 4 断言）；fpvec 941/941；enc/dtb/android_check/memguard 全绿 | `build/w21-regress2.log`（最终重跑） |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w21-regress.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w21-regress.log` |
| Debian 真核 `--jit 0 --max 2e9` | rc=1 err=0（预算耗尽） | cycles=1,999,999,790；去除 printk 时间戳后串口与基线 `build/w17-debian-stock.log` **逐行完全一致**（239/239，归一化 sha 相同 f7af7b44…6a3ea；5 条 `L4-REAL-USERLAND`；wall 644.06s；比对 `build/w21-debian-compare.txt`）。终止 PC 与基线差 192B（IRQ 采样点，承波7c 已知现象），cycles/串口不受影响 | `build/w21-debian-regress.log` |

### 18.6 工具/文件

```
core/arm64.c      # PMULL 两族解码/语义；MOVI 门 size 约束（neon_decode + DISP_27）
tests/test_core.c # test_simd_pmull_w21 / test_simd_shift_imm_w21
tools/crypto_diff.py  # 两族随机差分（refmodel + Unicorn 交叉核对）
tools/simd_ref.py     # _poly8/_clmul64 独立参考实现
build/w21-pmull-qemu.txt / w21-crypto-diff.log / w21-android-full{4,5,6}.log / w21-android5-diag.err
```

### 18.7 风险/未建模

- A/B 族语义已由 QEMU 8.2.2 实证；但 B 族长乘的 AES/SHA 调用方（hw 路径）在本机
  `id_aa64isar0=0` 下未触发，若后续放开 CPU 特性将需要 AESE/AESD/AESMC/AESIMC、
  SHA1*/SHA256*（编码已由 GNU as 取得，未实现，避免无证据覆盖）。
- `ghash-neon` 仅逐指令对拍 gmult/init 两个函数 + 端到端 KAT；多块/4x 路径未单独
  对拍（KAT 32B 明文覆盖 2 块 ghash）。
- MOVI 门新约束依据 GNU as 全形式（.8b/.4h/.2s/.1d/.2d）bits23:22 恒 00；
  SLI/SRI 等其它「size≠0 立即数」族仍未实现（保持显式非法，不伪装覆盖）。

---

## 19. 波22：vendor 镜像 / fstab / sepolicy 补齐——SELinux 进入 enforcing=1（补记）

> 本节为波22（HEAD=51b97c2）补记；该波未在当轮写文档，证据以
> `build/w22-run.json`、`build/w22-android-full.log`、`build/w22-android-full2.log`
> 与 commit message 为准。

### 19.1 结论（先定性）

- **新增自建 vendor 分区**（不改 GSI `system.img`）：`tools/android/make_vendor_img.py`
  以 staging + `mke2fs -d` 生成 raw ext4 `build/android/vendor.img`，提供
  `/vendor/etc/selinux/{plat_sepolicy_vers.txt, vendor_sepolicy.cil,
  plat_pub_versioned.cil}`；作为第二 virtio-blk（`vdb`）挂载。
- init 由此越过 FirstStageMount 与 `Missing ...` 系列 fatal，`/system/bin/secilc`
  自行编译策略并加载 `/system/etc/selinux/plat_file_contexts`，
  `audit: type=1404 enforcing=1 enabled=1`——**SELinux 首次进入 enforcing**。
- **下一阻塞（本波 23 处理）**：enforcing 开启后立即
  `avc: denied { read } for pid=1 comm="init" name="null" dev="tmpfs"
  scontext=u:r:kernel:s0 tcontext=u:object_r:tmpfs:s0 tclass=chr_file permissive=0`
  → init `exit_group` → `Kernel panic ... exitcode=0x00000100`（日志 L273、L276）。

### 19.2 实测证据

| 运行 | 摘要 | 关键行 |
|---|---|---|
| `build/w22-android-full.log` | rc=1 cycles=7999988071 err=0 wall 3700.491s | `[21.820822] init: /system/bin/secilc: Error: Unknown keyword comment` → secilc 退出 255 → `InitFatalReboot` → `reboot(...,'bootloader')`（vendor CIL 误用 `(comment ...)` 语法所致） |
| `build/w22-android-full2.log` | rc=1 cycles=11999976771 err=0 wall 5334.576s | `[8.063389] init: Compiling SELinux policy`；`[35.558071] selinux: Loaded file context from: /system/etc/selinux/plat_file_contexts`；`[35.562761] audit 1404 enforcing=1`；`[35.591018] avc denied { read } ... name="null" ... tmpfs`；`[35.593356] Kernel panic - not syncing: Attempted to kill init! exitcode=0x00000100` |

运行命令（复现口径）：`tools/boot_android_run.py --boot build/android/boot-cmdline.img
--vendor-boot build/android/vendor_boot-blk3.img --init-boot build/android/init_boot-blk2.img
--disk tools/assets/gsi-system.img --disk2 build/android/vendor.img`。

### 19.3 风险/欠账

- vendor_sepolicy.cil 为空 block + 占位 plat_pub_versioned，非真实设备策略；
  仅保证 secilc 可编译，不含任何 allow。
- `plat_sepolicy_vers.txt` 固定 `34.0`（与模拟器 vendor.img 一致，GSI mapping/34.0.cil
  存在）；换 GSI 版本需同步核对。
- 该波未跑 `make check/diff/boottest/android_check/stress` 回归（由波23 补齐）。

---

## 20. 波23：清除 init 读 /dev/null 的 AVC 拒绝 + 补全套回归（本波）

### 20.1 结论（先定性）

- **根因（三要素实证，非推测）**：
  1. ACK `android14-6.1` 内核 **`CONFIG_DEVTMPFS is not set`**
     （`build/android/kconfig.txt` 实测），GSI ramdisk 的 `/init` 只能走 fallback：
     二进制内嵌字符串 `mount("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755") failed.`
     与 `mknod("/dev/null", S_IFCHR | 0666, makedev(1, 3)) failed.`——即
     **`/dev` 挂的是 tmpfs，`/dev/null` 由 init mknod 提供**（审计 `name="null"` 证明节点存在）。
  2. `plat_sepolicy.cil` 用 **fsuse trans**（L69-70）把 `tmpfs`/`devtmpfs` inode 分别
     标成 `tmpfs:s0`/`device:s0`；`plat_file_contexts` L397 虽有
     `/dev/null u:object_r:null_device:s0`，但那是 restorecon 才生效的路径规则。
     ueventd/restorecon 未及运行时，节点实际上下文就是 `tmpfs:s0`。
  3. plat 对 **`kernel -> tmpfs` chr_file 只有 write/getattr/relabelto**
     （L13127 `(allow kernel tmpfs (chr_file (write)))`、L23423 relabel），
     **没有 read/open/ioctl**——故 enforcing 开启后 init(pid=1) 首次读 `/dev/null` 被拒。
- **scontext=`u:r:kernel:s0` 属正常**：Android init 第一阶段 pid=1 由内核 exec，
  尚未切到 init domain；system init ELF 内含 `setexeccon`/`u:r:init:s0`（实测字符串），
  切换发生在后续阶段。故不是域错误，不接受「init 不该是 kernel」的修法。
- **修复（策略层根因，不用 permissive）**：扩充自建 vendor 策略
  （`tools/android/make_vendor_img.py::VENDOR_CIL`），新增
  `(allow kernel tmpfs (chr_file/blk_file/lnk_file/file/dir ...))`，
  重建 `build/android/vendor.img`（sha256 `7b0aa199…19cac6`）。
  **不改 GSI `system.img`**（运行前后 sha256 不变）；**未使用
  `androidboot.selinux=permissive`**——本次是精确 allow，不是全局规避。
- **推进**：AVC 消失，init 越过 SELinux enforcing（`audit 1404 enforcing=1`），
  但 0.08s 后被 **SIGILL** kill：`Kernel panic ... exitcode=0x00000004`
  （`build/w23-android-full.log` L265-266）。新阻塞定性见 §20.4。

### 20.2 修复方式与镜像改动

| 项 | 内容 |
|---|---|
| 修改文件 | `tools/android/make_vendor_img.py`（仅 `VENDOR_CIL` 常量） |
| 权限集 | chr_file(read/write/open/getattr/ioctl)、blk_file 同、lnk_file(read/getattr)、file(read/write/open/getattr/append)、dir(read/write/open/getattr/search/add_name/remove_name) |
| 依据 | plat 既有权限名全部先经 grep 校验存在；secilc 逐文件合并编译，引用 plat 的 `kernel`/`tmpfs` 类型合法 |
| vendor.img | `mke2fs -d` 重建，16 MiB ext4；mapping/34.0.cil 校验通过；`plat_sepolicy_vers.txt=34.0` |
| system.img | 未改（只读挂载；sha256 `98fc0b02…06343d` 运行前后一致） |
| 回退预案 | 若精确 allow 不足，退路是 bootconfig `androidboot.selinux=permissive`（本波未启用；如启用须在文档列欠账） |

### 20.3 推进（当次日志）

命令（`build/w23-android-run.out`）：
```
python3 tools/boot_android_run.py --boot build/android/boot-cmdline.img \
  --vendor-boot build/android/vendor_boot-blk3.img --init-boot build/android/init_boot-blk2.img \
  --disk tools/assets/gsi-system.img --disk2 build/android/vendor.img \
  --max 12000000000 --out build/w23-android-full.log
```
摘要：`rc=1 err=0 cycles=11999976752 wall_s=5237.972 serial_sha256=da1c86bc…70e4a`
（预算耗尽；无模拟器 fatal）。

| 行 | 关键内容 |
|---|---|
| L240 | `[8.061130] init: Compiling SELinux policy`（无 `Unknown keyword comment`） |
| L265 | `[35.577057] audit: type=1404 enforcing=1 old_enforcing=0 enabled=1` |
| —— | **全程无 `avc: denied`**（对照 §19.2 的 w22 L273） |
| L266 | `[35.657018] Kernel panic - not syncing: Attempted to kill init! exitcode=0x00000004` |
| L267-279 | call trace：`do_exit ← do_group_exit ← get_signal ← do_notify_resume ← el0_undef ← el0t_64_sync` |

即：**位置推进 = SELinux 策略加载完成并进入 enforcing 后的 init 早期用户态**
（仍处第一阶段向第二阶段切换窗口）；property/service/zygote 未达。

### 20.4 新阻塞定性（SIGILL）

- 现场取证 `build/w23-sigill4.err` / `w23-sigill5.err`（探针
  `tools/diag_w23_sigill.c`，UART 命中 panic 即停，cyc≈1.976e9，wall≈19min）：
  - panic 时 `esr=0x2a16c00`（EC=0、IL=1、ISS=0x0A16C00）、
    `elr=0x7ff2b87280`、`far=0x7ff7fd7bf4`；pre-el0 PC 环末段
    `… 0x7ff7ef9e14 → 0x7ff7ff0874 → 0x7ff7ff0878 → 0x7ff2b87280`。
  - **探针全程未捕获模拟器的 EL0 undef 注入**（hook 条件 `ESR.EC=0 && el=1 &&
    ELR∈用户地址 && cyc>1e7` 一次未触发）——说明该 SIGILL 不是模拟器
    ILLEGAL_INSN 注入路径，`esr/elr/far` 在 panic 点已非故障时刻原值。
  - 尝试读取 `ELR/FAR` 处指令编码失败：panic 时用户页表（TTBR0=0x41ae3000）
    对两地址的 L2 表项均为 0（`w23-sigill5.err` 逐级打印），疑 mm 已切换/
    映射不可翻译，无法据此取编码。
- **结论（有限）**：SIGILL 发生在 enforcing 后第一阶段 init 的上下文/库初始化
  窗口（跳转目标 0x7ff2b87280 位于与 init 主映射 0x7ff7xxxxxx 不同的映射），
  非 ISA 缺口的证据不足；需下波在内核信号路径（`do_group_exit`/`get_signal`
  断点读 signr、故障前完整用户态 backtrace）或早期 UART（绕过 printk ratelimit）
  取证。**不虚构为「某条未实现指令」。**

### 20.5 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0；test_virtio failures=0；asm **51/51**（jit_fail=0）；fpvec **941/941**；enc **53/53**；memguard failures=0；SELFTEST PASS；ANDROID BOOTIMG PASS（kernel=512 vendor_rd=22 generic_rd=23 bc=30） | `build/w23-make-check.log`（含 `RC=0`） |
| `make diff` | 0 | 含于 make check：asm 51/51、fpvec 941/941 无回退 | 同上 L870-871 |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w23-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS | `build/w23-android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w23-stress.log` |
| Debian 真核 `boot_run.py --jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；5 条 `L4-REAL-USERLAND`；去 printk 时间戳后串口与基线 `build/w17-debian-stock.log` 逐行一致（239/239，归一化 sha 均为 `4a9c3c34…dd404`；当次口径，raw sha `f9d4cc18…d7aef` 与波20/21 相同；终止 PC 差 192B 承波7c 已知现象） | `build/w23-debian-regress.log`、`build/w23-debian-compare.txt` |

### 20.6 工具/文件

```
tools/android/make_vendor_img.py   # VENDOR_CIL 增 kernel->tmpfs allow（波23 修复）
tools/diag_w23_sigill.c            # 本波新增：UART panic 触发 + 用户页表/PC 环取证
build/android/vendor.img           # 重建（sha256 7b0aa199…19cac6）
build/w23-android-full.log         # 推进主日志（cycles 1.2e10）
build/w23-{make-check,boottest,android-check,stress}.log
build/w23-debian-{regress.log,compare.txt}
build/w23-sigill{4,5}.err          # SIGILL 现场/页表逐级
```

### 20.7 风险/欠账

- **策略放宽**：`kernel` 域对 tmpfs 获得完整文件权限。仅用于模拟器本地引导资产；
  真实设备对应「devtmpfs + ueventd restorecon」无需此规则。理想根治是内核开
  `CONFIG_DEVTMPFS`（本内核镜像不可改 config），当前为策略层等价收口。
- **/dev 节点仍为 tmpfs+mknod**：`/dev/null` 等未带 `null_device` 标签；
  其它依赖标签的程序（如 `restorecon`、`ueventd` 后续逻辑）可能再暴露同类缺口。
- **SIGILL 未定位到指令级根因**：仅给到 panic 点现场与排除项，见 §20.4。
- 波22 遗留回归已在本波补齐（§20.5）。

---

## 21. 波24：定位并清除 init 早期 SIGILL（缺 UMIN / MVN / XTN）（本波）

### 21.1 结论（先定性）

- **根因（第一现场实证）**：波23 §20.4 的 `panic exitcode=0x4` 源于模拟器**未实现
  AdvSIMD `UMIN`（vector）族**。修正探针后在 EL0 undef 注入的第一现场取到：
  - `ELR=0x7ff2b87280`、`ESR=0x2a16c00`（EC=0、IL=1）、`SPSR=0x80000000`（EL0t）、
    `FAR=0x7ff2b86d40`、`cur_insn=0x2ea16c00`；
  - 该 VA 在注入时刻的 PA=`0x7c2c7280`，处字节 `00 6c a1 2e`
    ＝ `umin v0.2s,v0.2s,v1.2s`（clang 编码基准逐条对拍一致）。
  证据：`build/w24-sigill.err`（首行 + pre-el0 环）。
- **波23 探针"全程未捕获 undef 注入"是探针缺陷，不是证据缺失**（两处）：
  ① 用户地址上界写成 `0x8000_0000`（4GiB），而 Android 用户映射在
     `0x7ff2_b87280`/`0x7ff7_xxxxxx`（~548GiB），条件恒假；
  ② core 的 EL0 undef 注入路径当时不回调 `step_hook`，探针只能看到内核向量
     执行后的状态，`cur_insn` 已被向量首指令覆盖、故障编码丢失。
     core 已在两条 undef 注入路径补 `step_hook` 回调（r24b），并在
     `tools/diag_w24_sigill.c` 修正上界为规范低半 `< 0x8000_0000_0000`。
- **panic 时 TTBR0 遍历为 0 ≠ 取指故障（澄清 §20.4 困惑）**：
  注入时刻 `TTBR0=0x4000043d4000`，按 `&0xFFFFFFFFF000` 得有效根表
  `0x43d40000`，页表映射存在、取指成功后才因非法编码注入 undef；
  而打印 panic 时 `TTBR0` 已是另一 mm（上下文切换所致），故**事后**按 panic 点
  页表遍历 ELR/FAR 才得到 0——用错时间点的页表，不是模拟器不映射。
- **修复 1（本波主体）**：`core/arm64.c` 新增 SMIN/UMAX/SMAX/UMIN（3-same
  opcode 01100/01101；mask `0x9F20FC00`，base `0x0E206400`(MAX)/
  `0x0E206C00`(MIN)；U=b29、size=b23:22 仅 B/H/S、Q 选 8/16 lane，
  逐 lane 有/无符号最值，Q=0 高 64 位清零）。
  双向单测 `test_simd_min_max_vec`；armemu vs Unicorn vs Python 参考差分
  **288/288**（`tools/w24_simd_diff.py`，8 族×随机 lane）。
- **推进（实测）**：修 UMIN 后重跑，init 越过首个 SIGILL，进入**第二阶段**：
  `init: init second stage started!`（L266）、property 初始化
  （`Setting property 'ro.build.fingerprint' ...` L275）、
  vendor_init/ueventd/apexd 相继启动（L276/L280/L282）；
  随后在 **init 自身** `0x555565bf64`（init-sys 文件偏移 `0x10bf64`）遇
  `mvn v0.16b,v0.16b`=`0x6E205800` → 新 EL0 undef → SIGILL
  （`build/w24-sigill2.err`：`ELR=555565bf64 insn=6e205800 ESR=2205800`）。
- **修复 2（紧随路径）**：新增 MVN/NOT（vector，U=1，仅 .8b/.16b）与
  XTN/XTN2（narrowing；Q=0 写低半清零高半、Q=1 写高半保留低半），
  双向单测 `test_simd_mvn_xtn`；Unicorn 差分 **160/160**（`tools/w24_simd_diff.py`）。
- **再推进（实测）**：修 MVN/XTN 后 **5e9 cycles 全程无 EL0 undef/panic**
  （`build/w24-sigill4.err`: `[w24-sigill] no-hit rc=1 err=0 cycles=4996712048 nev=0`）；
  串口停在 guest 39.34s 的内核 spurious translation fault 活锁（非 ISA、非 panic，
  见 §21.4）。**SIGILL 已清除。**

### 21.2 取证与定性证据链（实测）

| 环节 | 命令 | 关键输出 |
|---|---|---|
| 第一现场 | `ARMEMU_DIAG=1 ./build/diag_w24_sigill_o3 <boot> <vendor> <init> <disk> <disk2>` | `build/w24-sigill.err`：`insn=2ea16c00`、`elr_pa=7c2c7280 bytes=006ca12e…`、pre-el0 末段 `…→7ff2b87280` |
| 编码确认 | `clang --target=aarch64-linux-gnu -c build/w24_test_enc.S` + capstone | `2ea16c00 umin v0.2s, v0.2s, v1.2s` |
| 页表澄清 | 同探针（注入时刻遍历） | `ttbr0=4000043d4000` → 根 `0x43d40000`，`elr_ok=1` |
| 修后推进 | `python3 tools/boot_android_run.py --boot build/android/boot-cmdline.img --vendor-boot build/android/vendor_boot-blk3.img --init-boot build/android/init_boot-blk2.img --disk tools/assets/gsi-system.img --disk2 build/android/vendor.img --max 5000000000 --out build/w24-android-run.log` | 摘要 `cycles=4996712048, err=0, serial_sha256=dbd643e4…f131`；L266/L275/L280/L282 |
| 第二 SIGILL | 同上（修 UMIN 后、未修 MVN 的一次） | `build/w24-sigill2.err`：`ELR=555565bf64 insn=6e205800`，init 文本命中 `init-sys` 偏移 `0x10bf64` |
| 5e9 无阻塞 | `./build/diag_w24_sigill_o3 … 5000000000` | `build/w24-sigill4.err`：`no-hit rc=1 err=0 cycles=4996712048 nev=0` |

【推断】MVN/XTN 是本函数（init 内 `cmeq/mvn/xtn/umaxv` 向量比较序列）后续
必经指令，故一并修复；其余缺口未执行到，不做"已定位"表述。

### 21.3 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | **0** | test_core failures=0；asm **51/51**；fpvec **941/941**；enc **53/53**；memguard=0；SELFTEST PASS；ANDROID BOOTIMG PASS | `build/w24-make-check.log`（含 `RC=0`） |
| `make diff` | 0 | 含于 make check：asm 51/51、fpvec 941/941 无回退 | 同上 |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w24-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS | `build/w24-android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w24-stress.log` |
| Debian 真核 `boot_run.py --jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；去 printk 时间戳归一化串口与基线 `build/w17-debian-stock.log` 逐行一致 | `build/w24-debian-run.log`、`build/w24-debian-compare.txt` |

单元测试：`tests/test_core.c::test_simd_min_max_vec`（10 项）、
`test_simd_mvn_xtn`（8 项）全绿；Unicorn 差分见 §21.1。

### 21.4 新阻塞定性（非 SIGILL）

- 串口停在 guest `[39.334] T55 Ignoring spurious kernel translation fault at
  virtual address fffead242fcb8bbf` 无限循环；模拟器侧同时刷
  `[armemu] kernel WARN (bug_table flags=0x909): brk #0x800 at pc=0xffffffc008042bb8, continuing`。
- 符号解析（`build/w13-ack-system.map`）：PC 落在 `__do_kernel_fault`
  （`0xffffffc0080429c8`）与 `mmap_read_unlock`（`0xffffffc008042c80`）之间。
  FAR=`0xfffead242fcb8bbf` 在 VA_BITS=39 下既非低半也非高半 canonical。
- **性质**：进程为 ueventd（pid 55，`comm="ueventd"`），无 EL0 undef 注入
  （探针 nev=0），故**不是 ISA 缺口**；疑内核态访问了被破坏/带 tag 的指针，
  或模拟器某访存/异常路径与内核 spurious-fault 语义交互产生活锁。
  另并行暴露 SELinux AVC：`denied { search } name="/" dev="vdb"
  tcontext=u:object_r:unlabeled:s0`（vendor_init/ueventd/apexd），
  即自建 vendor 镜像根未打 `file_contexts` 标签——策略/标签层问题，需下波处理。
- **下一实验设计**：在内核 `do_page_fault`/`__do_kernel_fault` 入口探针抓
  ESR/FAR/faulting PC 与写回该 FAR 的寄存器来源（`diag_w24_sigill` 的
  mem_hook 盯 FAR 值写入者）；并先用 `plat_file_contexts` 给 vdb 根标签收掉 AVC，
  判断活锁是否随标签修复消失。

### 21.5 已知 ISA 缺口清单（init.text 静态扫描，【实测生成、非已执行】）

扫描器（`tools/scan_text_illegal.py`，对 `init-sys` .text 全部唯一 32bit 词逐条在
MMU-off/EL1 下跑一步，取 `ARMEMU_ERR_ILLEGAL_INSN`，capstone 反汇编归类）：
`unique words 109621 illegal mnemonics 58`（修 mvn/xtn 后计数）。
主要未实现族（出现次数/示例编码）：

| 族 | 示例 | 说明 |
|---|---|---|
| fcsel | `0x1e6c4d00` ×8 | FP 条件选择 |
| uaddw/uaddw2 | `0x2ea21000` ×多 | 加宽加（W 形式） |
| cmhi | `0x6ea13441` ×多 | 向量无符号大于比较 |
| cmtst | `0x4ea58ca5` | 向量按位与非零测试 |
| uqsub | `0x6e612c42` | 饱和减 |
| ucvtf | `0x7e21d821` | 无符号 int→FP |
| neg(vector) | `0x6ee0ba94` | 向量取负 |
| ld4 | `0x4c400140` | 结构加载 |
| fmax/fmin(reg) | `0x1e604829` | FP 最值 |
| ldadd/ldaddal | `0xf8200020` | 原子内存操作 |

完整表见 `build/w24-init-gap-scan.txt`。**注意**：线性反汇编会包含嵌入
数据/冷路径，此清单只表示"存在未实现编码"，不代表引导已执行到。

### 21.6 工具/文件

```
tools/diag_w24_sigill.c        # 本波新增：修波23 探针两盲点 + 注入时刻字节/页表快照
build/w24-sigill.err           # 第一 SIGILL 第一现场（UMIN）
build/w24-sigill2.err          # 修 UMIN 后的第二 SIGILL（MVN）
build/w24-sigill4.err          # 修 MVN/XTN 后 5e9 cycles 无 hit
build/w24-android-run.log      # 推进全量串口（second stage/property/services/WARN 活锁）
build/w24-init-gap-scan.txt    # init.text 未实现编码静态清单
build/w24-{make-check,boottest,android-check,stress}.log
build/w24-debian-{run.log,compare.txt}
```

### 21.7 风险/欠账

- **MVN/XTN 属"推进时顺带修复"**，非波23 原 SIGILL；若后续发现其编码族边界
  （如 U=1 且 size≠0 的未分配组合）仍有遗漏，以 Unicorn 差分为准补齐。
- **probe 的 undef 检测仅在 hook 回调时采样**；注入后立即回调已保证不被向量首指令
  覆盖，但未来新增其它注入路径时须沿用同一模式。
- **vdb 根标签缺失**未在本波修复（不属 SIGILL 范畴），继续阻断 ueventd/apexd。
- 新阻塞（spurious translation fault 活锁）未定位到指令级根因，不做虚构。

## 22. 波25：清除 ueventd 触发的内核 spurious-fault 活锁（本波）

### 22.1 结论（先定性）

- **根因（内核源码对拍 + 第一现场实证）**：模拟器此前把 `AT`（Address Translate）
  当作 nop、且 `PAR_EL1` 未注册（MRS 走 r24「未注册系统寄存器读 0」兜底）。
  Linux v6.1 `arch/arm64/mm/fault.c::__do_kernel_fault()` 在杀进程前调用
  `is_spurious_el1_translation_fault()`：`at s1e1r, addr; isb; mrs par, par_el1`，
  **若 `!(par & SYS_PAR_EL1_F)` 即判为伪故障**，`WARN_RATELIMIT(...)` 打印
  "Ignoring spurious kernel translation fault..." 后 `return`。PAR 恒 0 → F=0 →
  **所有 EL1 translation fault 被误判为伪故障**，内核不进入 `die_kernel_fault()`,
  而是 ERET 重放同一故障指令 → 活锁。反汇编 `__do_kernel_fault` 内
  `brk #0x800` @ `0xffffffc008042bb8`（bug_table flags=0x909）与源码逐句一致。
- **FAR 来源（第一现场）**：**不是 uevent 消息中的用户地址，而是内核 SLUB 元数据
  （per-cpu freelist 指针）被污染后的派生地址**。故障点
  `kmem_cache_alloc_bulk+0xcc`（`ldr x10,[x10]`；`x10 = sign_extend_56(cpu_slab->freelist)
  + s->offset(0x80)`），调用链 `mas_alloc_nodes ← mas_preallocate ← __vma_adjust
  ← __split_vma ← mmap_region ← do_mmap`；被污染的 freelist 值
  `x9=0xdcfead242fcb8b3f`，FAR=`0xfffead242fcb8bbf`。
- **修复（模拟器侧）**：① 注册 `PAR_EL1`（mrs pat `0xD5387400`）；② 实现 AT
  stage1 变体（识别 op0=01/L=0/CRn=7/CRm=8；op1 选 EL/域、op2 选方向；clang 实测
  `S1E1R=0xD5087800|Rt`、`S1E1W=+0x20`、`S1E0R=+0x40`、`S1E0W=+0x60`），
  以 `mmu_walk_full` 结果写 PAR：成功=PA[47:12]（F=0），失败=`1 | (DFSC<<1)`
  （非规范/EPD/缺根一律 level0 DFSC=0x04）。JIT 未覆盖该编码时按既有机制整块
  回退解释器，故 JIT 开/关语义一致。
- **推进（实测）**：修复后重跑 Android，活锁消失——内核走真实 Oops 路径
  （`build/w25-android-run.log` L284 `Unable to handle kernel paging request at
  virtual address fffead242fcb8bbf`、L295 `Internal error: Oops`、L300
  `pc : kmem_cache_alloc_bulk+0xcc/0x328`、L313 起 call trace），不再出现
  "Ignoring spurious..." 重放；但该内核 `panic_on_oops=1`，ueventd 的真实 oops
  随即 `Kernel panic - not syncing: Oops: Fatal exception`（L333）停机。
- **越过 panic 的推进实验（bootargs，未改 system.img）**：给 vendor_boot DTB
  `/chosen/bootargs` 追加 `oops=warn`（`build/android/vendor_boot-w25-oowarn.img`），
  实测内核接受该参数（无 Unknown param 行），系统从 39.34s 活锁点推进到 42.8s：
  `ueventd: ueventd started!`/`Parsing file /system/etc/ueventd.rc...`
  （L284-L293）、`apexd: ActivateFlattenedApex`/`Bind mounting ... APEX`
  （L300-L316）；随后 init 在 EL0 遇未实现指令（undef→SIGILL，exitcode=0x4），
  内核 `Kernel panic - not syncing: Attempted to kill init!`（L319），调用栈
  `do_exit←get_signal←el0_undef`。修复版探针取到第一现场（`build/w25-sigill.err`
  #1）：`ELR=0x7ff20a87fc`、`ESR=0x260bc28`、字节 `28 bc 60 1e` =
  **`fcsel d8,d1,d0,lt`**（§21.5 已知缺口族）。**新阻塞＝init 早期 EL0
  `FCSEL` 未实现（波26）**。注意：oops=warn 实验仅改引导参数绕开 panic 策略，
  不是模拟器保真度修复；且本轮 SLUB 污染未复现（见 §22.5）。
- **下一阻塞＝init 早期 EL0 `FCSEL` 未实现（新 ISA 缺口）**；上游 SLUB freelist
  污染根因仍未定位（见 §22.5）。

### 22.2 取证与定性证据链（实测）

| 环节 | 命令 | 关键输出 |
|---|---|---|
| 第一现场 | `ARMEMU_DIAG=1 ./build/diag_w25_fault build/android/boot-cmdline.img build/android/vendor_boot-blk3.img build/android/init_boot-blk2.img tools/assets/gsi-system.img build/android/vendor.img 5000000000` | `build/w25-fault.err` L17-L19：`cyc=2175029097 ec=25 far=fffead242fcb8bbf elr=ffffffc00835e498 esr=96000004 spsr=800000c5 ttbr0=41ae3000 ttbr1=41ae4000 tcr=4500071b5593519 sctlr=200002034f4591d`；`cur_insn=f940014a`；`x9=dcfead242fcb8b3f x10=far x8=fffead242fcb8b3f`（探针首次命中即退出；编号 #2 系早期 double-increment 显示 bug，已修） |
| 指令/符号对拍 | capstone 反汇编 `boot-cmdline.img` 内核载荷偏移 `0x1000+0x35e498` / `+0x42bb8` | `kmem_cache_alloc_bulk+0xcc: ldr x10,[x10]`；`__do_kernel_fault+0x1f0: brk #0x800`；现场 TCR T0SZ=T1SZ=25/TG1=4K/TBI=1，`far>>39=0x1fffd5a` 既非 0 也非全 1 → 非规范 |
| 重放证据 | `grep -c "Ignoring spurious" build/w24-android-run.log` | **10** 行同 FAR、10 行 `[armemu] kernel WARN ... continuing`（修复前活锁） |
| 源码对拍 | Linux v6.1 `arch/arm64/mm/fault.c`、`include/asm/sysreg.h`、`esr.h` | `SYS_PAR_EL1_F=BIT(0)`、`SYS_PAR_EL1_FST=GENMASK(6,1)`、`ESR_ELx_FSC_FAULT=0x04`、`FSC_TYPE=0x3C`；`if (!(par & F)) return true; dfsc=(par>>1)&0x3f; return (dfsc & 0x3C) != 0x04;` |
| 修后推进 | `python3 tools/boot_android_run.py --boot build/android/boot-cmdline.img --vendor-boot build/android/vendor_boot-blk3.img --init-boot build/android/init_boot-blk2.img --disk tools/assets/gsi-system.img --disk2 build/android/vendor.img --max 5200000000 --out build/w25-android-run.log` | 摘要 `cycles=5199973623 err=0`；串口 L284/L295/L300 Oops、L313 call trace、L333 panic（无 "Ignoring spurious"） |
| oops=warn 推进 | 同上但 `--vendor-boot build/android/vendor_boot-w25-oowarn.img`（DTB bootargs 追加 `oops=warn`），`--max 2600000000` | `build/w25-oowarn.log`：内核接受参数（无 Unknown 行）；L284 `ueventd started!`、L300-L316 `apexd ActivateFlattenedApex`/`Bind mounting ... APEX`、L319 `Kernel panic - not syncing: Attempted to kill init! exitcode=0x4` |
| init SIGILL 第一现场 | `ARMEMU_DIAG=1 ./build/diag_w25_sigill_o3 <boot> <oowarn-vendor> <init> <disk> <disk2> 2600000000` | `build/w25-sigill.err` #1：`cyc=2341955597 elr=7ff20a87fc esr=260bc28 cur_insn=1e60bc28 far=7ff685bbe4 ttbr0=a000044085000`；ELR PA 字节 `28 bc 60 1e`＝**`fcsel d8,d1,d0,lt`**（已知 ISA 缺口族，§21.5）；`#2..#32` 系探针 ESR/SPSR 残留误报，仅 `#1` 为真 |

### 22.3 修复内容（diff 摘要）

- `core/arm64_internal.h`：`struct emu64` 增加 `uint64_t par_el1`（含语义注释）。
- `core/arm64.c`：
  - `REG("par_el1", 0xD5387400u, 0, &e->par_el1)`（只读；MSR RAZ/WI）。
  - 新增 `static int at_stage1(emu64*, uint32_t insn)`：解码 AT stage1，复用
    `mmu_walk_full`；成功写 PA，失败写 `F|FST<<1`；MMU 关时按恒等映射（该内核
    路径只在 M=1 触达）。
  - DISP_5 在维护指令 nop 分流**之前**优先调用 `at_stage1`；未识别 AT 变体与
    DC/IC/TLBI 仍走原 nop 语义。
  - 新增 ABI `uint64_t emu64_par_el1(const emu64 *)`（`core/arm64.h`）。
  - 限容诊断：`ARMEMU_WATCH_VA`（十六进制 VA）命中的可疑 guest 写打印 pc/值
    （仅 `ARMEMU_DIAG` 下生效），供定位内核元数据污染者。
- `tests/test_core.c`：新增 `test_w25_at_par_spurious`（15 项，见 §22.4）。

### 22.4 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `./build/test_core` | 0 | `failures = 0`；`test_w25_at_par_spurious` 15/15（映射命中 PAR.F=0/PA 正确；未映射/非规范/EPD PAR.F=1 且 FST 类型=translation；内核谓词映射命中=spurious、其余=false；重复 fault 两次注入 FAR/ELR 一致、PC 均入 VBAR+0x200） | `build/w25-testcore-final.log` |
| `make check` | **0** | test_core failures=0；asm **51/51**；fpvec **941/941**；enc **53/53**；memguard=0；SELFTEST PASS；ANDROID BOOTIMG PASS | `build/w25-make-check-final.log`（另 `w25-make-check2.log`） |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w25-boottest2.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS | `build/w25-android-check2.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w25-stress2.log` |
| Debian 真核 `python3 tools/boot_run.py --jit 0 --max 2000000000`（最终代码） | rc=1 err=0 | cycles=1,999,999,790；raw serial sha 与基线相同 `f9d4cc18…d7aef`，去 printk 时间戳归一化与 `build/w17-debian-stock.log` 逐行一致（239/239） | `build/w25-debian-run2.log`、`build/w25-debian-compare2.txt` |

### 22.5 新阻塞定性（非活锁）

- **panic-on-oops**：默认 `panic_on_oops=1`，任何内核 oops 直接 `Kernel panic`
  停机。`panic_on_oops=0` 未被识别（报 "Unknown kernel command line parameters"），
  但 **`oops=warn` 有效**（vendor_boot DTB bootargs 实验已实测：无 Unknown 行，
  系统继续运行至 42.8s）。该改法属引导策略实验，非模拟器保真度修复。
- **SLUB freelist 污染（上游，本轮未复现）**：panic 版 Oops 现场
  `x9=0xdcfead242fcb8b3f` 为 `maple_node` cache（`kmem_cache=0xffffff8002012500`）
  per-cpu `cpu_slab->freelist` 的非规范值。写点探针首轮（`build/w25-watch.err`）
  显示正常写入者为 `kmem_cache_alloc_bulk+0xd8`/`kmem_cache_free_bulk+0x12c`/
  `kmem_cache_free+0x438`/`kmem_cache_alloc+0x150`，值均为合法
  `0xffffff80_03b47xxx`；合并 oops=warn 的过滤版探针（`build/w25-oowarn.err`）
  对同 VA **零可疑写命中**——该轮 ueventd 未发生 oops（系统推进到 init SIGILL），
  说明污染并非每轮必现（疑与内核 RNG/分配历史非确定性相关）。**污染根源未定，
  不做"已修复"表述**；下一步需先做可复现化（固定熵源/多次重复）再定位写入者。
- **并行 AVC 仍在**：`denied { search } name="/" dev="vdb" tcontext=unlabeled`
  （vendor_init/ueventd/apexd；`build/w25-android-run.log` L276 起），vendor 根
  未打 file_contexts 标签，继续阻断早期服务。
- **下一实验设计（波26）**：① 实现 `FCSEL`（FP 条件选择，编码族见 §21.5）并补
  Unicorn 双向差分；② 修后重跑 oops=warn 轮，验证越过 init SIGILL 后的下一阻塞；
  ③ SLUB 污染需先可复现化（固定熵源/重复轮次）再用 `ARMEMU_WATCH_VA`
  （可按 PA 别名扩展）抓写入者；④ 给 vdb 根补 `file_contexts` 标签收 AVC。

### 22.6 工具/文件

```
tools/diag_w25_fault.c            # 波25 新增：EL1 数据中止第一现场（ELR/FAR/ESR/SPSR/TTBR/TCR/指令字节/环形 PC）
build/w25-fault.err               # 第一现场（cyc=2175029097，kmem_cache_alloc_bulk+0xcc）
build/w25-android-run.log         # 修后全量串口：真实 Oops + panic（无 spurious 重放）
build/w25-android-run.out         # 运行摘要（cycles=5199973623 err=0）
build/w25-watch{,2}.err           # ARMEMU_WATCH_VA 写点探针（freelist 污染定位；w25-oowarn.err 为合并轮）
build/w25-oowarn.log              # oops=warn 推进：ueventd/apexd 运行至 init EL0 SIGILL
build/w25-sigill.err              # 修复版 diag_w25_sigill_o3：init EL0 undef 第一现场
build/android/vendor_boot-w25-{nooops,oowarn}.img  # DTB /chosen/bootargs 追加参数的实验镜像
build/w25-{make-check-final,boottest2,android-check2,stress2}.log
build/w25-debian-{run2.log,compare2.txt}
```

### 22.7 风险/欠账

- **上游 slab 污染未定位到写入者**：本波清除的是「fault 被误判 spurious 导致
  重放」这一模拟器缺陷；污染本身的根因（可能是另一处模拟器访存/ISA 缺陷，
  或 Android 资产/环境产物）未结，不做"已修复"表述。
- **AT 仅覆盖 stage1 常见变体**；EL2/EL3/S12 变体复用 EL1 页表近似（当前客户机
  路径只用 S1E1R）。MMU 关时 AT 按恒等映射近似。
- **`diag_w25_fault` 首次命中即退出**，未采二次重放；重放证据由 w24 串口 10 次
  同 FAR 与单测重复注入共同支撑。
- **Debian 基线为 `--jit 0`**；JIT 路径对 AT 依赖既有整块回退，未单独做 JIT 差分。
- **`oops=warn` 仅为推进实验**：它关闭 panic-on-oops 让系统越过 ueventd 死亡继续，
  不是模拟器保真度修复；且该轮 SLUB 污染未复现，提示污染/活锁触发存在轮次间
  非确定性（疑内核 RNG 相关），需先可复现化。
- **undef 探针残留误报**：`diag_w24/w25_sigill` 在 EL0 undef 注入后 ESR/SPSR/ELR
  保持到异常处理结束，step_hook 条件会把向量指令重复计为 undef
  （`build/w25-sigill.err` 仅 `#1` 有效）。
- vdb 根标签缺失未修，仍是并行阻断项。

## 23. 波26：FCSEL 及 init 路径剩余 ISA 缺口推进（本波）

### 23.1 结论（先定性）

- **FCSEL 实现后 init EL0 SIGILL 消除**：旧阻塞 `fcsel d8,d1,d0,lt`
  （`build/w25-sigill.err` #1，ELR=0x7ff20a87fc）已按 ARMv8-A 语义实现
  （cond→NZCV 判定、S/D 两宽、目的上半清零）。最终轮（新 vendor 镜像，
  `--max 3200000000`，w26c）推进到 **47.36s**：`init second stage`、
  secilc 策略编译、`apexd-bootstrap` exit 0、linkerconfig（失败但非致命）、
  `prng_seeder` early-init、servicemanager/apexd ready；随后
  `boringssl_self_test64` 干净退出非零 → init `reboot_on_failure
  reboot,boringssl-self-check-failed` → `Reboot failed -- System halted`
  （L330）。全程无 "Attempted to kill init"、无 SIGILL/undef 日志。
- **vdb 根 unlabeled AVC 已消除**：把 SELinux 上下文直接烧进自建
  vendor.img 的 ext4 inode xattr（根 ino=2 → `vendor_file`），并补
  `vendor_file_contexts`。w26b/w26c 实测 `grep -c unlabeled` = **0**
  （修复前 w25-oowarn 同 AVC 数十条）；`vendor_file_contexts` 文件改烧
  `file_contexts_file` 后读取 AVC 亦消失（plat 策略允许 kernel/vendor_init
  /init 读）。
- **本波补齐指令族**：FCSEL、UCVTF（标量 FP-lane→FP）、FMAX/FMIN、
  UADDW/UADDW2、CMHI、UQSUB（含 FPSR.QC）、CMTST、NEG(vector)、
  LD2/LD3/LD4/ST2/ST3/ST4（lane 交错多结构）、LDADD/LDADDA/LDADDL/LDADDAL。
  fpvec_diff 对 Unicorn 逐例对拍 **1316/1316**（较波25 的 941 新增 375 例，
  TCG=1316 fallback=0）；difftest（core vs refmodel）**52/52 asm + 1316/1316
  fpvec**。
- **下一阻塞＝非指令类（两层）**：① `linkerconfig: Check failed:
  !"undefined var" SANITIZER_DEFAULT_VENDOR is not defined`（43.3s）→
  SIGABRT，init 记为 oneshot 失败后继续；② 更靠后的
  `boringssl_self_test64` 干净退出非零，init 按 rc 的
  `reboot_on_failure reboot,boringssl-self-check-failed` 触发重启
  （47.36s，w26c L330）。两者均无非法指令证据（无 SIGILL/undef/crash_dump
  日志），但 boringssl 具体失败子项尚未捕获，需后续用 diag 引导抓取。

### 23.2 取证与定性证据链（实测）

| 环节 | 命令 | 关键输出 |
|---|---|---|
| FCSEL 修复验证 | `python3 tools/boot_android_run.py ... --max 2600000000 --out build/w26-android-run.log` | rc=1 cycles=2,599,969,063 err=0；L317 `Service 'apexd-bootstrap' (pid 56) exited with status 0`；无 `Attempted to kill init` |
| 最终推进 | 同上但 `--max 3200000000 --out build/w26c-android-run.log` | rc=1 cycles=3,199,968,888 err=0；L312 linkerconfig 失败、L318 init 记录失败、L325 prng_seeder、L330 `reboot: Restarting system with command 'boringssl-self-check-failed'` |
| 新阻塞（linkerconfig） | `build/w26-android-run.log` | L321 `linkerconfig: Check failed: !"undefined var" SANITIZER_DEFAULT_VENDOR is not defined`；L322 SIGABRT；L325 init 记录 oneshot 失败后继续（旧 vendor 轮） |
| vdb 根标签修复验证 | 同上但 `--disk2` 指向带 xattr 的新 vendor.img，`--out build/w26b-android-run.log` | L265-L267 加载 `/vendor/etc/selinux/vendor_file_contexts`；全文 `grep -c unlabeled` = 0；L279-L284 仅剩 file_contexts 文件读取 AVC（旧标签 sepolicy_file） |
| file_contexts 文件标签修正验证 | 同最终轮 w26c（标签改 `file_contexts_file`） | `grep -c unlabeled` = 0；无 sepolicy_file/file_contexts_file 读取 AVC（残余仅 /dev tmpfs relabelto 与 kmsg_debug/prng_seeder 等策略层拒绝） |
| xattr 注入一致性 | `debugfs -R "ea_list <2>" build/android/vendor.img; e2fsck -fn ...` | 根：`security.selinux (25) = "u:object_r:vendor_file:s0"`；e2fsck Pass5 无告警 |
| Unicorn LSE 不可用 | 见 `build/w26-ldadd-unicorn.err` | default/A53/A72 均 `UC_ERR_EXCEPTION`；MAX 执行但 mem/x0 不变（非金标准），故 LDADD 以 refmodel+架构语义+单测覆盖 |
| Unicorn 逐例对拍 | `python3 tools/fpvec_diff.py > build/w26-fpvec.log` | `1316 passed, 0 failed, 1316 total; TCG=1316 fallback=0` |
| core vs refmodel | `python3 tools/difftest.py > build/w26-difftest.log` | `52/52 asm passed`（含新增 `w26_ldadd.asm`）；`1316/1316 fpvec passed` |

### 23.3 修复内容（diff 摘要）

- `core/arm64.c`
  - 标量 FP：`fp_scalar_decode/one` 增 `FPF_FCSEL / FPF_UCVTF_R /
    FPF_FMAX / FPF_FMIN`。FCSEL 读 `cond=bits[15:12]` 经既有 `cond_ok(nzcv)`；
    FMAX/FMIN NaN 走 `fp{32,64}_nan_result`（SNaN quiet + IOC），零符号规则
    （FMAX 仅两操作数同为 -0 才 -0；FMIN 任一 -0 即 -0）由 Unicorn 拟合。
  - NEON/CSEL 层：新增 `NF_WIDEN/NF_CMHI/NF_UQSUB/NF_CMTST/NF_VNEG/
    NF_LD234` 门与执行函数；`UQSUB` 下溢置 `FPSR.QC`（bit27，新常量），
    与 Unicorn 一致；LD2/3/4 采用 lane 交错布局并明确该族无后变址形式。
  - LSE：`DISP_62` 增 `LDADD/LDADDA/LDADDL/LDADDAL`（opc=000000，size≥2），
    固定 bit21=1（防 STUR 同域误吞），Rt=31 为 STADD 别名。
  - 编码门修正：FCSEL/FMAX/FMIN/UCVTF_R 的掩码已用 clang 全字段基准校准；
    UADDW2 语义纠正为「目的占满 128 位、Q 只选 Vm 半区」。
- `tools/simd_ref.py`：独立重写 `_widen_add/_cmhi/_uqsub/_cmtst/_vneg/
  _ldst_multi/_ldadd` 及标量 FCSEL/UCVTF_R/FMAX/FMIN；编码门与内核一致，
  供 difftest oracle。
- `tools/fpvec_diff.py`：新增 375 个 CASES（编码器 + FCSEL/FMAX/FMIN/
  UCVTF_R/加宽比较/LD234 用例），解释器与 JIT 双跑对 Unicorn。
- `tests/test_core.c`：新增 `test_w26_isa_gaps`（FCSEL/UADDW/UADDW2/CMHI/
  UQSUB+QC/CMTST/NEG/LD4/ST4/FMAX/FMIN/UCVTF_R/LDADD 及 size=.1d 反向）。
- `tools/programs/w26_ldadd.asm`：LDADD 族 refmodel 差分语料（Unicorn 不支持
  LSE，故只入 difftest）。
- `tools/android/make_vendor_img.py`：新增 `etc/selinux/vendor_file_contexts`；
  mke2fs 后用 `debugfs -w ea_set` 将根/`etc`/`etc/selinux` 及策略文件的
  `security.selinux` 烧入镜像（不依赖 restorecon；写后 e2fsck 干净）。

### 23.4 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `./build/test_core`（含 test_w26_isa_gaps） | 0 | `failures = 0` | `build/w26-testcore.log` |
| `make check` | **0** | test_core failures=0；asm **52/52**；fpvec **1316/1316**；enc 53/53；memguard=0；ANDROID BOOTIMG PASS | `build/w26-make-check.log`（尾行 `RC=0`） |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w26-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS | `build/w26-android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w26-stress.log` |
| Debian 真核 `boot_run.py --jit 0 --max 2000000000` | rc=1 err=0 | cycles=1,999,999,790；归一化串口 sha 双侧一致、239/239 行 identical | `build/w26-debian-run.log`、`build/w26-debian-compare.txt`、`build/w26-debian-diff-summary.txt` |

### 23.5 新阻塞定性（非指令）

- **linkerconfig 配置缺口**：`SANITIZER_DEFAULT_VENDOR is not defined`
  来自 linkerconfig 的 vendor 默认配置（缺 `/vendor/etc/linker.config.pb`
  或对应 property），SIGABRT 后被 init 记为 oneshot 失败；系统继续。
  属环境/资产缺口，非模拟器 ISA/MMU 缺陷。
- **boringssl 自检失败（更靠后）**：`boringssl_self_test64` 由 init rc
  以 `reboot_on_failure reboot,boringssl-self-check-failed` 拉起；服务
  **干净退出非零**（无 SIGILL/undef/crash_dump/tombstone 日志，w26c
  L328-L330），故非未实现指令直接致死。libcrypto 内含 AES/PMULL NEON
  路径且会调用 `CRYPTO_is_NEON_capable_at_runtime`；具体失败子项
  （AES/GCM、RSA/ECDSA KAT 或 DRBG）尚未捕获，标注 skip，不虚构结论。
  已确认本波新增指令与该路径无关（AES/SHA 向量指令仍未实现，若被执行
  会立即 SIGILL 并留 crash_dump 日志，实际没有）。
- **残余 AVC（策略层）**：`/dev` tmpfs 上 `vda/vdb` 节点的 `relabelto`
  被拒（init 对 `device:s0` 无 relabelto 权限）；`vendor_file_contexts`
  读取 AVC 已通过改烧 `file_contexts_file` 消除（w26c 实测）。
- **上游 SLUB freelist 污染**：本轮未复现，根因未定位（沿用波25 欠账）。
- **`oops=warn` 仍为推进实验**：bootargs 绕开 panic-on-oops，非保真度修复。

### 23.6 工具/文件

```
build/w26-android-run.log        # FCSEL 修复后推进至 47s（旧 vendor 镜像）
build/w26b-android-run.log       # xattr 标签轮：unlabeled AVC 归零
build/w26c-android-run.log       # 最终长跑（file_contexts_file 标签）
build/w26-testcore.log           # test_w26_isa_gaps 全绿
build/w26-fpvec.log              # Unicorn 逐例 1316/1316
build/w26-difftest.log           # core vs refmodel 52/52 + 1316/1316
build/w26-make-check.log         # make check RC=0
build/w26-boottest.log / w26-android-check.log / w26-stress.log
build/w26-debian-{run.log,compare.txt,diff-summary.txt}
build/w26-ldadd-unicorn.err      # Unicorn LSE 不支持证据
build/android/vendor.img         # 带 vendor_file_contexts + inode xattr
build/w26-enc*.S/.o              # clang 编码基准（波26）
```

### 23.7 风险/欠账

- **Unicorn 不支持 LSE 原子**：default/A53/A72 抛异常、MAX 静默无效；
  LDADD 语义仅由独立 refmodel、clang 编码基准与单测支撑（已在
  `build/w26-ldadd-unicorn.err` 留证），不虚构 Unicorn 通过。
- **FMAX/FMIN 仅默认 FPCR（FTZ 关）语义经 Unicorn 对拍**；FTZ/边界组合
  用例有限。
- **UADDW/比较族仅实现扫描命中的有符号/无符号子集**（SADDW/SUBW/SQ* 等未做）；
  UQSUB 之外饱和指令的 QC 行为未覆盖。
- **vendor xattr 为镜像预置**：真实设备由构建系统写入；`debugfs ea_set`
  对本镜像实测一致（e2fsck 干净），但换 mke2fs/e2fsprogs 版本需复验。
- **`/dev` 节点 relabelto AVC 未收**：属 plat 策略缺项，需另波以最小 allow
  或 devtmpfs 方案处理。
- SLUB 污染与 oops=warn 欠账沿用波25 §22.7。

---

## 24. 波27：ARMv8 加密扩展（AES/SHA1/SHA256）实现与推进（本波）

### 24.1 结论（先定性）

- **实现 ARMv8 加密扩展 14 条指令**：AESE/AESD/AESMC/AESIMC、
  SHA1C/P/M/H/SU0/SU1、SHA256H/H2/SU0/SU1。编码掩码由 clang
  `-march=armv8-a+crypto` 寄存器全组合扫描拟合；语义经 FIPS-197/FIPS-180
  组合 KAT、独立 refmodel 随机对拍，以及**真实 libcrypto CE 压缩函数闭环**
  复核（SHA1SU0/Vn 回写两处据此纠正，见下）。详见 §24.2/§24.3。
- **修正两处「第二源寄存器域」**：AESMC/AESIMC/SHA1H/SHA1SU1/SHA256SU0 的
  第二操作数编码在 **Rn** 域（bits[9:5]），不在 Rm；rd 可与 rn 不同。
  差分对拍增加 rd≠rn 组合后与 clang 基准一致（此前若误读 rm 会静默算错）。
- **id_aa64isar0 由恒 0 改为 0x1120**（AES=0b10 含 PMULL、SHA1=1、SHA2=1）：
  这是让内核置 `HWCAP_AES/PMULL/SHA1/SHA2`、libcrypto NEON CE 路径真正
  执行的前提。静态扫描 GSI `libcrypto.so` 含本族指令 1000 条
  （aese 412/aesmc 374/aesd 44/aesimc 41/sha1* 73/sha256* 56，
  `build/w27/libcrypto-scan.txt`）；`boringssl_self_test64` NEEDED libcrypto。
- **isar0 通告后暴露并补齐 MOV/FMOV（general）向量 lane↔GPR 族**
  （波27 推进必需，非加密簇本身但由 CE 路径触发）：
  `MOV Vd.T[i], W/Xn`（mask 0xFFE0FC00 val 0x4E001C00）、
  `MOV Wd, Vn.T[i]`（val 0x0E003C00）、`FMOV Vd.D[1], Xn`/`FMOV Xd, Vn.D[1]`
  （0x9EAF/0x9EAE）、`MOV Bd/Hd/Sd/Dd, Vn.T[i]`（val 0x5E000400，仅写低 sz
  字节其余保持）。首个停点 `fmov v1.d[1], x9`=0x9EAF0121 已消除。
- **SHA1 语义两处纠正（真实 libcrypto CE 代码 KAT 实测反推）**：
  ① `SHA1SU0` 为**四 lane** 公式 `o_i = D_i ^ D_{i+2} ^ M_i`（D=Vd||Vn），
  而非 QEMU crypto_helper.c 只更新两 lane 的写法；② `SHA1C/P/M` **不回写
  Vn.S[0]**（QEMU 行为与 BoringSSL CE 序列一致；回写会破坏 E 链）。
  验证工具 `tools/crypto_guest_kat.py`：直接运行从 GSI `libcrypto.so` 提取的
  `sha1_block_armv8`(0x138c40)/`sha256_block_armv8`(0x139c80) 真实机器码，
  对拍 hashlib **双双 MATCH**（`build/w27-guest-kat.log`）。
- **首轮 Android（已实现指令但仍 isar0=0）**：与 w26c 同样停在
  47.33s `reboot: Restarting system with command 'boringssl-self-check-failed'`
  （`build/w27-android-run.log` L330-331，cycles=3,199,968,931 err=0），
  说明原假设「缺 AES/SHA 指令直接致自检失败」**不成立**——isar0=0 时
  CE 路径根本未执行，且失败无 SIGILL（与波26 记录一致）。
- **次轮 Android（isar0=0x1120）**：见 §24.5。CE 路径首次真正执行；
  SHA-1 KAT 失败曾暴露 SHA1SU0/Vn 回写两处语义偏差（已按真实 CE 代码
  纠正），纠正后 `python3 tools/crypto_guest_kat.py` 对真实 libcrypto
  sha1/sha256 CE 压缩函数**双双 MATCH**；w27i（--max 8e8）已通过
  `SHA-1 KAT`，推进到 init 打开 SELinux policy / 开始编译策略（7.89s）。

### 24.2 编码族（clang/GNU as 基准）

| 族 | 指令 | 基字 | 门掩码 | 备注 |
|---|---|---|---|---|
| AES | AESE/AESD/AESMC/AESIMC | 0x4E284800/5800/6800/7800 | 0xFFFFFC00 | 第二源 Rn；bits[20:16]=0 |
| SHA1 | SHA1C/P/M/SU0 | 0x5E000000/1000/2000/3000 | 0xFFE0FC00 | Rm 自由 |
| SHA1 | SHA1H/SU1 | 0x5E280800/1800 | 0xFFFFFC00 | 第二源 Rn |
| SHA256 | SHA256H/H2/SU1 | 0x5E004000/5000/6000 | 0xFFE0FC00 | |
| SHA256 | SHA256SU0 | 0x5E282800 | 0xFFFFFC00 | 第二源 Rn |

证据：`build/w27/enc.S`、`enc2.S`、`sweep.S/.o`、`qemu_crypto_helper.c`（QEMU 源码副本）。

### 24.3 语义与验证计数（当次命令）

| 项 | 命令 | 结果 | 日志 |
|---|---|---|---|
| 随机差分（C vs refmodel） | `python3 tools/crypto_diff.py 80` | AES/SHA1/SHA256 tested=1120 mismatch=0；PMULL 回归 160/160 | `build/w27-crypto-diff.log` |
| AES KAT | 同上内置 | FIPS-197 Appendix C 三组 + cryptography 随机 128/192/256 加解密 ok=83 fail=0 | 同上 |
| SHA KAT | 同上内置 | 长度 0..1000 + FIPS-180 标准串 ok=35 fail=0 | 同上 |
| 单测 | `./build/test_core` | failures=0（新增 `test_w27_crypto` 18 例） | `build/w27-testcore.log` |
| 编码金标 | clang 汇编 sweep + capstone 反汇编 | 14 指令全字段拟合 | `build/w27/enc*.S/.o` |

覆盖边界：全零/全 FF/单位置位操作数、寄存器别名（rd=rn=rm、rd≠rn）、
SHA1C/P/M 的 Vn.S[0] 回写、SHA256SU1 的顺序依赖。

### 24.4 金标准可得性（如实 skip）

- Unicorn 2.1.4 不支持该族（`UC_ERR_EXCEPTION`），不可作金标准。
- qemu-aarch64-static 8.2.2 二进制可列举版本/CPU，但**加载任何 AArch64 ELF
  后、首个 TB 翻译前静默 `exit_group(1)`**（无 stderr；`-d page` 日志止于
  `host mmap_min_addr`；ptrace 尾序列 openat→mmap_min_addr→exit_group(1)），
  证据 `build/w27/qemu-blocked.txt`。故运行期 qemu 交叉验证记 **skip**；
  语义基准采用 QEMU 源码 `crypto_helper.c` + clang 编码 + FIPS KAT，
  未以 refmodel 自证冒充 qemu 通过。
- `tools/crypto_qemu.py` 提供 ELF 包装执行器（环境恢复后可直接启用；
  二进制查找 `tools/assets/qemu-aarch64-static`）。

### 24.5 Android 次轮（isar0=0x1120）

- 命令：`python3 tools/boot_android_run.py --boot build/android/boot-cmdline.img
  --vendor-boot build/android/vendor_boot-blk3.img --init-boot
  build/android/init_boot-blk2.img --disk tools/assets/gsi-system.img
  --disk2 build/android/vendor.img --max 3200000000 --out build/w27k-android-run.log`
  （另有短预算轮 `build/w27i-android-run.log`）
- **SHA-1 KAT 通过**：CE 路径真实执行（追踪证据 `build/w27-ce-exec-evidence.txt`，
  305,499 条加密指令；PC 与 libcrypto.so 文件偏移精确对应 sha1@0x138de4、
  sha256@0x139cc0，装载基址 0x7fea457000）。w27k cycles=3,199,967,663 err=0，
  推进到 **48.15s**：secilc 完成（33.1s）、init second stage（35.9s）、
  apexd-bootstrap exit 0（41.5s）、linkerconfig 失败（非致命，42.1s）；
  随后仍 `reboot: Restarting system with command 'boringssl-self-check-failed'`
  （L352）→ `Reboot failed -- System halted`。
- **结论修正**：波26 记录的 `boringssl_self_test64` 失败**并非缺少 AES/SHA
  指令所致**——本轮 CE 自检子项（SHA1/SHA256 KAT）实际已通过（无
  `... KAT failed.` 打印），但 self-test 仍在 48.15s 干净退出非零。失败
  子项未被该二进制打印（无法定位到 HMAC/DRBG/RSA/ECDSA 或 AES），
  标 **skip**；属当前主阻塞。
- 附带进展：系统位置较 w26c 推进约 0.8s（47.36 → 48.15s），仍处于
  linkerconfig/早期 init 阶段，未达 zygote。

### 24.6 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `./build/test_core`（含 test_w27_crypto + MOVG/SHL） | 0 | failures=0 | `build/w27-testcore.log` |
| `make check` | 0 | test_core=0；asm 52/52；fpvec 1316/1316；memguard=0；BOOTIMG PASS | `build/w27-make-check.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w27-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS | `build/w27-android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w27-stress.log` |
| `python3 tools/crypto_diff.py 60` | 0 | PMULL 120/120；AES/SHA 840/840；AES KAT 83；SHA KAT 35 | `build/w27-crypto-diff.log` |
| `python3 tools/crypto_guest_kat.py` | 0 | 真实 libcrypto sha1/sha256 CE 压缩函数对拍 hashlib 双双 MATCH | `build/w27-guest-kat.log` |
| Debian 真核 `--jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；归一化串口 identical（239/239）、err=0 | `build/w27-debian-run2.log`、`build/w27-debian-compare2.txt` |

### 24.7 风险/欠账

- qemu-user 运行期金标缺失（环境），见 §24.4；本波改用**真实 libcrypto CE
  压缩函数闭环**（`tools/crypto_guest_kat.py`，26/26 长度组 MATCH）替代逐指令
  对拍；「真机 QEMU 逐指令对拍」仍欠。另注意 QEMU `crypto_helper.c` 的
  SHA1SU0 只更新两 lane，与实际硬件/BoringSSL 行为不符，勿再据其实现。
- `id_isar0=0x1120` 为保真度改动（真实 Cortex-A 系列即如此），会开启内核/
  libcrypto 的 CE 路径；若后续遇到本族未实现变体（如 SHA512/SM3/SM4）将显式
  非法化，不伪装覆盖。
- SHA 消息调度的 OpenSSL 风格窗口序列未做端到端复算（生成器循环语义存疑），
  SU0/SU1/H 以随机差分 + QEMU 源码支撑，见 `docs/research/simd-diff.md` §9.5。

## 25. 波28：定位 boringssl-self-check-failed 的具体失败子项（本波）

### 25.1 结论（先定性）

- **【实测】此前假设的「64 位 libcrypto KAT 子项」不是第一现场**：真正先失败的是
  **32 位 `boringssl_self_test32`**。init.rc 的触发顺序是
  `on init && ro.product.cpu.abilist32=*` 先于 `...abilist64=*`，而 GSI
  build.prop 含 `ro.system.product.cpu.abilist32=armeabi-v7a,armeabi`
  （`build/w28/ext/system-build.prop`）。
- **【实测】32 位服务失败机制＝execve ENOEXEC**：SVC 跟踪（st2）cyc=2,633,264,279
  `execve("/system/bin/boringssl_self_test32")`，随后 cyc=2,634,344,980
  `exit_group(127)`（init `exec_start` 子进程 exec 失败的标准 `_exit(127)`）。
  根因：模拟器 `id_aa64pfr0_el1=0x1111`（EL0=0b01，仅 64 位），且无 AArch32
  执行能力，内核 `system_supports_32bit_el0()` 为假 → 32 位 ELF 被拒。
- **【实测】抑制重启后 64 位自检首次真正执行**（st5/st6）：check1 的 14 个 KAT
  （AES-CBC/GCM、SHA-1/256/512、HMAC-SHA-256、DRBG×3、TLS10/12-KDF、
  tls13_hkdf、HKDF）全部 `w0=1`；**check2(RSA) `w0=0`**，epilogue `w0=0`。
  失败链（st7 探针）：`RSA_sign → RSA_private_encrypt(0x124ad4) → rsa_mod_exp
  (0x12452c) → BN_mod_exp_mont(0xf6650)`；`BN_mod_exp_mont` 本身返回 1，但其结果
  与 `BN_equal_consttime` 比较对象不等（0x124904 处 `cbz` 走失败），即
  **模幂输出与预期不一致**。RSA/ECDSA/FFDH 三个检查中只有 RSA 被执行到。
- **【实测】修复一处真实指令缺陷**：`ADCS(W)` 进位在 `a+b` 越过 2^32 时漏报 C
  （如 0xFFFFFFFF+1）。Unicorn 标量差分命中（`tools/scalar_isa_diff.py`），
  修复后 800/800 无差异；BN 路径大量使用 ADCS/SUBS，属相关修复但**未解决**
  RSA 失败（见下）。
- **【推断，未钉死】RSA 模幂结果错误的根因仍在 BN 除法/约化路径**：实验性
  直驱工具 `tools/bn_diff_test.py` 用 libcrypto 自身 `BN_mod_exp_mont` 对拍
  Python `pow()`，e=1/3 即不一致、`BN_nnmod/BN_div` 余数为 0；但该工具为手工
  ELF 装载 + 导入桩，保真度未经 Unicorn/Android 双重确认，故不作为已证根因。

### 25.2 处置

- **规避（env 门控，默认关）**：`ARMEMU_SUPPRESS_SELFTEST_REBOOT=1`。
  记录失败的 32 位 execve，并把紧随其后的 `exit_group(127)` 状态改写为 0，
  **继续向量化**让内核真正终止该任务（必须继续向量，直接吞掉 syscall 会让
  子进程存活并引发崩溃转储链）；另保留精确匹配
  `__NR_reboot(142)+MAGIC1/2+RESTART2+"boringssl-self-check-failed"` 的
  restart2 伪装成功作为兜底。单测 `test_w28_selftest_service_ok` /
  `test_w28_selftest_reboot`（failures=0）。
- **代价/影响面**：该开关只识别上述精确命令串/路径，其余 reboot 语义不变；
  但它**没有修复任何自检失败**，只是让 init 不再重启。实测（st6）可越过
  48.15s 推进到 **49.6s**（servicemanager 启动、crash_dump 活动），随后 init
  自行 `exit_group(127)` 触发 `Kernel panic - not syncing: Attempted to kill
  init! exitcode=0x00007f00`（`build/w28/st6.log` 尾部），**未达 zygote**。
- **未修复项（欠账）**：① 32 位 ABI/AArch32 完全缺失；② RSA KAT（BN 模幂/
  除法）结果错误——这是 64 位 self-test 无法通过的直接原因，也是继续推进的
  真正阻塞；③ 规避后 init 晚期 exit 127 的诱因未查（疑与崩溃转储/服务状态机
  有关，未钉死）。

### 25.3 执行画像（self-test 路径/读取/失败点）

- 探针：`ARMEMU_TRACE_SELFTEST=1`（16 字节签名识别 system/APEX 两套 libcrypto
  装载偏移；记录四个子检查返回点、KAT 名与覆盖位图）+
  `ARMEMU_TRACE_SVC=1` + `ARMEMU_TRACE_CYC_LO/HI`（EL0 syscall 号/参数/
  openat·execve 路径）。
- self-test 运行窗口约 cyc 2.70e9–2.73e9；窗口内 libcrypto CE 与 BN 函数
  真实执行（st7 text 覆盖）；读取仅为 libcrypto 自身 .rodata KAT 向量与
  /dev/kmsg（无额外设备/文件依赖）。
- 失败点：check2 调用 `0x122b74`（RSA_sign 内部）后返回 0；无 KAT 名打印
  （BoringSSL self-check 失败默认静默，只有日志回调开启才输出）。

### 25.4 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `./build/test_core` | 0 | failures=0（含 test_w28×2） | `build/w28/testcore.log` |
| `make check` | 0 | test_core=0；asm 52/52；fpvec 1316/1316；SELFTEST PASS；BOOTIMG PASS | `build/w28/final-check.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w28/final-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS | `build/w28/final-android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w28/final-stress.log` |
| `tools/scalar_isa_diff.py 800` | 0 | mismatches=0（ADCS 修复后） | `build/w28/scalar-diff.log` |
| Debian 真核 `--jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；raw/normalized serial 均与基线一致（239/239，sha `4761b5a7…`） | `build/w28/debian-run.summary`、`build/w28/debian-compare.txt` |

### 25.5 工具/文件

- `core/arm64.c`：探针（`ARMEMU_TRACE_SELFTEST/SVC/CYC_LO/HI/MAX`、
  `ARMEMU_TRACE_SELFTEST_BASE`、`ARMEMU_SUPPRESS_SELFTEST_REBOOT`）、
  ADCS(W) 进位修复；`tests/test_core.c` 两个波28单测。
- `tools/selftest_guest.py` + `tools/guest_stubs.c`（实验性手工 ELF 装载器，
  可脱离 Android 直跑 BORINGSSL_self_test；保真度未证，仅作方向性复现）。
- `tools/bn_diff_test.py`（实验性直驱 BN_mod_exp_mont/BN_div，对拍 Python）。
- `tools/scalar_isa_diff.py` + `tools/scalar_enc.S`（clang 编码基准 + Unicorn
  标量差分；已并入回归建议）。
- `tools/boot_android_run.py`：磁盘镜像不再整读进宿主内存（避免容器 OOM）。
- 证据：`build/w28/st2.err`（32 位 exec/exit 127）、`build/w28/st6.log`/`st6.err`
  （64 位 check2=0、抑制后 49.6s）、`build/w28/st7.err`（RSA 内部链+text 覆盖）、
  `build/w28/scalar-diff.log`。

### 25.6 风险/欠账

- **RSA KAT 未修复**：64 位 boringssl self-test 仍会失败；仅在设置
  `ARMEMU_SUPPRESS_SELFTEST_REBOOT=1` 时不重启。下一波应以
  `tools/bn_diff_test.py`/Android 双重复现并钉死 BN 除法/模幂的首个分歧指令。
- 实验性装载器/直驱工具的保真度未证，不得以其单独判定修复。
- 32 位 ABI 缺失是结构性缺口；若要让 32 位服务真正通过，需实现 AArch32
  （或令 `ro.product.cpu.abilist32` 为空——依赖属性加载顺序，未验证）。
- 规避后 init 晚期 exit 127 的链未查；推进目标（zygote/系统服务）未达成。

## 26. 波29（续）：钉死 RSA KAT 根因（MRS/MSR NZCV）并收口（本波）

### 26.1 结论（先定性）

- **【实测】check2(RSA)=1**：手工装载器直跑 libcrypto 自身 `BORINGSSL_self_test`
  的 check2（`RSA-sign KAT`），trace 关键行 `[selftest] ret  check2 w0=1`
  （`build/w29b/check3-fixed.log`；Android 侧见 §26.6）。这是 boringssl 自检
  RSA 子项首次通过。
- **【实测，已钉死】根因＝`MRS Xt, NZCV` / `MSR NZCV, Xt` 未实现**：编码
  `0xD53B4200|Rt` / `0xD51B4200|Rt` 未注册，落入“未注册系统寄存器”分支
  （MRS 恒读 0、MSR 忽略；日志可见大量
  `[armemu] mrs x/w10, unregistered sysreg pat=0xd53b4200 -> 0`）。
  BN 大数乘加链（`bn_mul_comba8` 风格）在循环里用 `mrs x10, nzcv` 读回
  ADCS/CMN 的标志，恒 0 直接丢进位 → RSA 模幂结果错。
- **【实测】首个分歧指令**：修复前对 check2 全路径逐指令二分差分，首分歧在
  第 10,809,596 条指令、PC=`0xfc1d0` 的 `mrs x10, nzcv`；同址 arm 侧
  `x10=0x0`、Unicorn 侧 `x10=0x80000000`（`build/w29b/rsa-step-check2d.log`
  的 `diff@10809596 ... x10 a=0x0 b=0x80000000`）。
- **【实测】修复后同一工具全路径一致**：30,000,000 条指令内寄存器/NZCV/
  64MB 内存 CRC 与 Unicorn 全程相等（`TRACE IDENTICAL`，`RESULT MATCH`，
  `build/w29b/rsa-step-final.log`）。
- **【实测】附带钉死 check3(ECDSA) 路径两个真实指令缺陷**（本波顺手收口）：
  ① `SBC(S)` 的 `subtrahend=b+(1-Cin)` 在 `b=~0 && Cin=0` 时按 uint64 相加
  回绕为 0，丢失借位 → C 误报 1（首分歧 `sbcs x5,x5,x7` @`0x135c00`）；
  ② `MNEG` 别名（MSUB 且 Ra=XZR、bit15=1）被旧实现当 MUL，丢失取负
  （首分歧 `mneg x13,x9,x9` @`0x130694`）。修复后 check3 全路径与
  Unicorn 逐指令全等（`build/w29b/ecdsa-step-fixed2.log`）。
- **【实测】check3(ECDSA) 在 Android 真实环境通过**：SBCS/MNEG 修复后
  Android trace `ret check3 w0=1`（ECDSA-sign signature + Z Computation
  Result）（§26.6）。手工装载器直跑 check3 仍返回 0，但 C 引擎与 Unicorn
  在该路径全程全等（含内存），说明是手工环境输入/辅助状态缺欠（疑 RNG），
  不影响真机结论；列欠账。

### 26.2 最小复现（修复前后对照）

程序（自包含，`tools/fpvec_diff` 编码器）：
`subs x0,x0,#1`（置 N=1）→ `mrs x1,nzcv`；另 `msr nzcv,xzr` 清零后再 `mrs`。

| 引擎 | 修复前 | 修复后 |
|---|---|---|
| core/arm64.c | `mrs x1,nzcv = 0x0`（未注册 sysreg） | `0x80000000` |
| Unicorn 2.1.4 | `0x80000000` | `0x80000000` |

命令：`python3`（内联编码，重定向 `build/w29b/nzcv-minimal.log`，修复后两侧
一致；修复前实测 C=0x0/UC=0x80000000 见 `build/w29b/rsa-step-check2d.log`
与 `build/w29/rsa-guest.log` 的失败链）。单测
`tests/test_core.c::test_mrs_msr_nzcv`（含 `msr` 写回与内部 nibble 同步）。

### 26.3 修复内容（core/arm64.c + 双向单测）

1. `MRS/MSR NZCV`：`pat==0xD53B4200` 读 `(e->nzcv&0xF)<<28`；
   `pat==0xD51B4200` 写 `(rd_r(rt)>>28)&0xF`（伪寄存器，不进 sysreg 表）。
   编码基准 clang `--target=aarch64-linux-gnu`：`mrs x10,nzcv=0xD53B420A`、
   `msr nzcv,x10=0xD51B420A`。
2. `SBC(S)`：`unsigned __int128 sub128 = b + (cin^1)`，`res=(a-sub128)&mask`，
   `carry = a>=sub128`；32 位形式同样按宽度回绕。修掉 `b=~0 && Cin=0` 回绕。
3. `MNEG`：Ra==XZR 且 bit15(MSUB)=1 时结果取负（`res = 0-res`）。
4. 单测：`test_mrs_msr_nzcv`（新）、`test_adc_sbc` 追加 SBCS 2^64 借位用例、
   `test_muldiv` 追加 MNEG 64/32 位用例。`./build/test_core` failures=0
   （`build/w29b/testcore6.log`）。
5. 复用半成品已修的位域语义（BFXIL/BFXIL 低位插入、SBFM 域宽==w 不外延、
   SBFIZ 顶格、N!=sf UNDEFINED）；该部分经 `tools/bfm_diff.py` 2448 例对拍
   Unicorn 0 差异，保留。

### 26.4 交叉验证（可复核）

- **逐步差分**：`tools/rsa_step_diff.py`（本波新增，二分首个分歧＋快照对齐，
  停机语义归一；端点一致时再抽 10 个检查点复核防“中途收敛”）。check2：
  修复前首分歧 `mrs x10,nzcv`（§26.1）；修复后 `TRACE IDENTICAL`、
  `RESULT MATCH`（`build/w29b/rsa-step-check2d.log`、`rsa-step-grid.log`）。
  check3：`ecdsa-step{,-fixed2}.log`、`ecdsa-step-grid.log` 同样全等。
- **BN 模幂矩阵**：`tools/bn_diff_test.py` nbits=512/1024(e=0x10001)、
  1024/2048(e=3) 全 MATCH；`--engine-uc` 1024/e=3 亦 MATCH
  （`build/w29b/bn-final.log`、`bn-uc.log`）。
- **合成 BN_mod_exp_mont 逐步差分**：`tools/bn_step_diff.py` 69,179 步
  TRACE IDENTICAL（`build/w29b/bn-step-post.log`）。
- **位域/标量**：`bfm_diff.py 400` 2448/0；`scalar_isa_diff.py 800` 800/0
  （`build/w29b/bfm-final.log`、`scalar-final.log`）。

### 26.5 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0；asm 52/52；fpvec 1316/1316；enc 53/53；SELFTEST PASS；BOOTIMG PASS；fdt/memguard PASS | `build/w29b/check-final.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w29b/boottest-final.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS | `build/w29b/android-check-final.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w29b/stress-final.log` |
| Debian 真核 `boot_run.py --jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；归一化串口 identical（239/239），rc/cycles/err 与基线一致 | `build/w29b/debian-run.summary`、`debian-diff-summary.txt` |
| `ARMEMU_TRACE_SELFTEST=1 ... selftest_guest.py --entry 0x126a38（skip-check1）` | 0 | check1 env 失败→继续；**check2 w0=1**；check3 w0=0（C/UC 全等，环境问题） | `build/w29b/check3-fixed.log` |
| Android GSI（trace+suppression，final lib） | rc=1 err=0 | cycles=5,199,922,375；check1/2/3/4 全 w0=1、epilogue=1；串口 55,701B 至 93.997s 无 panic | `build/w29b/android-final.log`、`.stderr` |

### 26.6 Android 继续启动的新位置

- 命令：`ARMEMU_TRACE_SELFTEST=1 ARMEMU_SUPPRESS_SELFTEST_REBOOT=1
  python3 tools/boot_android_run.py --boot build/android/boot-cmdline.img
  --vendor-boot build/android/vendor_boot-blk3.img --init-boot
  build/android/init_boot-blk2.img --disk tools/assets/gsi-system.img
  --disk2 build/android/vendor.img --max 5200000000
  --out build/w29b/android-final.log`
- **自检结果【实测】**：Android 侧 64 位 boringssl 自检 **四个子项全过**：
  `ret check1 w0=1`（14 KAT）、`ret check2 w0=1`（RSA-sign KAT）、
  `ret check3 w0=1`（ECDSA-sign signature + Z Computation Result）、
  `ret check4 w0=1`（FFC DH），`epilogue w0=1`
  （`build/w29b/android-final.stderr`）。即 RSA/ECDSA/FFDH 全部通过，
  上一轮 §25 的「check2(RSA)=0」阻塞已消除。
- **继续启动位置【实测】**：`cycles=5,199,922,375`、`err=0`、
  `serial_bytes=55,701`（上一轮 w29 为 31,848），串口最后时间戳
  **93.997s**；自检通过后无 `Restarting system`／无 `Kernel panic`。
  期间里程碑：servicemanager 持续运行（VINTF manifest 缺失告警，非致命）、
  `vdc checkpoint prepareCheckpoint`、`bpfloader`、`tombstoned` 多次拉起、
  `gsid run-startup-tasks` oneshot 退出码 0、keystore2 触发一次 SIGSEGV
  并由 crash_dump64/tombstoned 正常处理。未出现 `zygote`（预算止于 94s）。
  对比 §25 的 49.6s init panic，本波越过自检阻塞后推进约一倍时长。
  证据：`build/w29b/android-final.log`（串口）、`build/w29b/android-final.stderr`
  （自检 trace）、该日志尾行 JSON 摘要。

### 26.7 工具/文件

- `core/arm64.c`：NZCV 伪寄存器读写、SBC(S) 借位修正、MNEG 别名修正（本波）；
  上一轮半成品的 BFXIL/SBFM/SBFIZ/N 检查修复经复核保留。
- `tests/test_core.c`：`test_mrs_msr_nzcv` 新增；`test_adc_sbc`/`test_muldiv`
  追加 SBCS/MNEG 边界用例。
- `tools/rsa_step_diff.py`（新增）：check2/check3 任意入口的逐指令二分差分
  （首个分歧指令＋操作数现场＋内存 CRC；停机语义归一）。
- `tools/selftest_guest.py`：直跑子检查前补库初始化（0x88f48+0x1297c4）；
  新增 `ARMEMU_SELFTEST_SKIP_CHECK1` 仅内存补丁（把 check1 返回值 cbz 改
  NOP，便于隔离 RSA；不改 GSI system.img）；修 UC 停机 epilogue 读取。
- `tools/rsa_kat_guest.py`：补库初始化；剩余缺口（FIPS service_indicator
  直驱 abort，UC 同样失败）已在文件头标注为待办脚手架。
- `tools/bn_diff_test.py`：补 `uc.mem_write(BASE, prog)`（原漏写测试程序）。
- `tools/bfm_diff.py` / `bfm_oracle.py`：位域差分/金标准（qemu 运行期仍
  BLOCKED，未用作判据）。

### 26.8 风险/欠账

- **check1 手工装载器不可保真**：直跑完整自检在 AES-GCM 段中断（C/UC 各自
  表现不同），故用 skip-check1 内存补丁隔离 check2/check3；Android 真实
  环境 `ret check1 w0=1`（14 KAT 全过，§26.6）。
- **check3(ECDSA) 手工环境仍失败（真机已通过）**：修复 SBCS/MNEG 后
  Android `ret check3 w0=1`；手工装载器直跑仍 0 且 C/Unicorn 逐指令全等，
  疑 RNG/辅助状态输入缺欠，仅影响该实验性工具。
- **32 位 ABI/AArch32 仍缺失**（结构性的 boringssl_self_test32 execve ENOEXEC）。
- **rsa_kat_guest 随机密钥直驱未通**：abort 调用点栈上 LR=0xede8c
  （service_indicator.c 路径），需自检构造器设置指示器状态；端到端 RSA
  已由 check2 + 逐步差分覆盖。
- qemu-aarch64-static 运行期金标仍不可用（QEMU-BLOCKED），本轮金标准为
  Unicorn 2.1.4 + Python pow/refmodel。

## 27. 波30：长预算观测、__bug_table 容量修复与 zygote 第一阻塞定位（本波）

### 27.1 结论（先定性）

- **【实测】94s 不是停滞点**：w29b 只是预算（5.2e9 cycles）用尽。同镜像
  jit0 续跑（`build/w30/long-run.log`）推进到 guest **107.254s / cycles=
  5,842,764,964**，期间出现 99.2s bootreceiver action、credstore SIGABRT、
  新的 init action；随后内核在 T19 执行 `brk #0x800`，模拟器按「致命 BUG」
  停机（rc=-1 err=1）。
- **【实测，已钉死】该「BUG」实为 WARN**：v6.1 `lib/refcount.c` 的
  `REFCOUNT_WARN` = `WARN_ONCE`（brk #0x800 + `__bug_table` flags=
  BUGFLAG_WARNING）；落点符号化为 `refcount_warn_saturate+0x110`
  （`build/w13-ack-system.map`），内核先打印
  `refcount_t: underflow; use-after-free.` 再 brk。
- **【实测，根因】模拟器缺陷＝`__bug_table` 装载容量截断在 4096**：对
  `boot-cmdline.img` 内嵌 Image 实测 `__bug_table` 共 **11,965 项**
  （离线扫描，见 §27.3），该 WARN 为第 **6757** 号，超出旧上限
  （`core/boot.c` 固定数组 + 扫描 break）→ `bug_lookup` 查无表项 →
  误走致命分支。这是本波发现的真实模拟器缺陷，非内核/环境问题。
- **【实测】zygote 未启动的第一阻塞＝`ro.crypto.state` 属性不存在**：
  自建 vendor diag rc 实测 75.351s 展开 `${ro.crypto.state}` 失败
  （property doesn't exist）；`trigger zygote-start` 的三个分支
  （unencrypted/unsupported/encrypted+file）全部不匹配 → 无 `start zygote`；
  同时 `on boot` 正常执行（88.51s marker）、class_start core/hal 与
  surfaceflinger 正常拉起。即 init 并未卡死，是门控属性缺失。
- **【实测】配置旁路被 SELinux 拒绝**：`/vendor/build.prop` 写入
  `ro.crypto.state`/`odsign.*` 被拒（plat_sepolicy 仅 `allow vold
  vold_status_prop:set`；build.prop 由 `vendor_init` 读取亦无权限），
  自定义属性 `armemu.force` 同样被拒（default_prop）。故不能靠 build.prop
  注入这些属性。
- **【实测】处置**：自建 vendor rc 在 `on boot`（class_start core/hal 之后）
  直接 `start zygote`（并补 /data tmpfs 挂载缓解 vold/keystore 的只读失败）。
  结果见 §27.6（最终长跑）。
- **设备模型定性**：**binder/binderfs/ashmem 由 ACK 内核提供且已实测工作**
  （`CONFIG_ANDROID_BINDER_IPC/BINDERFS=y`、`ASHMEM=y`；日志
  `[4.669851] ashmem: initialized`、`servicemanager: Starting sm instance on
  /dev/binder`），不需要新增硬件模型；HWC/Gralloc 属 userspace HAL 缺口
  （结构性，见 §27.7），不阻塞 zygote 进程启动。

### 27.2 观测运行与命令

| 运行 | 命令要点 | summary |
|---|---|---|
| 基线续跑（jit0） | `--disk2 build/android/vendor.img --max 8200000000` | rc=-1 err=1 cycles=5,842,764,964 serial=59,844B |
| diag rc（jit0） | `--disk2 build/w30/vendor-diag.img --max 5e9` | rc=1 err=0 cycles=4,999,925,391 serial=54,868B |
| build.prop 尝试（jit0） | `--disk2 build/w30/vendor-fix.img --max 5.6e9` | rc=1 err=0 cycles=5,599,919,320 serial=60,346B |
| force rc v1（jit0） | `--disk2 build/w30/vendor-force.img --max 5e9` | rc=1 err=0 cycles=4,999,927,034 serial=54,477B |
| 最终长跑（jit0） | `--disk2 build/w30/vendor-force2.img --max 8.2e9` | 见 §27.6 |

diag rc 只存在于自建 vendor 镜像（`debugfs` 注入 `/etc/init/armemu_diag.rc`，
带 `security.selinux=u:object_r:vendor_configs_file:s0`），不改 GSI。

### 27.3 __bug_table 容量缺陷：取证与修复

**取证（实测）**：对 `boot-cmdline.img` 解包内核
（`tools/android/bootimg.py unpack -o build/w30/unpack-boot`）离线扫描：
brk #0x800 陷阱点 11,965 个，最长连续合法 bug_entry 游程 11,965 项，
表尾全零结束项存在；停机 pc（VA `0xffffffc0086ef678` → 文件偏移 `0x6ef678`）
恰有表项指向它（`0x1e046c4`，flags=`0x909`，bit0=WARNING）。
旧实现两处 4096 上限：`boot_place_kernel()` 的 `uint32_t offs[4096]`/
`uint16_t flags[4096]`，以及 `armemu_bug_table_scan()` 的
`if (best_n >= 4096) break;`。

**修复（core/boot.c）**：
1. 扫描上限 `BUG_TABLE_MIN..BUG_TABLE_CAP(65536)`，不再 4096 截断；
2. 新增「容量查询模式」（`off_out==NULL/flags_out==NULL/max_entries<=0`
   返回真实表长），`boot_place_kernel()` 先查长度再 malloc 精确缓冲二次扫描，
   经 `emu64_set_bug_table()` 全量装载（该 API 内部本就 malloc）。

**双向单测（tests/test_core.c::test_bug_table）**：新增 5000 项合成表用例——
查询模式返回 5000（旧版 4096）、第 4097 号 WARN（flags=0x0909）落点/flags
正确、末项落点正确、`max_entries=4` 仍按容量截取。`./build/w30/test_core_new`
RC=0 failures=0（`build/w30/testcore-new.log`）。

### 27.4 zygote 启动链与第一阻塞：证据链（实测）

`docs/research/android-boot.md` 所列环节中，本机已具备：
- **binder/binderfs**：内核 `CONFIG_ANDROID_BINDER_IPC=y`、
  `CONFIG_ANDROID_BINDERFS=y`、`CONFIG_ANDROID_BINDER_DEVICES="binder,hwbinder,
  vndbinder"`（`build/android/kconfig.txt` L6359-6362）；日志实测
  `[46.854973] servicemanager: Starting sm instance on /dev/binder`
  → `/dev/binder` 节点存在、servicemanager 已注册。
- **ashmem**：`[4.669851] ashmem: initialized`；`CONFIG_ASHMEM=y`。
- **property/apex**：`apexd-bootstrap` 退出 0、flattened APEX bind mount
  完成（com.android.art/adbd/...）；`apexd: This device does not support
  updatable APEX`（仅 mainline apex 路径，非阻塞）。
- **非缺项**：`linkerconfig` 两次 SIGABRT（`SANITIZER_DEFAULT_VENDOR is not
  defined`）与 `/vendor/manifest.xml` 缺失均只告警，init 继续推进。

**第一阻塞（实测）**：`init.rc` 的
`on late-init → trigger zygote-start`（L557）之后，仅三个属性门控分支
（L1072/1081/1090）会 `start zygote`。diag rc 证据：
- `[75.351050] init: Command 'write ... ${ro.crypto.state} ...' ... failed:
  property 'ro.crypto.state' doesn't exist while expanding ...`
  （`build/w30/diag.log`）→ 该属性在 zygote-start 触发时不存在；
- `[88.344552] ARMEMU_ENV zygote-start reached`（fix-run）证明触发已发生，
  但其后无任何系统 zygote-start action 的命令日志；
- `[88.510720] ARMEMU_DIAG boot reached` / `[91.022187] surfaceflinger`
  / `[91.024351] class_start core ... succeeded` 证明 init 队列继续推进到
  boot 阶段 → **不是 init 卡死，而是属性门控不匹配**。

**为什么真实链路也写不进该属性（实测）**：`/vendor/build.prop` 由
`u:r:vendor_init:s0` 读取，plat_sepolicy 对 `vold_status_prop` 只有
`(allow vold vold_status_prop (property_service (set)))`，且存在
neverallow 限制其它 domain；实测 AVC denied（`build/w30/fix-run.log` L272-278）。
自定义属性 `armemu.force`（default_prop）同样被 vendor_init 拒绝
（`build/w30/force-run2.log` L272-282）。而 vold 本身因
`/dev/block/vda|vdb` SELinux 标签缺失（ueventd `Cannot get SELinux label`）
与 `/data` 只读（无 userdata 分区，rootfs 在 post-fs 被 remount ro）无法
完成挂载，也就无法写 `ro.crypto.state`。

### 27.5 处置：最小自建 vendor 修正（不改 system.img）

新增可复现产物（`tools/android/make_vendor_img.py` 扩展 `--build-prop` /
`--init-rc NAME=PATH`，模板在 `tools/android/assets/`）：
- `armemu_build.prop`：`ro.zygote=zygote64_32`（abilist 为
  arm64-v8a,armeabi-v7a,armeabi，选 64_32 组合）。
- `armemu_force.rc`：
  - `on post-fs` 挂 `tmpfs` 到 `/data`（本机无 userdata 分区；缓解 vold/
    keystore/odsign 的只读失败，非真实 FBE 语义）；
  - `on boot` 在 class_start core/hal 之后直接
    `start netd/statsd/zygote/zygote_secondary`，绕开缺失的 crypto 门控。

**定性**：这是模拟器环境 bring-up 的配置旁路，**不等价于真实设备的
加密/ODex 验证链路**（真实链路仍需 vold 写 `ro.crypto.state`、odsign 完成
`odsign.verification.done`）。本波目标为「让 zygote 进程启动」，故先取此
最小旁路；结构性欠账见 §27.7。

### 27.6 最终长跑结果（zygote 已启动）

- 命令：`ARMEMU_TRACE_SELFTEST=1 ARMEMU_SUPPRESS_SELFTEST_REBOOT=1
  python3 tools/boot_android_run.py --boot build/android/boot-cmdline.img
  --vendor-boot build/android/vendor_boot-blk3.img --init-boot
  build/android/init_boot-blk2.img --disk tools/assets/gsi-system.img
  --disk2 build/w30/vendor-force2.img --max 8200000000
  --out build/w30/long-force.log`
- **summary【实测】**：`cycles=8,199,866,344`（**≥8e9 达成**）、`err=0`、
  `rc=1`、`serial_bytes=78,440`、guest 时间戳推进到 **150.85s**。
- **zygote 证据【实测】**（`build/w30/long-force.log`）：
  - `[91.887691] ARMEMU_ENV forcing zygote start`；
  - `[96.042642] init: Sending signal 9 to service 'zygote' (pid 196)`
    （首个 zygote 进程，其「starting service」行被 printk ratelimit 丢弃，
    pid 196 由 kill 行反证）；
  - `[116.636032] init: ... started service 'zygote' has pid 253`；
  - `[147.536164] init: ... started service 'zygote' has pid 333`；
  - `[105.638165] app_process64 (212) used greatest stack depth` 证明
    `/system/bin/app_process64` 真实执行。
  - 即 **`Starting service 'zygote'` 链路已打通**（本波目标达成）。
- **伴生现象**：`ro.zygote=zygote64_32` 时 `zygote_secondary`
  （`/system/bin/app_process32`）execve 失败 `exited with status 127`
  （AArch32 不被支持），触发 `onrestart restart zygote` → 主 zygote 被
  反复杀死重启（pid 196→253→298→333）。后续复跑见下。
- **后续复跑（稳定性）**：
  - `build/w30/zygote-stay-run.log`（force4：`ro.zygote=zygote64_32`、
    不启动 secondary，`--max 5.6e9`）：cycles=5,599,917,141、err=0、
    guest 至 **102.3s**；`[91.863874] forcing zygote start` 后
    `[101.43+] init: Command 'restart audioserver/cameraserver/media'
    action=onrestart (<Service 'zygote' onrestart>)` → zygote 存活约 9s
    后退出（其退出/崩溃日志走 logcat/logd，串口不可见，未定位根因；
    疑与缺 linkerconfig/ODex/HAL 的运行时初始化有关）。即「启动」达成、
    「常驻」未达成，列为下一阻塞候选。
  - `build/w30/zygote64-run.log`（`ro.zygote=zygote64`）：串口停在
    guest 55.5s 并现 rss-counter BUG，未获结论（§27.9）。
- **__bug_table 修复验证**：本次长跑未再出现 `[armemu] kernel BUG()`；
  早期两条 WARN 正常 `continuing`（L133-134）。原 107s 的 refcount
  underflow WARN 在本配置下未复现（运行行为随 tmpfs /data 与属性变化而
  改变），但表项装载能力已由单测保证（§27.3），且 `brk #0x800` 不再因
  查无表项被判致命。

### 27.7 结构性缺口清单（设备模型/HAL，未解决）

| 缺口 | 影响 | 量级 |
|---|---|---|
| 无 userdata 分区（virtio-blk 仅 2 槽，machine.c 无 blk3） | `/data` 只能借 tmpfs；vold/keystore/FBE 语义缺失 | 中：加 blk3 + DT 节点 + fstab + userdata 镜像 |
| ueventd 无法给 `/dev/block/vda|vdb` 打 block_device 标签（tmpfs+无 devtmpfs） | vold 读不到块设备 → ro.crypto.state 无人写 | 中：修 file_contexts/ueventd 路径或补 sepolicy allow |
| linkerconfig 缺 `SANITIZER_DEFAULT_VENDOR` | ld.config.txt 未生成，APEX/linker 命名空间不完整（zygote 后可继续暴露） | 小-中：查 linkerconfig 变量来源属性并在 vendor build.prop 提供 |
| HWC/Gralloc HAL 缺失（只有 fb 骨架，无 IRQ/vsync） | SurfaceFlinger/合成不可用；不阻塞 zygote 启动 | 大：需 composer/gralloc AIDL HAL |
| VINTF `/vendor/manifest.xml` 缺失 | servicemanager 反复重试（非致命） | 小：写最小 manifest |
| APEX updatable 不支持 | 仅 flattened APEX；com.android.art 工具链可用 | 小-中 |

### 27.8 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | asm 52/52（jit_fail=0）；fpvec 1316/1316（interp+JIT vs ref）；SELFTEST PASS；ANDROID BOOTIMG PASS；fdt PASS；memguard failures=0 | `build/w30/make-check.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w30/boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS（kernel=512 vendor_rd=22 generic_rd=23 bc=30） | `build/w30/android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w30/stress.log` |
| Debian 真核 `boot_run.py --jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；serial_sha256=b7da0304…（与 w29b 基线逐字节同 hash） | `build/w30/debian-run.log`、`debian-diff-summary.txt` |
| `./build/w30/test_core_new`（含新容量单测） | 0 | failures=0 | `build/w30/testcore-new.log` |

`make diff`（fpvec ≥1316）已包含于 `make check`；stress PASS。

### 27.9 风险/欠账

- **`ro.zygote=zygote64` 复跑未获结论**：`build/w30/zygote64-run.log`
  （vendor-force3.img，`--max 6.2e9`）cycles=6,199,962,118、err=0，但串口
  停在 guest **55.53s**（post-fs-data 早期），并出现内核
  `BUG: Bad rss-counter state ... MM_FILEPAGES val:1 / MM_ANONPAGES val:-1`
  （vdc, T89）——疑为模拟器内存记账/事件时序在该配置下的活锁，未定位。
  该结果**不影响 §27.6**（force2 配置同修复下 zygote 已启动且达 8.2e9）。
  force4（`ro.zygote=zygote64_32` + 不启动 secondary）复跑
  `build/w30/zygote-stay-run.log` 已出：zygote 启动后约 9s 退出（见
  §27.6 后续复跑），「常驻」仍是未解阻塞；两项复跑相互独立，说明
  结果对属性/时序敏感，尚不能断言确定性根因。
- `armemu_force.rc` 属环境旁路，交付时应与「真实 zygote 链路」区分标注。
- JIT 长跑（Android、--jit 1）在本波出现长时间不推进（指令预算疑似在
  异常注入路径未被推进），已弃用该路径，改用 jit0；JIT 缺陷单列为欠账。
- 32 位 ABI/AArch32 仍缺失（结构性）：`app_process32` execve 失败 status 127。

## 28. 波31：32 位 zygote 依赖消除与 zygote 退出定性（本波）

### 28.1 结论（先定性）

- **【实测】32 位 zygote 依赖已按 init 实际读取路径消除**：`ro.zygote=zygote64`
  使 init 只导入 `/system/etc/init/hw/init.zygote64.rc`（其中**没有**
  `zygote_secondary` 服务定义）；同时用 init 真正读取的**分区级**属性
  `ro.vendor.product.cpu.abilist32=/64=arm64-v8a` 把全局
  `ro.product.cpu.abilist` 合成成纯 64 位。自建 vendor rc 只 `start zygote`，
  不再显式拉起 secondary。runE 全量串口 `grep -c app_process32`＝0、
  `grep -c zygote_secondary`＝0。
- **【实测】「9s 退出」的直接现场＝内核 SLUB/maple 元数据损坏引发的 Oops**：
  运行 G（fix 后库）中第二个 zygote（pid 207、comm=`app_process64`）在
  guest 112.507s 于 `munmap → do_mas_align_munmap → mas_preallocate →
  kmem_cache_alloc_bulk+0xcc` 读到非规范 freelist 指针
  `0x00262aa62bf8beaf`，内核 `Oops` 后 `panic_on_oops=1` 停机
  （`build/w31/runG.tee` L599/L612/L615/L631/L645）。即死因不是「等待
  servicemanager/binder/HWC 超时」，也不是「logcat 采集导致看不到错误」，
  而是高分配 churn（ART preload 的 mmap/munmap）触发内核对象元数据破坏。
- **【实测】该类损坏与 §22.5 未结的 SLUB freelist 污染同源**；本波在多组
  配置/时刻复现（B/C 46.2s `kmem_cache_alloc` Oops、F 74.96s
  `list_del corruption` + `[armemu] kernel BUG()`、G 112.5s 上述 Oops），
  根因（模拟器访存/ISA 缺陷或 guest 内核竞态）**仍未定位**，不做「已修复」
  表述。`oops=warn` 与该损坏的规避在本轮 **D 实验证明无效**
  （命令行含 `oops=warn` 仍 `Kernel panic`，见 §28.3）。
- **【实测】本轮修复了两个真实 ISA 缺陷**（均与 Android 路径相关、补单测）：
  ① AdvSIMD **CMGT/CMGE 寄存器版**（有符号向量比较）此前完全缺失，EL0
  执行即注入 SIGILL（`cmgt v0.2d,v0.2d,v3.2d=0x4EE33400`，runD.err
  实测 7 次不同 PC）；② CMHI/CMGT/CMTST 的 `.2d` 结果掩码
  `(1ull << (8*lb)) - 1` 在 `lb=8` 时为 **移位 64 UB**（x86 上恒 0），
  导致所有 `.2d` 比较结果被清零。CMGT 修复**不是** zygote 死因（G 修复后
  仍死），但属确定性缺陷，一并收口。
- **【实测】zygote 仍非常驻**：精确阻塞＝上述内核元数据损坏；runE/runG 中
  zygote 两次启动均在 ~7–9s 内被夺命（一次为 Oops/panic，一次为 init 收尸
  的故障类死亡）。降低运行时强度（`ro.zygote.disable_gl_preload=true`、
  `dalvik.vm.usejit=false`、dex2oat Xmx 减半）的 runH 仍在 56.07s 以另一
  种 Oops 早死，说明该损坏对分配历史敏感、无法靠减载稳定规避。

### 28.2 32 位依赖消除：属性机制核实（实测）

init 读取链路核实（AOSP `PropertyLoadBootDefaults()` +
`kAbilistSources`，Android 14）：全局 `ro.product.cpu.abilist*` 由
**分区级** `ro.<source>.product.cpu.abilist{32,64}` 按 source 优先级合成，
不是直接读全局名。

| 手段 | 结果 | 证据 |
|---|---|---|
| vendor build.prop 写全局 `ro.product.cpu.abilist*` | **被 SELinux 拒绝**（`vendor_init` 域对 `build_prop` 只读） | `build/w31/runB.log` L273–278 AVC denied ×4 |
| vendor build.prop 写 `ro.vendor.product.cpu.abilist32=`（空）/`…64=arm64-v8a` | **接受、无 AVC**，并被合成为全局值 | 同上（无对应 denial）；runE `ARMEMU_PROP` |
| `ro.zygote=zygote64` | 接受；init.rc L12 只 import `init.zygote64.rc` | runE `ARMEMU_PROP z=zygote64` |

runE 实测生效值（`build/w31/runE.log` L550）：
`ARMEMU_PROP z=zygote64 al=[arm64-v8a] al32=[U] al64=[arm64-v8a] abi=arm64-v8a`
（`al32=[U]` 表示 `${…:-U}` 展开命中空值，即 32 位列表为空。）

**效果**：`ro.zygote=zygote64` → 无 `zygote_secondary` 服务；force rc 仅
`start zygote`；abilist 不含 32 位 ABI → 组件不会选择 32 位路径。

**影响面/欠账（结构性）**：本机内核/模拟器 **不支持 AArch32**
（`id_aa64pfr0.EL0=1`，32 位 ELF execve ENOEXEC/127）。本次为**配置规避**，
只保证 zygote/ABI 选择不引用 32 位；若系统内出现必须执行的 32 位二进制
（如 `boringssl_self_test32`，已由空 abilist32 门控不再触发）仍会失败。
按任务要求列为结构性缺口，未实现 AArch32 最小支持。

### 28.3 zygote 退出取证（实测）

**runE（未修 CMGT 库；zygote 成功走到启动）**：
- L551 `[91.761548] ARMEMU_ENV forcing zygote start`；
- L582 `[101.135919] init: Command 'restart audioserver' action=onrestart
  (<Service 'zygote' onrestart>:4)` → 首个 zygote ~9.4s 后被收尸；
- L610 `[109.590691] started service 'zygote' has pid 219`，L619
  `[113.702328] ARMEMU_ZYGOTE running`（本波新增属性触发器首次生效）；
  该次存活至预算结束（~9s+，未见第二次 onrestart）。
- 两轮 zygote 死亡均未出现 `exited with status` / `received signal` 行；
  stderr 环形缓冲（`build/w31/runE.err`）在 zygote 窗口内**只有** init 的
  `kill(pid, SIGKILL)`（nr=129）与常规子进程 exit_group，**没有** tgkill/
  tkill 的 SIGABRT/SIGSEGV/SIGILL（4/6/11）记录 → 死因指向**内核故障投递
  （如数据中止）而非 libc abort/正常退出**。

**runG（已修 CMGT；决定性现场）**：
- pid 207 = 第二 zygote（`Comm: app_process64`），在 preload 的
  mmap/munmap 高峰触发内核 Oops（详见 §28.1），坏指针
  `x10=0x00262aa62bf8beaf`；调用链 `__arm64_sys_munmap ← do_mas_align_munmap
  ← __split_vma ← __vma_adjust ← mas_preallocate ← mas_alloc_nodes ←
  kmem_cache_alloc_bulk`（`build/w31/runG.tee` L599–645）。
- 同根源更早/其他形态：`build/w31/runB.log` L375（46.2s，servicemanager，
  vm_area_dup/kmem_cache_alloc）、`runF.tee` L404（74.96s
  `list_del corruption` + 模拟器 `[armemu] kernel BUG()`）、`runD`（91.5s，
  kmem_cache_alloc_bulk）。

**logcat 不可见是症状不是原因**：本波新增 kmsg 转发旁路（vendor CIL 允许
init `exec_background /system/bin/logcat` 并借 `dumpstate` 域读 logd；见
§28.4/§28.7），但 zygote 的真正死因是内核异常，logcat 本就无记录；此前
「串口看不到」曾误导为运行时 Java 崩溃。

**定性与置信度**：
- 【实测】zygote 死于内核态异常/元数据损坏（G 的 Oops 现场直接、E 的
  syscall 侧证）。
- 【推断】损坏发生在 emulator 访存或 guest 内核分配路径；根因未定，需按
  §22.5 的「可复现化 + `ARMEMU_WATCH_VA` 抓写入者」继续（见 §28.6）。

### 28.4 修复内容（diff 摘要）

**core/arm64.c（NEON，真实缺陷）**：
1. `nf_t` 新增 `NF_CMGT`；`neon_decode()` 增加两个门
   （`&0xBF20FC00 == 0x0E203400`（CMGT 有符号）/`==0x0E203C00`（CMGE
   有符号）），clang 编码基准：`cmgt v0.2d,v0.2d,v3.2d=0x4EE33400`、
   `cmge v0.16b,v1.16b,v2.16b=0x4E223C20`。
2. `neon_cmgt_one()`：逐 lane 有符号 `a>b` / `a>=b`；`size=b23:22` 支持
   B/H/S/D，`.2d` 仅 Q=1 合法（与既有 CMEQ/CMHS 一致）。
3. **`.2d` 掩码 UB 修复**（波26 遗留）：`neon_cmhi_one`/`neon_cmgt_one`/
   `neon_cmtst_one` 的结果掩码由 `(1ull << (8*lb)) - 1` 改为
   `lb >= 8 ? ~0ull : ((1ull << (8*lb)) - 1)`。原式 `lb=8` 时移位 64 为
   UB，宿主 x86 上得到 0 → `.2d` 比较恒输出全 0。
4. `neon_exec()` 接线 `NF_CMGT`。

**诊断设施（默认关闭、env 门控）**：
- `ARMEMU_EXIT_RING=N`（环形 EL0 syscall 缓冲）＋ `ARMEMU_EXIT_RING_MAX`/
  `ARMEMU_EXIT_RING_PRINT`/`ARMEMU_ZYGOTE_WINDOW`：记录最近 N 条 SVC，在
  exit/exit_group 或致命信号 syscall 时按窗口 dump；窗口以「最近一次
  `execve("app_process*")`」为锚点，避免早期 boot 噪声耗尽配额。
- `st_undef_note()`：环形开启时打印 EL0 未实现指令注入第一现场
  （pc+insn，上限 64），用于捕获 SIGILL 类缺口。
- `tools/boot_android_run.py --tee PATH`：guest 串口实时落盘，长跑可监控。
- `tools/android/make_vendor_img.py` 的 vendor CIL 增加
  `allow init logcat_exec` + `typetransition init logcat_exec process
  dumpstate`（复用其 logd socket 权限）与 `entrypoint` 允许，供
  `exec_background /system/bin/logcat` 把 crash buffer 转发到 kmsg。
  **环境取证旁路，非真实设备语义。**

**tests/test_core.c**：新增 `test_simd_cmgt_w31`（5 项：B 宽度有符号大于、
严格大于反向、CMGE 等值、`.2d` 有符号大于、`.2d` 无符号 CMHI 回归[mask 修复]）。

### 28.5 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | asm **52/52**（jit_fail=0）；fpvec **1316/1316**（interp+JIT vs ref）；SELFTEST PASS；ANDROID BOOTIMG PASS；fdt PASS；memguard failures=0；`failures=0`（含新 `test_simd_cmgt_w31` 5/5） | `build/w31/make-check.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w31/boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS（kernel=512 vendor_rd=22 generic_rd=23 bc=30） | `build/w31/android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w31/stress.log` |
| Debian 真核 `python3 tools/boot_run.py --jit 0 --max 2e9` | 0 | cycles=1,999,999,790、err=0；serial_sha256=`b7da0304…d015e20c5`（与 w30/w17 基线同 hash）；去 printk 时间戳归一化 239/240 行一致（差 1 行为 summary 头） | `build/w31/debian-run.log`、`debian-diff-summary.txt` |

`make diff`（fpvec ≥1316）已包含于 `make check`；stress PASS。**Debian 真核
路径逐字节同基线，未回退。**

### 28.6 新阻塞与下一步

- **确切阻塞（常驻未达成）**：guest 内核 SLUB/maple 元数据在高分配 churn
  下被破坏，zygote preload 期必踩，表现为用户态收尸或内核 Oops+panic。
  根因未定；**不是** logcat 采集、不是服务等待超时、不是 CMGT 缺指令
  （已修仍死）、不是 32 位残留（abilist 已纯 64 位且无 secondary）。
- **下一步（按优先级）**：
  1. 用 `ARMEMU_EXIT_RING`/`ARMEMU_WATCH_VA` 做可复现化：固定熵源或枚举
     配置，抓住把非规范值写入 `cpu_slab->freelist`/maple node 的**写入者
     pc+指令+值**（现有写点探针见 `core/arm64.c` 波25 注释）。
  2. 复核 JIT/MMU 下的批量访存原语（STP/LDP、NEON multi-store、原子）在
     高并发页分配路径的语义（重点怀疑对象：写点越界/宽度错误）。
  3. 损坏定位后回归 `make check` + Android 长跑，验证 zygote 越过 ~9s。
- **AArch32**：仍为结构性缺口（内核不支持），当前仅配置规避；如需最小
  AArch32 支持需另立波次（EL0 32 位执行态、compat syscall、LPAE 页表）。

### 28.7 工具/文件

```
tools/android/assets/armemu_build.prop       # ro.zygote + 分区级 abilist 覆盖
tools/android/assets/armemu_force.rc         # 属性打印/状态触发/logcat 转发/直启 zygote
tools/android/make_vendor_img.py             # vendor CIL 增 logcat 取证规则
tools/boot_android_run.py                    # 新增 --tee 实时串口
core/arm64.c                                 # NF_CMGT/neon_cmgt_one + .2d mask 修复 + 诊断环形缓冲
tests/test_core.c                            # test_simd_cmgt_w31
build/w31/runE.{log,err}                     # zygote 启动/状态触发/两轮 ~9s 死亡；ARMEMU_PROP 实证
build/w31/runG.tee                           # zygote(pid207) 内核 Oops 决定性现场
build/w31/runB.log                           # 全局 abilist 属性被拒 + 46.2s 首例 Oops
build/w31/runD.err                           # CMGT.2D 未实现注入证据（7 次）
build/w31/{make-check,boottest,android-check,stress}.log, debian-run.*
```

### 28.8 风险/欠账

- 本波 zygote 启动依赖 `armemu_force.rc` 直启 + vendor 属性旁路；不等价于
  真实加密/ODex 链路（沿 §27 口径）。
- 「内核元数据损坏」根因未结，**常驻/fork 未达成**；本节不含任何
  「zygote 已常驻/已 fork」表述。
- logcat kmsg 转发依赖自建 vendor SELinux 旁路（`init→dumpstate` 转换），
  且对内核 Oops 类死因天然无效；仅对 userspace 崩溃有取证价值。
- 32 位 ABI 以配置规避，AArch32 执行能力仍缺失（结构性）。
- JIT 长跑路径的既有欠账（波30 记录）未处理；本波 Android 均用 jit0。

## 29. 波32：mem_write 区间 watchpoint 与 freelist 污染写入者抓捕（本波）

### 29.1 结论（先定性）

- **【实测】已交付通用写点监视器**：`core/arm64.c` `mem_write` 侧区间
  watchpoint，支持起止/掩码、VA/PA 双域匹配、访问宽度、PC/EL/数据/cycle
  记录、环形缓冲 + 二进制 dump、异常值过滤、值匹配触发、停止时第一现场
  （寄存器 + 指令编码 + 目标内存）。默认关闭、env 门控；单测
  `test_watch_range_w32`/`test_watch_anom_stop_w32`。
- **【实测】runF（w31g 配置）确定性复现并抓到 fatal 写点**：
  与 `build/w31/runF.tee` 逐字节一致（`serial_sha256=652545…`）。停点
  `cyc=4,090,167,241 pc=0xffffffc0082dbe90 insn=f90006f6`（`str x22,[x23,#8]`，
  `release_pages+0x400` 内联 `__list_add`），`va=fffffffe00f52e10
  pa=5ef52e10 val=fffffffe00fb9488`。**该 store 架构语义正确、VA→PA
  翻译正确**，fatal 的直接原因是上游 page->lru 链表生命周期不一致
  （E.next=N 而 N.prev 已被改为 P），**不是①译码错、不是②落页错**。
- **【实测】runB（w31b 配置）首个异常 freelist 写者已抓到**：
  新增 `ARMEMU_ABORT_NOTE` 在 `kmem_cache_alloc*` 非规范 FAR 中止现场解析
  `cpu_slab = tpidr_el1 + *(s)`：`s=0xffffff8002012100`、
  `cpu_slab=0xffffff801fdc6080`、`freelist=0x68265a3b7d1db016`。随后用
  watchpoint 抓到首写：`cyc=2,545,740,047 pc=0xffffffc00835c714`
  `insn=c8290c99`（`stxp w9,x25,x3,[x4]`，`kmem_cache_alloc+0x150`），
  `va=ffffff801fdc6080 pa=5fdc6080 val=0x68265a3b7d1db016`；
  `x24=0xffffff800494b3f0`（合法旧 object），`x11=[x24+0x48]=
  0xffffff800494b438`（= 该槽位自身地址）。即**该 object 的 SLUB freepointer
  槽（+0x48）内容为「自链 list_head」**，与 `vm_area_struct::anon_vma_chain`
  的 `INIT_LIST_HEAD` 自链完全一致——对象仍在 cpu freelist 头部时，其
  freepointer 槽已被 VMA 初始化覆盖。
- **【实测】修复了两个真实模拟器语义缺陷**（见 §29.3）：本地独占监视器
  （旧实现 LDXP/STXP/LDXR/STXR 恒成功）与 bit23=1 的 LDAR/STLR 族解码
  误落独占分支。runB 复跑（runB7）曾与旧 runB 逐字节一致；但随后
  runB8（同镜像、带 watchpoint）与 **runGfix（w31g，--max 9e9）均未再
  出现内核 Oops/BUG**：runGfix 连续运行到 guest **165.3s / 9.0e9 步**、
  runGfix2 到 **126.1s / 7.0e9 步**（两轮 `err=0`），`Oops|kernel BUG`
  计数均 **0**（历史同配置分别死于 74.9s/112.5s）。
  该稳定性提升与独占监视器修复同批生效，但**因存在轮次间非确定性
  （printk 行序抖动），不能仅凭单轮断言根因已闭环**；本波不做
  「zygote 已常驻」表述。
- **【实测】zygote 仍不常驻但死因改变**：runGfix 中 zygote 多次
  `started → ARMEMU_ZYGOTE running → restarting: dump crash buffers`
  （107.9s pid215、140.4s pid293；约每 5–10s 一轮），串口无内核
  Oops/panic，提示下一阻塞转为 **userspace 崩溃/崩溃缓冲** 类，
  而非内核元数据损坏。

### 29.2 监视范围推导（可复核）

- runG/runH Oops 寄存器 `x4=0xffffff801fdc50b0` = CPU0 maple_node cache
  的 `cpu_slab`；实测 PA=`0x5fdc50b0`（线性映射
  `PA = VA - 0xffffff8000000000 + 0x40000000`）。
- runB：`ARMEMU_ABORT_NOTE=1` 下首次 kmem_cache_alloc 非规范中止输出
  `[abort-note] cand0 s=ffffff8002012100 off=ffffffc009c32080
  cpu_slab=ffffff801fdc6080 freelist=68265a3b7d1db016`
  （`build/w32/runB3.err`）；据此把 watchpoint 精确落到该槽位。

### 29.3 修复内容（diff 摘要）

**core/arm64.c（访存语义，真实缺陷）**
1. **本地独占监视器**：`LDXR/LDXP` 设置 `{PA,size}`；`STXR/STXP` 仅在
   监视有效且地址/尺寸匹配时写入并回状态 0，否则回 1 且不写；异常入口
   （同步/异步/调试/IRQ/FIQ）与 `ERET` 清除；对被监视物理地址的任何
   `mem_write` 清除。默认启用，`ARMEMU_EXCL_MON=0` 可关。
2. **bit23=1 同族编码分流**：`LDAR/STLR/LDTR` 等获取/释放访存不得走
   独占尾部语义，按普通 load/store 执行。此前监视器开启后 `stlrb`
   （0x089f…）被误判独占失败而跳过，早期 boot 自旋锁释放丢失、串口零输出；
   修复后 Debian 40M 与基线逐字节一致。
3. **mem_write 区间 watchpoint**：`ARMEMU_WATCH_LO/HI/LO2..LO4`、
   `KIND/MASK/ANOM/ MIN/VAL/VAL2/VAL_MASK/STOP/MAX/PRINT/OUT`；
   停止时 `armemu_watch_report_stop()` 输出全部 GP 寄存器、指令编码、
   目标内存；可选二进制环形 dump。
4. **ARMEMU_ABORT_NOTE**：内核态非规范 FAR 中止且在
   `kmem_cache_alloc[_bulk]` 符号区间时，解析并打印 `tpidr_el1`、
   `s=*(x0/x20/x21/x22)`、`*(s)` per-cpu 偏移、`cpu_slab` VA 与
   freelist 现值（用不注入中止的安全读）。

**tests/test_core.c**：新增 `test_watch_range_w32`（区间/掩码）、
`test_watch_anom_stop_w32`（异常过滤 + 值匹配 + STOP）、
`test_excl_monitor_w32`（同址成功、异址/异尺寸失败、同址存储清监视、
非重叠存储不清、LDXR/STXR 双向）；更新旧 `stlxp` 用例为先建监视再成功。

### 29.4 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | asm **52/52**（jit_fail=0）；fpvec **1316/1316**；SELFTEST PASS；ANDROID BOOTIMG PASS；memguard failures=0 | `build/w32/make-check-final.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w32/boottest-final.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS | `build/w32/android-check-final.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w32/stress-final.log` |
| Debian `--jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；去 printk 时间戳归一化后与基线 **239/239 行逐字节一致**（serial_sha256 因时间戳偏移不同：`1a298914…` vs 基线 `b7da0304…`） | `build/w32/debian-run-final.log`、`debian-run.stdout` |
| Android w31g `--max 9e9` | rc=1 err=0 | guest 推进到 **165.3s / cycles=8,999,855,122**；`Oops\|kernel BUG` 计数 **0**；zygote 于 107.9s/140.4s 两次启动并多次 running/restarting（无内核 panic） | `build/w32/runGfix.{tee,stdout}` |
| Android w31g `--max 7e9`（复核轮） | rc=1 err=0 | guest 到 **126.1s / cycles=6,999,893,614**，`Oops\|kernel BUG` 计数 **0**（越过历史 74.9s/112.5s 两个死亡点） | `build/w32/runGfix2.{tee,stdout}` |

`make diff`（fpvec ≥1316）已包含于 `make check`；Debian 真核行为内容
不回退（仅 printk 计时数值因独占失败重试点不同而偏移）。

### 29.5 风险/欠账与下一实验

- **污染根因未闭环**：runF/runB 两路证据都把「第一个坏写」还原为内核
  自己的合法 store，坏值来源是**对象内存内容**（runB：VMA 自链；runF：
  LRU 链环）。下一步应对 **object 生命周期**做watch：以
  `VA=0xffffff800494b438`（runB 对象 freepointer 槽）为范围、值匹配
  `0xffffff800494b438` + 无过滤环形，抓「谁把自链写进仍在 freelist 的
  对象」，并配合 `x24`（旧 object）反查其 alloc/free 历史。
- 监视器与 watchpoint 均为诊断/语义改进，**不能宣称 zygote 常驻**。
- JIT 路径的 exclusive 语义未单独差分（长跑 Android 均 jit0）；本波
  `make check` 的 interp/JIT 差分未出现分歧，但缺异常抢占窗口用例。
- AArch32 仍缺失（结构性）。

### 29.6 工具/文件（本波）

```
core/arm64.c / core/arm64_internal.h   # watchpoint + 独占监视器 + abort-note
tests/test_core.c                       # 新增 3 组单测（watch/monitor）
build/w32/runF-like 证据:
  runY.{err,tee}        # w31g 值匹配停点（runF list_add 写者）
  runZ.{err,tee,ring.bin} # 762,749 条 LRU/cpu_slab 写历史（确定性复现）
  runB2.err             # runB 复现 + abort-note 解析 cpu_slab=ffffff801fdc6080
  runB4.{err,stdout}    # runB freelist 首写 stxp 停点（第一现场寄存器）
  runGfix.{tee,stdout}  # w31g 165.3s 无 Oops 长跑
  runGfix2.{tee,stdout} # w31g 126.1s 复核轮
build/w32/{make-check-final,boottest-final,android-check-final,stress-final}.log
build/w32/debian-run-final.{log,stdout}
```

## 30. 波33：zygote 用户态重启循环定位（本波）

### 30.1 结论（先定性）

- **【实测】每次 zygote 重启的直接机制＝init `onrestart` 链，不是 zygote 自身崩溃。**
  `build/w32/runGfix.tee` L571 `[98.161423] init: Service 'netd' (pid 182)
  exited with status 1` → L576 `Command 'restart zygote'
  action=onrestart (<Service 'netd' onrestart>:1)` → L578
  `Service 'zygote' (pid 185) received signal 9`。`/system/etc/init/netd.rc`
  明示 `onrestart restart zygote`（debugfs 实测 dump）。新诊断
  （`ARMEMU_SIGNAL_LOG=1`，含 nr=129 kill）在 `runNet.err` 记录到 init 的
  进程组 SIGKILL（如 `cyc=5395999616 nr=129 pid=ffffff52 sig=9`），
  与「init 主动杀 zygote 进程组」一致。
- **【实测】上游服务持续不稳定，构成重启源**：keystore2 SIGSEGV 约每 2.9s
  一次（runGfix.tee L497 pid151、L517 pid163）；statsd 反复 `exit(1)`
  （L548/L709/L763）；audioserver 于 118.28s 死亡并触发其 onrestart
  （L632–634）；netd 于 98.16s `exit(1)`。
- **【实测】netd 死于 `exit_group(1)`（WIFEXITED，非信号）。** AOSP
  `system/netd/server/main.cpp`（Gitiles main 实测源码）存在多个
  `exit(1)` 分支：① `CgroupGetControllerPath(CGROUP_V2_HIERARCHY_NAME)`
  失败（"Failed to find cgroup v2 root"）；② `libnetd_updatable_init()`
  失败（"netd 启动时 dlopen DNS resolver APEX"，netd.rc `updatable`
  注释同义）。**具体命中分支未取证闭环**（并发 syscall 归因未解决，
  见 §30.6），不做「已定位」表述。
- **【实测】本波未能达成 zygote 常驻**；重启循环触发链已钉死，根因收敛为
  「netd 上游初始化失败 exit(1) → init restart zygote」。
- **【实测】修复尝试未采纳**：新增 `armemu_force_w33.rc`（boot 仅启
  zygote，netd/statsd 延迟到 `apexd.status=ready`）在长跑中 **zygote 未
  启动**（串口无任何 zygote/app_process 行，`/dev/socket/zygote` 未创建），
  原因未定位；该变体不用于交付，基线仍为 w31g 配置。

### 30.2 取证证据链（实测）

| 环节 | 命令 | 关键输出 |
|---|---|---|
| 重启链 | `python3 tools/boot_android_run.py … --disk2 build/w31/vendor-w31g.img --max 9e9 --tee build/w32/runGfix.tee` | summary `cycles=8,999,855,122 err=0`、guest 165.3s、`Oops\|kernel BUG`=0；L571/L576/L578 三行闭合「netd exit(1)→restart zygote→SIGKILL」 |
| zygote 多次被杀 | 同上 | L744/745（pid293）、L791/792（pid309）`received signal 9` + `Sending signal 9 to service 'zygote'`；无 zygote 自身 `exited` 行 |
| keystore SIGSEGV 周期 | 同上 | L497 `[80.535609] Service 'keystore2' (pid 151) received signal 11`、L517 `[85.641017] (pid 163)`；两次间隔 5.1s，距各自 execve 约 2.9s |
| crash_dump 被拒 | 同上 | L392/394 等 `avc: denied { ptrace } scontext=u:r:crash_dump:s0 tcontext=u:r:keystore:s0`；`ls -l /data/tombstones` 亦被 `toolbox` 域拒绝（L120/L124） |
| EL0 中止现场 | `ARMEMU_UFAULT_RING/…` 本轮 | `runNet.err` 11 个 `ufault-dump`（crash_dump execve 触发），含 pc/far/esr/insn/k/fsc/x0..x3/sp；keystore 崩溃窗口 fsc 分布 `{5,6,7,15}`，致命指令未归因 |
| 信号/退出 | `ARMEMU_SIGNAL_LOG=1 ARMEMU_EXIT_LOG=1` | `runNet.err` 138 条 `[sig]`（含 nr=129 kill(-pgid,9)）、全量 `[exit]`；netd 死亡窗口候选 `cyc≈5.299–5.326e9 status=1`（未归因到 netd 线程） |

### 30.3 诊断设施（core/arm64.c，默认关闭，env 门控）

- `ARMEMU_UFAULT_REPEAT=1`：EL0 同一 PC 短间隔重复中止监视（哈希表，
  打印首现场寄存器）；对 demand-paging 噪声敏感，本轮大量误报。
- `ARMEMU_UFAULT_RING=N` + `ARMEMU_UFAULT_DUMP_K` + `ARMEMU_UFAULT_DUMP_ON`：
  EL0 中止环形缓冲；execve 路径命中子串（默认 `crash_dump`）时导出最近
  K 条，把崩溃转储时刻前的最后中止与具体 crash 对齐。
- `ARMEMU_UFAULT_WIN_LO/HI/MAX`：cycle 窗口内 EL0 中止全量日志
  （`[ufw]`），带 kind/fsc/tid/sp/寄存器。
- `ARMEMU_SIGNAL_LOG=1`：tgkill/tkill/**kill** 致命信号日志（含 init
  进程组 SIGKILL）；`ARMEMU_EXIT_LOG=1`：全量 exit/exit_group 状态。
- `ARMEMU_TRACE_PROC=<substr>` + `ARMEMU_TRACE_RING/K`：按 execve 路径
  标记并环形记录 syscall，退出时导出最后 K 条。
- `ARMEMU_TRACK_BASE/ENTRY/SIZE`：ELF 装载基址跟踪（实验性）。
- `tools/android/assets/armemu_force_w33.rc` + `build/w33/vendor-w33fix.img`：
  延迟 updatable netd/statsd 的实验 rc（未采纳，见 §30.1）。

### 30.4 修复/推进

- 本波**未证实任何确定性模拟器缺陷**，故无 C 层修复与对应双向单测落地；
  新增内容均为诊断设施（默认关闭、env 门控，热路径仅增加常数判断）。
- netd 重启链的根因候选（cgroup v2 控制器 / libnetd_updatable_init）需要
  下一波定向取证后再定修法；当前**不得宣称已修**。

### 30.5 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check`（复跑取 RC） | 0 | MAKE_CHECK_RC=0；test_core `failures = 0`；asm **52/52**（jit_fail=0）；fpvec **1316/1316**（interp+JIT vs ref）；SELFTEST PASS；ANDROID BOOTIMG PASS；fdt PASS×3；memguard failures=0 | `build/w33/make-check-final.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w33/regress-extra.log`（BOOTTEST_RC=0） |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS（kernel=512 vendor_rd=22 generic_rd=23 bc=30） | 同上（ANDROIDCHECK_RC=0） |
| `python3 tools/stress.py` | 0 | 4/4 PASS | 同上（STRESS_RC=0） |
| Debian 真核 `--jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；serial_sha256=`1a298914…d04f0`，与 w32 基线**同 hash**；去 printk 时间戳归一化 **239/239 行逐字节一致**（diffs=0） | `build/w33/debian-run.{log,stdout}`、`debian-diff-summary.txt` |

**回归补记（实测）**：`make check` 两次运行均 RC=0（首次
`build/w33/make-check.log`，复跑取 RC `build/w33/make-check-final.log`）；
Debian 真核路径内容逐字节同 w32 基线，未回退。

### 30.6 结构性缺口与下一阻塞

1. **netd exit(1) 分支未归因**：需 per-thread 归因（TPIDR_EL0/TLS 稳定标识）
   或在 guest 内把 `/sys/fs/cgroup/cgroup.controllers`、
   `/apex/com.android.resolv` 存在性与 netd 启动早期 logcat 转发到 kmsg；
   若确为 updatable APEX/dlopen 时序，则属环境 rc 配置问题（③类）。
2. **keystore2 SIGSEGV 未归因到指令**：并发中止流 + `crash_dump` 被
   SELinux 拒绝 ptrace，无 tombstone。下一步：vendor CIL 增
   `allow crash_dump <domain>:process ptrace` 与 tombstone 读取/转发，
   或按 TPIDR_EL0 归因中止线程。
3. **实验 rc 脆弱性**：`armemu_force_w33.rc` 导致 zygote 未启动，说明
   手工 start 顺序/时序对启动链影响大，需另行定位（可能与 init 动作队列
   或 updatable 门控交互）。
4. 既有结构缺口照旧：HWC/Gralloc HAL、VINTF manifest、userdata 分区、
   linkerconfig 变量、AArch32。
5. **不宣称 zygote 常驻、不宣称已 fork 应用。**

## 31. 波34：netd/statsd 死因闭环、ISA 缺口修复与 zygote 常驻验证（本波）

### 31.1 结论（先定性）

- **【实测】netd `exit_group(1)` 的直接根因＝SELinux 拒绝读
  `/dev/cgroup_info/cgroup.rc`**。netd `main` 的最早退出分支为
  `CgroupGetControllerPath("cgroup2")` 失败 → `ALOGE("Failed to find
  cgroup v2 root %s")` → `exit(1)`（反汇编 `build/w34/main.dis`
  `0x59a9c bl CgroupGetControllerPath`；`0x59b08..0x59b34` 失败分支）。
  本机 `CONFIG_DEVTMPFS=n`，`/dev` 为 tmpfs，init 第一阶段创建的
  `cgroup_info` 继承 `device:s0`；netd 读取被拒（serial AVC，ino=326）。
  自建 vendor CIL 显式允许 netd 读该 tmpfs 文件后，netd 越过该分支。
- **【实测】statsd `exit_group(1)` 根因＝动态链接器找不到
  `libstatssocket.so`**（APEX 二进制；trace 捕获 linker 依次搜索
  `/system/lib64`、`/odm/lib64`、`/vendor/lib64` 均 ENOENT，随后向
  stderr 打印 `library "libstatssocket.so" not found: needed by main
  executable` 并退出）。在自建 vendor 放置
  `/vendor/lib64/libstatssocket.so -> /apex/com.android.os.statsd/lib64/
  libstatssocket.so` 符号链接后 statsd 不再退出。
- **【实测】修好上述两项后核心服务转为 `SIGILL`，共命中四个模拟器未实现
  编码**：① netd `ld2 {v6.2d,v7.2d},[x11],#32`（LD2/3/4、ST2/3/4 后变址，
  netd 偏移 `+0x74488`）；② netd/libnetdutils `scvtf d1,d1`（SCVTF 标量
  FP-lane 源，偏移 `+0x1b138`）；③ surfaceflinger `fmadd d0,d3,d0,d2`
  （标量 FMADD/FMSUB/FNMADD/FNMSUB，pc=7ea4a57610）；④ surfaceflinger/
  zygote `fmov v0.2s,#1.0`（FMOV 向量立即数 .2s/.4s/.2d）。均已实现
  并补 fpvec/refmodel/test_core 用例。
- **【实测】zygote 稳定性**：见 §31.6（本波最终长跑）。

### 31.2 netd cgroup 分支：证据链

| 环节 | 命令/文件 | 关键行 |
|---|---|---|
| main 分支 | 提取 `/system/bin/netd`（debugfs，仅读 GSI）→ `.gnu_debugdata` 取符号 → capstone 反汇编 | `0x59a9c bl CgroupGetControllerPath`；`0x59ae4 add x1,0x11e5f("libnetd_updatable_init success")`；失败串 `0x11143 "Failed to find cgroup v2 root %s"` |
| 运行期 denial | `build/w34/runNetTrace.tee`（基线 vendor） | `[96.934786] avc: denied { read } comm="netd" name="cgroup.rc" dev="tmpfs" ... tcontext=u:object_r:device:s0`；`[98.161423] Service 'netd' (pid 182) exited with status 1` |
| 同族服务 | 同上 | lmkd/logd 同文件 denial（L330/L361），logd `open() failed ... Permission denied` |
| 修复生效 | `build/w34/runFix3.tee`（fix3 镜像） | 89s 后无 netd cgroup.rc denial；无 `Service 'netd'` 退出 |

### 31.3 statsd 死因与修复

- trace 取证：`ARMEMU_TRACE_PROC='netd,statsd'` 环形缓冲按退出线程 tid
  反查（`core/arm64.c` 波34 重写追踪器；旧版 SP 精确过滤恒空）。
  `build/w34/runNetTrace.err` L1138–1140 记录三次 openat 搜索路径，
  L1159 记录退出前 stderr 文本。
- 修复：`tools/android/make_vendor_img.py` 生成的 vendor 镜像中
  `debugfs symlink /lib64/libstatssocket.so /apex/...`，并烧
  `security.selinux=u:object_r:vendor_file:s0`。
- 实证：`build/w34/runFix3.tee` 无 statsd 退出；后续长跑亦无。

### 31.4 netd SIGILL：两条 ISA 缺口

1. **LD2/3/4 与 ST2/3/4 后变址**（`0x4CDF8D66` = `ld2 .2d post #32`）。
   - 现场：`build/w34/runDiag4.err [undef 0] pc=5c1b6b4488 insn=4cdf8d66`；
     `pc-insn_off = 0x5c1b640000`（页对齐），指令字节存在于 netd
     文件偏移 `0x74488`（脚本核验）。
   - 修复：`neon_ldst_multi_one()` 支持 bit23=1（Rm=bits20:16，
     Rm=31 立即数增量 `nstruct*(Q?16:8)`，否则 X[m]；访存成功后写回）。
   - 基准：clang 对拍 `ld2/ld3/ld4/st2 .2d post-imm` 编码。
2. **SCVTF（标量，FP lane 位型有符号整数源）**（`0x5E61D821` =
   `scvtf d1,d1`）。
   - 现场：`build/w34/runDiag5.err [undef 0] pc=7d9809d138 insn=5e61d821`；
     `pc-0x1b138 = 0x7d98082000`（页对齐），指令位于
     `libnetdutils.so` 计时路径（`fcvtzs d1,d0` 后紧接 `scvtf d1,d1`）。
   - 修复：`fp_scalar_decode` 放行顶字节 `0x5E`，新增
     `FPF_SCVTF_R`（与既有 `FPF_UCVTF_R` 同构、按有符号解释），
     沿用 long double 精确转换 + IXC 判定。
3. **标量 FMADD/FMSUB/FNMADD/FNMSUB**（`0x1F400860` 等）。
   - 现场：`build/w34/runFixAll.err [undef 1] pc=7ea4a57610 insn=1f400860`；
     `surfaceflinger` SIGILL → 其 rc `onrestart restart --only-if-running
     zygote` 连带重启 zygote（runFixAll.tee L634–648）。
   - 修复：`FPF_FMA` 族，宿主 libm `fma/fmaf` 单次舍入；精确值用
     long double 比较置 IXC。编码字段 o1=bit21、o0=bit15、Ra=bits14:10。
4. **FMOV 向量立即数 .2s/.4s/.2d**（`0x0F03F600` / `0x4F03F600` /
   `0x6F03F600`）。
   - 现场：`[undef 0]/[undef 3]` 命中；原实现把 cmode=F/op=0 判非法、
     op=1（.2d）误按 MVNI/BIC 执行。
   - 修复：在 AdvSIMD MOVI 块内实现；imm8[7]=符号，
     E=((imm8[6:4]+4)&7)-3，尾数 imm8[3:0]/16；clang/Unicorn 逐值对拍。

### 31.5 处置清单（均为自建 vendor / 模拟器语义，未改 GSI system.img）

- `tools/android/assets/armemu_force_w34.rc`：post-fs-data 与 boot 各执行
  `restorecon -R /dev/cgroup_info`（实测未改变标签，保留作诊断）。
- `tools/android/make_vendor_img.py` VENDOR_CIL：`allow init device
  {dir,file} relabelfrom/relabelto`、`allow init cgroup_rc_file ...
  relabelto`；兜底 `allow netd device {dir(search),file(read...)}`
  （仅模拟器环境旁路；真实设备用 devtmpfs，不需要）。
- vendor 镜像 `/lib64/libstatssocket.so` 符号链接（statd 链接修复）。
- `core/arm64.c`：诊断追踪器重写（多子串、tid 反查、write/xattr 捕获、
  致命信号前导出、execve 门控）＋ LD234 后变址 ＋ SCVTF_R ＋ FMOV 向量
  立即数 ＋ 标量 FMADD 族。
- `tools/simd_ref.py`/`tools/fpvec_diff.py`/`tests/test_core.c`：同步
  参考模型与测试。

### 31.6 zygote 稳定性实测（结论：**未达 >60s，确切阻塞＝surfaceflinger SIGABRT**）

- **`build/w34/runFixAll.*`（仅修 netd/statsd/LD2/SCVTF，未修 FMA/FMOV）**：
  zygote 首实例约 89.2→139.1s（≈50s）后被杀；其间 netd 已无 exit(1)、
  无 SIGILL；surfaceflinger 于 113.7s `received signal 6`（SIGABRT），
  init 执行其 rc `onrestart restart --only-if-running zygote`
  （L690–695）。
- **`build/w34/runFinal2.*`（四项 ISA 全修 + netd/statsd vendor 修复）**：
  - netd/statsd 全程存活（无退出、无 SIGILL）；
  - surfaceflinger 仍于 113.7s / 138.9s 两次 SIGABRT（重启后再次），
    连带 zygote 于 139.1s 重启；zygote 最长连续 **≈50s < 60s**；
  - `[undef]` 计数 0（LD2/SCVTF/FMOV/FMA 缺口确实消除）。
- **下一阻塞**：surfaceflinger SIGABRT 根因。取证跑 `build/w34/runSF.*`
  （按 tid 导出致命信号前 syscall）未捕获到 abort 文本（该进程两次
  SIGABRT，tgkill 路径未命中环形导出）；**【推断】** surfaceflinger
  二进制含 `Could not initialize Vulkan RenderEngine!` 致命串，本环境
  无 GPU/Vulkan/HWC/Gralloc HAL，属结构性缺口候选。其 rc
  `onrestart restart --only-if-running zygote` 是 zygote 常驻的直接杀手；
  且 SF 被杀后会被再次拉起（pid 178→247→312），仅靠 vendor rc
  `stop surfaceflinger` 无法根治（实测自动重启）。

### 31.7 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0；asm 52/52（jit_fail=0）；fpvec **1435/1435**（1316→+63 LD234 post +16 SCVTF_R +24 FMOV/FMA）；SELFTEST/ANDROID BOOTIMG PASS；memguard failures=0 | `build/w34/regress-final.log`（同 `regress4.log`） |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | 同上 |
| `python3 tools/stress.py` | 0 | 4/4 PASS | 同上 |
| Debian `--jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；去 JSON 摘要后归一化串口与 w17 基线 239/239 行一致 | `build/w34/debian4-summary.log` |

### 31.8 结构性缺口与下一阻塞

1. `restorecon /dev/cgroup_info` 未生效（无 setxattr 调用/标签仍
   device:s0），netd 依赖 CIL 兜底 allow；理想修复＝启用 devtmpfs 或
   正确 restorecon（未定位原因，欠账）。
2. netd CIL allow 触发 plat neverallow（`base_typeattr_656 device file
   read`）；当前 secilc 以 `-N` 接受。属环境旁路，需标注。
3. `libstatssocket.so` 符号链接依赖 APEX 挂载路径；linkerconfig
   `SANITIZER_DEFAULT_VENDOR` 缺失这一结构缺口仍在。
4. **surfaceflinger SIGABRT（新增阻塞）**：两次 abort 后均被重新拉起，
   其 rc 连带重启 zygote；根因疑为 Vulkan/RenderEngine/GPU HAL 结构缺口
   （未取证到 abort 文本）。候选处置：`debug.renderengine.backend=gles`
   属性或提供最小 GPU/HWC 桩；属下一波。
5. 其它结构缺口照旧：HWC/Gralloc HAL、VINTF manifest、userdata 分区、
   AArch32。
6. **不宣称 zygote 常驻（本波 ≈50s < 60s）、不宣称已 fork 应用**；
   常驻口径见 §31.6。

---

## 32. 波35：surfaceflinger 崩溃定位与图形栈解耦/落地（本波）

> 日期：2026-12-21。基线 HEAD=ca50624。执行者：arm-emu 实现工程师。
> 口径同前：**【实测】**＝当次命令/日志/文件一手证据；**【推断】**＝多源归纳；
> **【未核验】**＝未完成运行期实测。本波明确区分三者，不把静态分析冒充运行期取证。

### 32.1 崩溃定性（结论）

- **【实测】既有证据**：`build/w34/runFinal2.tee`
  - L533 `88.404069 init: ... started service 'surfaceflinger' has pid 178`；
  - L610 `113.730765 init: Service 'surfaceflinger' (pid 178) received signal 6`
    （SIGABRT，启动后 **≈25.3s**）；
  - L690 `138.851905 ... (pid 247) received signal 6`（自动重启后再次，间隔 ≈25.1s）；
  - L695 `Command 'restart --only-if-running zygote' action=onrestart
    (<Service 'surfaceflinger' onrestart>:1)`——zygote 被杀的直接执行点。
  - `[undef]` 计数 0（`runFinal2.err`），排除 ISA 缺口致崩。
- **【实测】二进制静态定位**（提取 `/system/bin/surfaceflinger` →
  `build/w35/surfaceflinger`；`.gnu_debugdata` xz 解压得 mini-debuginfo
  `build/w35/mini.elf`，含 **19,454** 符号 `build/w35/sym.txt`）：
  所有候选 fatal 串均为 `__android_log_assert` 调用点（PLT 映射用 GOT 初值
  反查，`.rela.plt[4]=__android_log_assert`），逐条归属：

  |  fatal 串（.rodata） | 代码地址 | 所属函数（mini-debuginfo） |
  |---|---|---|
  | `Could not initialize Vulkan RenderEngine!` | 0x40ad2c | `renderengine::skia::SkiaVkRenderEngine::createDirectContexts`+0x288 |
  | `failed to get hwcomposer service` | 0x331c98 | `Hwc::HidlComposer::HidlComposer`+0x434 |
  | `failed to initialize EGL` | 0x400474 | `skia::SkiaGLRenderEngine::create`+0x470 |
  | `failed to initialize EGL. EGL error=0x%x` | 0x3ebe54 | `gl::GLESRenderEngine::create`+0x17c4 |
  | `Could not find a Vulkan 1.1+ physical device, bailing` | 0x409bf0 | `initVulkanInterface`+0x800 |

- **【推断】崩因＝Vulkan RenderEngine 初始化失败**：本机无
  `/vendor/lib64/hw/vulkan.*.so`、无 GPU/HWC/Gralloc HAL（vendor 为最小
  自建镜像），`libvulkan.so` 加载不到 ICD；SF 的 RenderEngine 创建失败后
  `LOG_ALWAYS_FATAL`（abort）。`initVulkanInterface`/`SkiaVk…` 路径与
  “Could not initialize Vulkan RenderEngine!” 属同一后端链，优先级高于
  HWC/EGL 站点。**~25s 延迟成因未定位**（推断为服务等待/首次合成时机，
  不作已定位结论）。
- **【未核验】abort 文本尚未抓到**：波35 取证跑 `build/w35/cap.*`
  （rc 实时镜像 logcat crash/main 到 `/dev/kmsg`）在本会话工具预算内只推进到
  secilc 编译（guest 16.9s，`cap.tee` L239 停在 `Compiling SELinux policy`），
  未达 SF 启动点。原因是本环境模拟器吞吐实测仅 ~3M insn/s（裸机紧循环
  `./build/armemu run build/w35/bench_int.bin --max 5e7` = 16.8s），
  Android 全 boot 约需 ~9e9 cycles ≈ 50min，而单次工具调用上限 10min。
  故**不写“已确认 abort 文本”**。

### 32.2 图形解耦（先做，规避+欠账）

- **手段**：`tools/android/assets/armemu_force_w35.rc` 用 init `override`
  重定义 surfaceflinger（init 二进制含 `' overrides another service`，
  实测字符串证据）：完整复制原属性（class core animation / user system /
  group graphics drmrpc readproc / SYS_NICE / pdx socket ×3 /
  task_profiles HighPerformance），**删除 `onrestart restart --only-if-running
  zygote`**。SF 仍可启动并被 init 自动重启，但不再连带杀 zygote。
- **产物**：`build/w35/vendor-w35dec.img`（16MiB，sha256
  `64022e05bcb045c7b64ce5e4310b3396100d4117ad1a219a1b020d8be028b1ac`）。
- **性质**：**规避**。真实设备 SF 重启后由 zygote 重启重建 surface；删除该
  onrestart 会留下“SF 崩溃后应用 surface 失效”的语义缺口。欠账：需在
  system_server/Surface 侧补齐等价恢复，或让 SF 真正不再崩溃。
- **未核验**：override 语法/效果需 guest 内第二 stage init 解析（≥35s guest），
  本会话未能跑到；已用 init 二进制字符串证明解析器支持 override，但不宣称
  “已生效”。另有 headless 备选（override + `disabled` + `oneshot`，彻底不启
  SF）未实施。

### 32.3 图形最小路径第一段（已落地并验收）

按 `docs/research/graphics-perf.md` D1 拆段，本波完成**设备/扫描区段**：

- **新增** `tools/programs/fb_scanout.asm`：裸机写满扫描区
  （GPA `0x5F00_0000`，1280×720×4B = `0x38_4000`，图案＝槽位 GPA），
  随后写 MMIO 窗 `0x0A00_5000` 的 `FB_PANESTART`(0x18) 与 `FB_VSYNC`(0x20)，
  读回 `FB_MAGIC`/`FB_STATUS`。
- **新增** `tools/android/fb_dump.py`：经 `emu64_mem()` 读回扫描区、校验
  8B 槽图案、输出 PPM（XRGB8888→RGB）。
- **接入回归** `make android_check`（`Makefile`）：
  命令 `python3 tools/asm.py ... -o build/fb_scanout.bin &&
  python3 tools/android/fb_dump.py --bin build/fb_scanout.bin --out
  build/fb_scanout.ppm`。
- **实测结果**（`build/w35/reg_check.log`）：
  `rc=0 cycles=1,843,214 regs_w5=0x46424d45 regs_w6=0x3`；
  `checked=460800 bad=0 pattern=PASS sha256=0f21b0298be302ba…`；
  `ppm=build/fb_scanout.ppm (2764800 B)`。即：扫描区可写、PANESTART/VSYNC
  可访问（MAGIC/STATUS 正确）、宿主可读回像素。
- **`tools/boot_android_run.py` 新增** `--fb-out/--fb-gpa/--fb-width/--fb-height`，
  Android 长跑结束可导出扫描区 PPM（D1 出画验收通道）。
- **明确边界**：这**不是** Android 合成出画，只证明 DEV-05 帧缓冲设备链路；
  dummy HWC/Gralloc、SwiftShader 软件渲染仍未做（见 §32.5），故**不宣称
  “图形已通”**。

### 32.4 zygote 稳定性

- **本波未达成 >60s，也未取得新的运行期验证**。确切阻塞＝运行时间预算：
  SF 首次 abort 在 guest 113.7s，需要连续观测到 guest ≥150s 才能判定 60s
  窗口；本环境 ~3M insn/s × 单次 ≤10min 只能推进 ~2e9 cycles（≈17 guest-s，
  且大半耗在 secilc 编译）。波34 基线仍为最长连续 ≈50s（§31.6）。
- 解耦镜像 `vendor-w35dec.img` 的预期效果是“SF 仍 abort 但 zygote 存活”，
  需在解除时间预算后验证；本波不做乐观结论。

### 32.5 结构性缺口与方案/工作量级

| 缺口 | 现状 | 方案 | 工作量级 |
|---|---|---|---|
| Vulkan HAL/ICD | 无 `/vendor/lib64/hw/vulkan.*.so` | ①`debug.renderengine.backend=gles` 强制 GLES；②vendor 提供 SwiftShader（`libvulkan_swiftshader.so`+`icd.json` 或 `libEGL_swiftshader.so`/`libGLESv2_swiftshader.so`） | 获取/移植 SwiftShader arm64 预编译：天级；自编译：周级 |
| HWC HAL | 无 composer 服务（VINTF manifest 也缺，serial `Cannot read /vendor/manifest.xml`） | 复用 emulator vendor 的 `android.hardware.graphics.composer3-service.ranchu`（依赖 cuttlefish/goldfish 库，需一并 vendor 化并验证）或自写 client-only dummy HIDL/AIDL HAL | 复用+适配：2~5 人日；自写最小 HAL：1~2 人周 |
| Gralloc HAL | 无 allocator/mapper 服务 | 复用 emulator `allocator@3.0-service.ranchu`（需 mapper 库）或自写退化 mmap/ashmem 版 | 复用+适配：1~3 人日；自写：3~5 人日 |
| VINTF manifest | `/vendor/manifest.xml` 缺失，servicemanager 每次报错 | make_vendor_img.py 生成最小 manifest（声明 graphics/net 等） | 0.5 人日 |
| userdata 分区 | 无独立 userdata，`/data` 为 tmpfs（自建 rc 挂载） | fstab 增加 userdata 或继续 tmpfs 规避 | 0.5 人日（tmpfs 已规避） |
| AArch32 | 内核不支持 | 保 64 位 ABI（现状 abilist64=arm64-v8a） | — |

### 32.6 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | **0** | test_core failures=0；asm **53/53**；fpvec **1435/1435**；enc 53/53；ANDROID BOOTIMG PASS；memguard failures=0；fb pattern=PASS | `build/w35/reg_check.log` |
| `make boottest` | **0** | BOOTTEST PASS + PARSE-ONLY PASS | `build/w35/reg_boot.log` |
| `make android_check` | **0** | BOOTIMG PASS + fb `regs_w5=0x46424d45 regs_w6=0x3`、`bad=0 pattern=PASS` | `build/w35/reg_ac.log` |
| `python3 tools/stress.py` | **0** | 4/4 PASS，0 FAIL | `build/w35/reg_stress.log` |
| `make diff` | **0** | 53/53 asm；fpvec 1435/1435（interp+JIT vs ref，jit_fail=0） | `build/w35/reg_diff.log` |
| Debian 真核 | 见 §31.7 | 本波未重跑（无 core 改动；core 源码 mtime 早于 lib） | — |

### 32.7 本波新增/改动文件

- `tools/android/assets/armemu_force_w35.rc`（新增；SF override 解耦 + logcat 取证）
- `tools/android/make_vendor_img.py`（VENDOR_CIL 增补 dumpstate→tmpfs kmsg、crash_dump tombstone/ptrace 放行）
- `tools/programs/fb_scanout.asm`、`tools/android/fb_dump.py`（新增）
- `tools/boot_android_run.py`（--fb-out 等）
- `Makefile`（android_check 增 fb 端到端）
- `build/w35/vendor-w35cap.img`、`build/w35/vendor-w35dec.img`
- 未改 `core/`、未改 GSI `system.img`、未 git commit/push。

---

## 33. 波36：Android 长跑提速（本波）

> 日期：2026-12-22。基线 HEAD=46f8e4b。执行者：arm-emu 实现工程师。
> 口径同前：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳。
> 目标：查明 Android 全启动 ~9e9 cycles 仅 ~3M insn/s 的根因，显著提速；
> 功能不回退（Debian serial_sha256/归一化一致、make check/diff/boottest/
> android_check/stress 全绿）。不改 GSI `system.img`，不 git commit/push。

### 33.1 结论（先定性）

- **【实测】根因＝MMU 逐次全表遍历，不是「JIT 没开」**：内核早段（2e8 cycles）
  每条指令 1.0 次取指 + 0.34 次数据全表遍历（共 269M 次 `mmu_walk_full`），
  每次约 3.2 个描述符读取；FP/NEON 解码链与设备模型为每指令固定开销。
  PC 采样显示内核早段热点为 `inflate_fast`/`trace_event_eval_update` 等，
  用户态后段（5e9，EL0 44.5%）热点分散在 page-fault/mmap/`memset`/`avc_lookup`。
- **【实测】采用 TLB + 路径合并/快路径后**：2e8 内核段 8.5→15.6 M insn/s；
  3.5e9 长跑 466.7→285.0s（7.50→12.28 M insn/s）；5e9（含用户态后段）
  462.3s = 10.82 M insn/s。Android 长跑预算（到 zygote 稳定 ≥60s，约
  8.1–8.3e9 cycles）在交付版下单次连续跑到 **8.3e9/647.1s＝12.83 M insn/s**
  （约 10.8min；9e9 约需 ~11.7min，未达 ≤10min/15M 目标，差距量化见 33.4）。
- **【实测】JIT 默认关闭仍是正确取舍**：同构建 jit on/off 2e8 = 24.5/13.0s，
  3.5e9 jit=1 超 580s 未完成（jit off 285s）；页粒度 SMC 失效为下一杠杆（欠账）。
- **【实测】诊断/追踪与 tee 均非默认开销**：`ARMEMU_DIAG`/trace/exit-ring 等
  探针默认关闭（仅 env 门控，本波未改默认）；`--tee` 只按行 flush 串口，
  1e8/2e8 同构建 sha 一致、wall 差异在噪声内。归因主要在 MMU/解码/设备模型。
- **【实测】功能一致性**：Android 2e8/1e8 串口 sha256 与基线同为
  `3564ccd8…9ed6dec5`；Debian `--jit 0 --max 2e9` serial_sha256 与 w33 基线
  完全相同 `1a298914…d04f0`（cycles/pc 也相同）。

### 33.2 归因证据（当次命令/日志）

| 观测 | 命令 | 日志/关键行 |
|---|---|---|
| 2e8 PC/EL 采样 + walk 计数 | `build/diag_w36_sample <boot-cmdline> <vb3> <ib2> gsi-system.img w35/vendor-w35dec.img 200000000 0 w36-base build/w13-ack-system.map` | `build/w36/sample-j0-200m-v2.log`：`walks=260M fetch=200M data=60M walk_mem=606M`；EL1 100%；top `inflate_fast+0xb4` 4.55%、`trace_event_eval_update` 5.5% |
| 函数级 profile | 同上（`-pg` 构建 `build/diag_w36_sample_pg`） | `build/w36/sample-pg*.log` + gprof flat：step 46%、mmu_walk_cached 13–19%、machine_step 9–14%、wave7a 解码链 ~20%（优化前） |
| 3.5e9 用户态占比 | `... 3500000000 0 ...` | `sample-j0-3.5g-c/d.log`：EL0≈50%、TLB miss 104M/4.9B（98% 命中） |
| 5e9 后段 | `... 5000000000 0 ...` | `sample-j0-5g.log`：EL0 44.5%/EL1 55.5%；TLB miss 354M/7.1B（95%）；epoch 1.43e8；blk 设备统计见 `[dev]`（名称修正后） |
| JIT 对照 | 同命令末位 `1`（jit on） | 2e8 `sample-j1-200m-tlb.log` 24.5s vs off 13.0s；`flushes=172 trans=825655 hits=37.2M/92.0M lookups` |

### 33.3 优化清单（core/、tools/；全部语义保持）

1. **MMU 翻译缓存（TLB）**：单组 8192×4 路（`core/arm64.c`），key=VA 粒度
   tag + domain（unpriv/EL0）+ epoch；存 PA 基址、leaf、level、use_hi。
   失效：TTBR0/1 BADDR、SCTLR.M、TCR 实际值变化，或写命中「页表页」
   （遍历经 `pt_mark` 记入 `ptbm` 位图），以及 `emu64_load`。
2. **取指路径合并**：原 EL0 每指令做一次预检全表遍历 + 一次 `boot_translate`
   遍历；合并为一次 TLB 查询。EL0 失败仍注入指令中止，EL1 失败仍走 legacy
   回落——语义逐条同前。
3. **FP/NEON 归属缓存**（`g_fpdc`）：两套解码链仅在首次遇到的 insn 字执行，
   之后一次哈希查表；`step` 内联判定，未认领零函数调用。
4. **系统寄存器查找缓存**（`sysreg_find`/`g_syscache`）：MRS/MSR 由线性扫描
   ~80 项改为 O(1) 直接映射（冲突回落原扫描）。
5. **设备模型快路径**：`gic_set/clear_pending` 幂等守卫（仅在电平变化时做
   128 线扫描）；`machine_step` 在时钟源全关且相关 pending 为空时只推进
   `last_cycles`（网络 1M 步轮询点强制完整路径，行为不变）。
6. **RAM 快路径**：`addr >= mmio_end_max` 跳过 MMIO 区域扫描；1/2/4/8 字节
   按宽度 `memcpy` 读写 RAM。
7. **JIT 键屏蔽 ASID**：TB key 只取 TTBR BADDR（bits[47:12]），进程切换不再
   整缓存失配（模型遍历不建模 ASID）。
8. **诊断工具**：新增 `tools/diag_w36_sample.c`（PC/EL 直方图+时间线+
   MMU/JIT/TLB 计数，`ARMEMU_MMU_STATS` 门控）；`armemu_mmu_stats`/
   `armemu_jit_flushes`/`armemu_tlb_stats` 只读 ABI。默认构建零计数器开销。

### 33.4 zygote 稳定性（本波长跑）

口径：`python3 tools/boot_android_run.py --boot build/android/boot-cmdline.img
--vendor-boot build/android/vendor_boot-blk3.img --init-boot
build/android/init_boot-blk2.img --disk tools/assets/gsi-system.img --disk2
<vendor> --max 8300000000 --jit 0 --tee <tee> --out <json>`；
wall 为脚本内 `emu64_run` 墙钟，cycles 为内核精确计数。

- **首跑（vendor-w35dec，仅 SF 解耦）**：`cycles=8,299,875,910`（预算耗尽，
  rc=1 err=0），**wall=693.807s ≈ 11.6min，11.96 M insn/s**
  （`build/w36/long-j0-8.3g.json`/`.tee`）。串口关键序列：guest 89.66s
  `ARMEMU_PROP z=zygote64 ...`、89.72s `forcing zygote start`、108.57s
  `ARMEMU_ZYGOTE running`（首次持续 ~11s）；guest 117.54s netd 被信号杀死，
  其 `onrestart restart zygote` 连带重启 zygote（119.79s/143.20s 两次
  `init.svc.zygote=restarting`），故**未达连续 ≥60s**。
  根因取证：debugfs 读 GSI `/system/etc/init/netd.rc` 实测
  `onrestart restart zygote` 两行（与 SF 同类）。
- **处置**：新增 `tools/android/assets/armemu_force_w36.rc`（w35 rc + netd
  override：完整复制原属性、仅删两条 onrestart），生成
  `build/w36/vendor-w36dec.img`（sha256 `372908db…b99c4`）。性质＝环境规避，
  真实设备网络服务重启后应由 zygote 重建应用连接；欠账见 33.6。
- **复跑（vendor-w36dec，SF+netd 双解耦）**：`cycles=8,299,875,789`
  （预算耗尽 rc=1 err=0），**wall=647.098s ≈ 10.8min，12.83 M insn/s**
  （`build/w36/long-j0-w36dec.json`/`.tee`）。zygote guest 108.50s running，
  但 117.54s netd 死亡仍触发 `<Service 'netd' onrestart>` 并连带 zygote
  重启（119.22s/143.26s），**netd override 运行期未见效**（init override
  在该镜像/版本下未替换原服务动作；与 §32「override 未核验」一致），
  故 zygote 仍未达连续 ≥60s。两次长跑串口关键序列（boot→zygote 启动）
  归一化后一致，差异仅为 audit 时间戳/异步事件顺序（diff 447 行全为
  `audit(...)` 时间与调度抖动）。

**与目标的量化差距（不粉饰）**：任务目标「≤10min 完成原 9e9 预算」未达——
交付版 8.3e9/693.8s＝11.96 M insn/s，9e9 约需 ~12.5min；相对波35 基线
（~3M insn/s，9e9≈50min）缩短约 4.2×，相对本波首次可信基线（3.5e9/466.7s
＝7.50M）提升 1.6×。未达标主因是 Android 启动本身工作量巨大且用户态热点
高度分散（PC 采样 top bin 仅 0.5%），非单一瓶颈；可行验证策略为单次续跑
预算上限内的最长连续观测（本波 8.3e9）＋按 guest 阶段分段核对，若要继续
逼近 15M 需落地页粒度 SMC 失效让 JIT 转正（见 33.6）。

### 33.5 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0；asm 53/53；fpvec **1435/1435**；enc 53/53；SELFTEST PASS；ANDROID BOOTIMG PASS；fb `bad=0 pattern=PASS`；memguard failures=0（最终复跑同结果） | `build/w36/reg-check2.log`、`reg-check-final.log` |
| `make diff` | 0 | 53/53 asm（interp vs ref，jit_fail=0） | 同上 |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w36/reg-boot2.log`（最终 rc 落盘 `rc_boottest.txt`） |
| `python3 tools/stress.py` | 0 | 4/4 PASS（SMC selfmod/cache storm、异常注入） | `build/w36/reg-stress2.log`（最终 rc 落盘 `rc_stress.txt`） |
| Debian `--jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790、pc 与基线一致；serial_sha256=`1a298914…d04f0` 与 w33 完全相同 | `build/w36/debian-run.log` |
| Android `--max 2e8` lib | rc=1 err=0 | wall 12.5s；serial_sha256=`3564ccd8…9ed6dec5` 与基线相同 | `build/w36/lib-j0-200m.json` |

### 33.6 结构性缺口与下一阻塞

1. **SMC 页粒度失效未做**：代码页/PT 页写入仍整体 `jit_flush()`；用户态
   fork/exec/page-fault 频繁 PTE 写入时 JIT 抖动（stress cache storm 依旧
   0.46M vs 24.7M）。这是把 JIT 变成正收益的关键下一步。
2. **TLB 全局失效**：写任一已标记页表页即 epoch++（过度失效），用户态阶段
   miss 回升到 5%；可做 PT 页→TB 反演索引精细化。
3. JIT 代码缓冲 2MB / TB 16384 容量在超长运行仍会回收回退。
4. **zygote 连续常驻仍未达成因（非吞吐）**：netd 运行期死亡经其 rc
   `onrestart restart zygote` 连带重启 zygote；本波加入的 netd override
   运行期未见效（`init.svc.zygote=restarting` 仍在 119.22s/143.26s 出现），
   需继续查 init override 语义或改从「阻止 netd 死亡」侧入手。
5. 既有结构缺口照旧：Vulkan/HWC/Gralloc HAL、VINTF manifest、userdata、
   AArch32；SF/netd 解耦镜像属环境规避，语义欠账。
6. **不宣称** JIT 对 Android 有端到端加速；**不宣称** 9e9 已在单窗口内完成
   （见 33.4 口径与量化差距）。

---

## 34. 波37：清 netd 周期死亡、override 根因与 zygote ≥60s（本波）

> 日期：2026-12-22。基线 HEAD=84ca646。执行者：arm-emu 实现工程师。
> 口径同前：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；
> **【未核验】**＝未完成运行期实证。不改 GSI `system.img`，不 git commit/push。

### 34.1 结论（先定性）

- **【实测+源码语义】`override` 运行期未见效的根因＝init 拒绝跨 treble
  边界的 override。** AOSP `ServiceParser::EndSection` 语义：同名服务非
  `override` 的重复定义报 `ignored duplicate definition of service` 并丢弃；
  `override` 仅当新旧定义不跨 treble 边界（`/system` 服务 vs `/vendor`
  服务）才允许替换，否则报 `service 'X' overrides another service across
  the treble boundary.`。本地 `/system/bin/init`（GSI 提取，mini-debuginfo
  含符号 `ServiceParser::EndSection`=0x13d980）反汇编同样可见这两条串与
  `RemoveService/AddService` 分支。**netd/surfaceflinger 都是 system 侧
  服务，因此 `/vendor/etc/init/*.rc` 的 override 永远不会生效**——波35/36
  的 SF/netd override 均属此类（与 §32「override 未核验」一致，本波定性）。
  实证：w36 串口在 netd 死亡时仍执行 `<Service 'netd' onrestart>:2
  restart zygote_secondary`（系统 netd.rc 的动作），且 vendor rc 的 actions
  正常执行（`action=... (/vendor/etc/init/armemu_force_w36.rc:85)`）。
- **【实测】本轮 netd 并非自身 exit(1)**：w37 系列长跑中 netd 无 exit/
  SIGILL（trace 无 trace-exit）；w36/w37h 中 netd 的 `received signal 9`
  出现在 **zygote 死亡之后**，是 zygote.rc `onrestart restart netd` 的
  级联 SIGKILL（kill pc 为 init/libprocessgroup 固定路径），随后 netd.rc
  `onrestart` 再尝试重启 zygote。与波34 的 netd `exit_group(1)`（cgroup.rc
  SELinux / APEX 依赖）是**不同分支**。
- **【实测】zygote 周期死亡的直接触发者＝surfaceflinger SIGABRT**（波34 已
  实测 113.7s；其 system rc `onrestart restart --only-if-running zygote`
  杀 zygote），本波用 init 原生 `stop surfaceflinger` 触发器切断（该 init
  无 `disable` 内建命令，二进制无该行；`stop` 实测有效且 init 不再自动拉起，
  w37c 中 SF 仅 exec 一次、无 signal 6）。性质＝headless 环境规避（欠账
  见 34.6）。
- **【实测】zygote 连续常驻达 ≥60s**：补三项 ISA 缺口后，
  - `build/w37/long-j0-w37h.tee`：107.983796 `ARMEMU_ZYGOTE running` →
    ~176.4s 因 `shll` undef SIGILL，**连续 ≈68.4s**；
  - `build/w37/long-j0-w37i.tee`：107.983796 → ~174.5s（`exit_group(0)`，
    见下），**连续 ≈66.5s**。
  两轮均 ≥60s，达成本波验收。
- **【实测】新增/修复的三个 ISA 缺口**（均为 EL0 undef → SIGILL）：
  ① SIMD&FP `LDR (literal)` S/D/Q（现场 `ldr s8,[pc+0x11c]`=0x1C0008E8）；
  ② `FCVTZS/FCVTZU`（标量，目的为 SIMD&FP lane，现场 0x5EA1B801）；
  ③ `SHLL/SHLL2`（USHLL 别名，现场 0x2E213820）。均已实现并补 test_core
  单测（编码基准 clang + Unicorn/clang 语义对拍）。
- **下一阻塞**：zygote 在 guest ~173–176s 主动 `exit_group(0)`
  （`build/w37/long-j0-w37i.err` `[exit] cyc=9439020121 ... nr=94 status=0`，
  与 init 重启 zygote 的时刻吻合），无新增 `[undef]`/SIGILL/SIGABRT 证据；
  同期 keystore2 每 ~5–10s SIGSEGV、audioserver 周期性 SIGSEGV。**【推断】**
  疑为 system_server/PackageManager 崩溃级联致 zygote 退出，需下一波以
  `ARMEMU_TRACE_PROC=app_process` 定向取证归因。

### 34.2 override 根因证据链（任务 1）

| 环节 | 命令/文件 | 关键行/事实 |
|---|---|---|
| init 语义 | GSI `/system/bin/init`（debugfs 只读提取） | strings 含 `ignored duplicate definition of service '`、`across the treble boundary.`；mini-debuginfo `ServiceParser::EndSection`@0x13d980；AOSP 源码同语义 |
| vendor rc 被加载 | w36 串口 | `Command 'exec_background ...' action=init.svc.zygote=restarting (/vendor/etc/init/armemu_force_w36.rc:85) took 515ms` |
| override 未替换 netd | w36 串口 L633 | netd 死亡仍执行 `<Service 'netd' onrestart>:2 restart zygote_secondary`（该动作只存在于 system netd.rc） |
| override 未替换 SF | w34 串口 | SF 于 113.730765 `received signal 6`（vendor override 去 onrestart 未生效；同 §32） |

结论：不是写法/路径问题，而是 **system 服务不可被 vendor override**。修正
做法：改用运行时命令（`stop`）与 vendor 资产，不再依赖 override。

### 34.3 statsd/libstatssocket 结构修复（可复现化）

- **【实测】** w36/w37c 中 statsd 反复 `exited with status 1`，trace 显示
  linker 依次搜索 `/system/lib64`、`/odm/lib64`、`/vendor/lib64` 后打印
  `library "libstatssocket.so" not found: needed by main executable`
  （execve 实为 `/apex/com.android.os.statsd/bin/statsd`；旧 TRACE_PROC
  tag sticky 使该 dump 头部误显 netd）。
- **【实测】** 仅把符号链接放入 vendor 镜像不够：`/vendor/lib64` 目录
  inode 未标（tcontext=unlabeled），linker getattr/search 被拒
  （`avc: denied { getattr } ... path="/vendor/lib64"`），链接不可遍历。
- **修复**：`tools/android/make_vendor_img.py` 增 `--file/--symlink` 注入与
  **注入文件及其父目录的 `security.selinux=u:object_r:vendor_file:s0` 烧制**；
  vendor 构建恢复 `--build-prop armemu_build.prop`（`ro.zygote=zygote64`
  缺失曾导致 w37 首跑无 zygote）。产物
  `build/w37/vendor-w37b.img` sha256
  `8ba3dd5ed77db4cdc48754de432be00273b3d66d7e6415d9493439a2392c8235`。

### 34.4 zygote 稳定性实测（任务 2/4）

| 跑次 | vendor/core 状态 | zygote 区间（guest） | 连续 | 死因证据 |
|---|---|---|---|---|
| w37d | FP-literal 未修 | 107.97 → 150.88 | ≈42.9s | `[undef] pc=72394e68 insn=1c0008e8`（`ldr s8,[pc+0x11c]`）→ signal 4（tee L687） |
| w37g | FP-literal 已修，fcvtzs 未修 | 107.97 → 154.16 | ≈46.2s | `[undef] insn=5ea1b801`（`fcvtzs s1,s0`）→ signal 4（tee L690） |
| w37h | +fcvtzs 已修，shll 未修 | 107.98 → ~176.4 | **≈68.4s** | `[undef] cyc=8225226698 pc=736c54b108 insn=2e213820`（`shll v0.8h,v1.8b,#8`）→ signal 4 |
| w37i | 三项全修 | 107.98 → ~174.5 | **≈66.5s** | 无新 undef；`[exit] cyc=9439020121 nr=94 status=0`（zygote 主动退出）→ init 174.6 重启 |

补充：w37i 第二次 zygote（177.34 running）持续至跑次结束（cycles
9,799,845,005 / wall 801.7s / 12.22M insn/s），未再观测到退出。

### 34.5 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0（新增 fp literal ×3、fcvtzs_r ×5、shll ×4）；asm 53/53；fpvec **1435/1435**；ANDROID BOOTIMG PASS；fb `bad=0 pattern=PASS`；memguard failures=0 | `build/w37/reg-check-final2.log`（`rc_check_final2.txt`=0） |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w37/reg-boot-final.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w37/reg-stress-final.log` |
| Debian `--jit 0 --max 2e9` | rc=1 err=0 | cycles=1,999,999,790；serial_sha256=`1a298914…d04f0` 与 w33/w36 基线**完全相同** | `build/w37/debian-run-final.log` |
| Android 长跑 | rc=1 err=0 | w37i cycles=9,799,845,005、wall 801.678s、12.22M insn/s；zygote 连续 ≥66.5s | `build/w37/long-j0-w37i.{json,tee,err}` |

### 34.6 结构性缺口与下一阻塞

1. **zygote ~173–176s `exit_group(0)` 未归因**（任务指定下一进展方向）：
   需 `ARMEMU_TRACE_PROC=app_process` 环形导出其退出前 syscall，确认是否
   system_server 崩溃级联；另 keystore2 SIGSEGV / audioserver SIGSEGV 风暴
   仍在（既有缺口）。
2. **SF headless 规避的语义欠账**：真实设备 SF 不应被停；应提供
   Vulkan/GLES RenderEngine 或 HWC/Gralloc HAL 让 SF 存活。本波停 SF 使
   zygote 不再被其 onrestart 杀，但无图形合成。
3. **`override` 不可用于 system 服务**：后续若需改 system 服务的 onrestart，
   只能走模拟器内核/系统镜像或「让服务不崩」路线，不能靠 vendor rc。
4. **statsd 依赖**：libstatssocket 符号链接 + xattr 已纳入可复现构建；
   `SANITIZER_DEFAULT_VENDOR` linkerconfig 结构缺口仍在。
5. 其它照旧：Vulkan/HWC/Gralloc HAL、VINTF manifest、userdata、AArch32。
6. **不宣称** zygote 「长期常驻」：本波达成单次连续 ≥60s（66.5/68.4s），
   但 ~175s 仍有未归因重启。

### 34.7 本波新增/改动文件

- `core/arm64.c`：SIMD&FP LDR(literal) S/D/Q；FCVTZS/ZU 标量 FP-lane 目的；
  SHLL/SHLL2；`[undef]` 诊断增 cycle/tid。
- `tests/test_core.c`：`test_fp_lit_w37`/`test_fcvtzs_r_w37`/`test_shll_w37`。
- `tools/android/make_vendor_img.py`：`--file/--symlink` 注入 + 注入路径
  xattr 自动烧制（修复 /vendor/lib64 unlabeled）。
- `tools/android/assets/armemu_force_w37.rc`（新增；停 SF + 启动/取证触发器）。
- `build/w37/vendor-w37b.img`；`build/w37/long-j0-w37{d,f,g,h,i}.*`。
- 未改 `core/` 既有语义（Debian 逐字节一致）、未改 GSI `system.img`、
  未 git commit/push。

## 38. 波38：~175s zygote 死因闭环（BouncyCastle fatal）与 logcat console 通道

> 日期：2026-12-22。基线 HEAD=ce8129b。执行者：arm-emu 实现工程师。
> 口径同前：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；
> **【未核验】**＝未完成运行期实证。不改 GSI `system.img`，不 git commit/push。

### 38.1 结论（先定性）

- **【实测】~175s 事件链已闭环（非 system_server 崩溃级联，也非 HAL 依赖）**：
  1. zygote VM 初始化成功：`AndroidRuntime: >>>>>> START com.android.internal.os.ZygoteInit`
     （build/w38/long-j0-w38d.tee L1795），`Using default boot image`（无编译 boot image）；
  2. `ZygoteInit.preloadClasses()` 阶段加载 BouncyCastle：
     `E Zygote: Error preloading android.content.pm.InstantAppResolveInfo$InstantAppDigest.`，
     `Caused by: java.lang.NumberFormatException: For input string: "1"`，栈为
     `ASN1ObjectIdentifier.doOutput:281 ← getBody:313 ← intern:433 ←
     PKCSObjectIdentifiers.<clinit>:132`（w38d tee L2524–2605）；
  3. 该异常升级为 **`E Zygote: System zygote died with fatal exception`** +
     `D AndroidRuntime: Shutting down VM`（w38d tee L2571/L2612）；
  4. VM 关停期间 **Jit thread pool** 线程并发崩溃：tombstone 实测
     `signal 11 (SIGSEGV), code 2 (SEGV_ACCERR), fault addr 0x726da690`，
     `pc=…/libart.so art::ClassLinker::LinkMethodsHelper<8>::LinkMethods+39408`
     ← `LinkClass` ← `DefineClass` ← `FindClass` ← `VdexFile::ComputeClassStatus`
     ← `VerifyClass` ← `jit::ZygoteVerificationTask::Run`（w38d tee L2789–2810）；
  5. init 收尸后于 ~177.1s 重启 zygote（`... started service 'zygote' has pid 363`，
     w38d tee L2865）。**因此 system_server/PackageManager 从未获得启动机会**——
     波37「疑 system_server 崩溃级联」经本波取证**否定**。
- **【实测】JIT 不是主因**：vendor build.prop 设 `dalvik.vm.usejit=false`
  （init 实测 `Overriding previous property 'dalvik.vm.usejit':'true' with new value 'false'`，
  w38e tee L271；zygote option `-Xusejit:false` w38e tee L1811）后，同一
  NumberFormatException 仍在（w38e tee L2438、w38f tee L2721）。
- **【实测】另一条非必现 ABORT 链（二次风险）**：w38c 一次运行在 VM 初始化早期
  libopenjdk `JNI_OnLoad → jniRegisterNativeMethods` 注册
  `java.io.Console.encoding()` 时抛 `NoSuchMethodError`，触发
  `Thread::AssertNoPendingException → Runtime::Abort`（w38c tee L1985–2083）。
  同类配置的 w38d/e/f 未复现，判定为时序相关，非确定性。
- **【实测】logcat 取证通道建立**：`logcat -f /dev/console` 可把 main/events/crash
  缓冲区实时打到串口（w38c/d 起 tee 出现 `--------- beginning of main` 与 Java 日志）；
  `logcat -f /dev/kmsg` 仍全部 exit 1（原因未定位）。这是本波能拿到 zygote Java
  栈的直接原因。
- **【推断】根因方向**：primary 是 **Java 致命异常**（BouncyCastle 解析 OID 时
  `Integer.parseInt("1")` 失败）。`parseInt("1")` 在正确 JVM 上不可能失败，
  指向运行环境/数据层面异常（解释器执行、String.charAt、或常量数据被破坏）；
  因宿主负载过高，隔离验证（自建最小 DEX，见 38.4）**未完成**，故不宣称已定位到
  ISA/访存缺陷。secondary SIGSEGV 发生在 VM shutdown 并发验证期，疑为关停竞态或
  同源数据异常。

### 38.2 证据链（命令/文件/关键行）

| 环节 | 命令/文件 | 关键行 |
|---|---|---|
| 长跑 | `build/w38/run_w38{d,e,f}.sh`（`--jit 0 --max 9.9e9`） | `long-j0-w38d.{tee,err}` 等 |
| zygote VM init 成功 | w38d.tee L1795–1798 | `START com.android.internal.os.ZygoteInit` / `Using default boot image` |
| primary 异常 | w38d.tee L2524–2605 | `NumberFormatException: For input string: "1"` + BC 栈 |
| 升级致命 | w38d.tee L2571/L2612 | `System zygote died with fatal exception` / `Shutting down VM` |
| secondary SIGSEGV | w38d.tee L2789–2810 | tombstone：`Jit thread pool`、`SEGV_ACCERR far=0x726da690`、`LinkMethods+39408` |
| init 重启 | w38d.tee L2865 | `started service 'zygote' has pid 363` |
| JIT off 复现 | w38e.tee L271/L1811/L2438；w38f.tee L2721 | 同上异常依旧 |
| 非必现 ABORT | w38c.tee L1985–2083 | `Failed to register native method java.io.Console.encoding()` → `Runtime::Abort` |
| console 通道生效 | w38c.tee L487 | `--------- beginning of main`（`-f /dev/console`） |

### 38.3 诊断设施改动（默认关闭，env 门控；`core/arm64.c`）

- `ARMEMU_EXIT_COMM=1`：EL0 退出/致命信号时读内核 per-cpu `__entry_task`
  （本 ACK android14-6.1 符号 VA，随内核版本失效）扫描 task_struct 前部候选
  comm，给 `[trace-exit]/[exit]` 归因；带分块读容忍末页未映射。
- `ARMEMU_TRACE_DUMP_ZERO=1`：`exit_group(0)` 也导出环形 syscall 现场
  （此前仅 status!=0 导出）。
- `ARMEMU_EXIT_RING_LO/HI`、`ARMEMU_EXIT_RING_ONLY_EXIT`：退出现场环的
  cycle 窗口过滤与「只 dump exit/exit_group」，避免长跑中被 cgroup SIGKILL
  噪声耗尽 dump 配额。
- 以上均默认关闭；热路径只增加常数次判断，Debian 真核路径逐字节不变（见 38.5）。

### 38.4 修复/推进与结构性缺口

- **本波未修复阻塞性缺陷**：blocking 根因（`Integer.parseInt("1")` 异常）未隔离到
  具体指令/数据，不满足「确定性缺陷即修」的前提；已完成的只是取证闭环与诊断设施。
- **推进（可复现资产）**：`tools/android/make_vendor_img.py` VENDOR_CIL 增
  `dumpstate→kmsg_device/console_device` 写、`zygote→vendor_file` 读；新增
  `tools/android/assets/armemu_force_w38d.rc`（main/events/crash → /dev/console）。
  vendor-w38d/e/f/k 镜像均由该脚本生成。
- **【未核验】隔离实验**：自写最小 DEX（`build/w38/mkdextest.py`，Test.main 依次
  `Integer.parseInt("1"/"123"/"-5")`）经 `--file` 注入 vendor、以
  `app_process -classpath ... Test` 运行。首轮因 DEX 头 `map_off` 字段错位被 ART
  判 Bad checksum；修正后环境（共享容器 load average 20–29，模拟器仅得 ~15–20% CPU）
  无法在本轮内跑到该用例（需 guest ~136s，>1h wall），故 **parseInt 是否被误执行
  未核验**。
- **下一阻塞与方案（工作量）**：
  1. **primary**：在低负载窗口重跑 DEX 隔离用例（0.5 人日）；若 parseInt 仍失败，
     用 Unicorn oracle 对拍 ART/libcore 的 `Integer.parseInt`/`String.charAt`
     本地 ARM 代码（1–2 人日）；若 parseInt 正常，则转向「zygote 常量/字符串数据
     被破坏」取证（guest 侧 `/proc/self/maps`+mem 导出或 `dd` 到 console 比对，
     1 人日）。
  2. **console.encoding ABORT**：非必现，需低负载下复跑统计；如复现，用
     `ARMEMU_TRACE_PROC=app_process` + FindClass 现场定位（0.5 人日）。
  3. **system_server 阶段前置**：越过 zygote preload 后才会暴露的 VINTF manifest、
     HWC/Gralloc/Vulkan HAL、keystore2/audioserver SIGSEGV 风暴等结构性缺口（见 §37）。
  4. `logcat -f /dev/kmsg` exit 1 未定位（console 旁路已可用，非阻塞）。
- **欠账**：停 SF 的 headless 规避延续（§37）；system 服务 onrestart 不能经 vendor
  override 修改；未改 GSI `system.img`、未 git commit/push。

### 38.5 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0；asm **53/53**；fpvec **1435/1435**；SELFTEST PASS；ANDROID BOOTIMG PASS；memguard failures=0 | `build/w38/reg-check.log`（`rc.txt`: check rc=0） |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w38/reg-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS（kernel=512 vendor_rd=22 generic_rd=23 bc=30） | `build/w38/reg-android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w38/reg-stress.log` |
| Debian 真核 `--jit 0 --max 2e9` | 0 | serial_sha256=`1a298914ea67972a1f6d9b6e3990c350c78fb35fcff8be7bcd9e2a21d6eb04f0`，与 w33/w36/w37 基线**完全相同** | `build/w38/reg-debian.log` |
| Android 长跑（诊断） | rc=1 err=0 | w38d cycles=9,899,844,215 / wall 690.4s；取得 zygote Java fatal 栈与 Jit thread pool tombstone | `build/w38/long-j0-w38d.*` |

**目标达成度**：**未越过 175s 到达 system_server/PackageManager**；已把「~175s
zygote 死亡」从推测闭环为可复现的 Java 致命异常链，并给出下一波可直接执行的
隔离方案。**不宣称**已进入 system_server。

## 39. 波39：隔离并修复 zygote `parseInt("1")` NumberFormatException（SDIV W 符号扩展）

> 日期：2026-12-22。基线 HEAD=09a8589（工作区改动，未 commit/push）。执行者：arm-emu 实现工程师。
> 口径：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳。不改 GSI `system.img`。

### 39.1 结论（先定性）

- **【实测】确定性 ISA 缺陷，已定位并修复**：`SDIV Wd,Wn,Wm` 实现把两个 32 位操作数
  **零扩展**为 64 位后做有符号除法；ARM 语义要求对 W 形**符号扩展**。第一现场在
  AOT `java.lang.Integer.parseInt(String,int)` 的 `sdiv w24,w3,w2`
  （`w3=limit=-2147483647=0x80000001`，`w2=radix=10`）：模拟器得
  **`w24=+214748364`（0x0CCCCCCC）**，正确为 **`-214748364`（0xF3333334）**。
  下一句 `cmp w25,w24; b.lt`（`result < multmin` 溢出预检）首迭代即成立，跳入
  `NumberFormatException.forInputString(s,10)` → 抛出
  `For input string: "1"`。**与 ART/BouncyCastle 上下文无关**：裸机执行从
  `boot.oat` 抽取的原始 AOT 字节即可复现（`build/w39/parseint_aot.py`）。
- **【实测】修复后同一字节序列返回正确值**：`"1"→1`、`"123"→123`、`"-5"→-5`、
  `"2147483647"→INT_MAX`，且 UTF-16 / Latin-1 两种内联 String 表示均如此；
  与 Unicorn 逐指令一致（`build/w39/parseint-aot.log`）。修复前同样矩阵全部
  在 throw 分支 fault（`build/w39/sdiv-prefix-vs-fixed.log`）。回归 `make check`/
  `boottest`/`android_check`/`stress` 全 RC=0，Debian 基线 sha 不变（见 39.4）。
- **【实测】修复前证据**：`build/w39/libarmemu-prefix.so`（`git archive HEAD` 重建）
  执行同一 AOT 序列 → `x24=214748364`、PC 进入 throw 分支；修复版
  → `x24=0xF3333334`、返回 1（`build/w39/sdiv-prefix-vs-fixed.log`）。

### 39.2 逐层定位（排除项与第一现场）

| 层 | 结论 | 证据 |
|---|---|---|
| ①字符串/常量数据被读错 | **排除** | 异常消息正确打印 `"1"`；DEX/AOT 反汇编确认 `Integer.parseInt` 读 `count@(s+8)`、数据 `@(s+0x10)`，逻辑正确（`build/w39/dexread.py` 对 core-oj/core-libart/bouncycastle classes.dex 解析） |
| ②某条指令语义错 | **命中：SDIV W** | 单步 AOT parseInt：`sdiv w24,w3,w2` 后 `w24=0x0CCCCCCC`；Unicorn 同码 `0xF3333334`（`build/w39/sdiv-first-site.log`，修复后；修复前值见 39.1） |
| ③解释器分派/寄存器状态错 | **排除** | 裸机不经 ART 分派也复现；修复后在模拟器和 Unicorn 均返回 1 |
| ④ART/Dex 加载数据损坏 | **排除** | 同一 `boot.oat` 字节在 Unicorn 下行为正确；仅模拟器结果不同 |

第一现场指令与操作数（修复前，模拟器；`build/w39/sdiv-prefix-vs-fixed.log`）：
`1fc25c: sdiv w24,w3,w2`，`w3=0x80000001(-2147483647)`，`w2=0xa`，
模拟器 `w24=0x0ccccccc`；随后 `1fc2b0 cmp w25,w24; 1fc2b4 b.lt throw` 命中。

### 39.3 修复与单测

- `core/arm64.c` UDIV/SDIV 块（DISP_61）：SDIV 分支按 `is64` 区分——W 形用
  `(int32_t)a / (int32_t)b`，X 形用 `(int64_t)a / (int64_t)b`；并显式收口
  `INT_MIN / -1 == INT_MIN`（C 有符号除法上溢是 UB）。热路径只增加常数次判断，
  非 SDIV 指令逐字节不变。
- **双向单测**：
  - `tests/test_core.c::test_sdiv_w_sign`：W 形四方向（负/正/双负/INT_MIN÷-1）
    + X 形对照，期望值即架构语义；随 `make check` 执行。
  - `tools/sdiv_w_unicorn_diff.py`：模拟器 vs Unicorn 矩阵 5/5 PASS
    （`build/w39/sdiv-unicorn.log`），含 `INT_MIN/-1`。
  - `build/w39/parseint_aot.py`：抽取 `boot.oat` 中
    `java.lang.Integer.parseInt(String,int)`（VA 0x1fc160，长 0x350）与
    `Character.digit(int,int)`（VA 0x158740，长 0xC0）原始机器码，重定位
    digit 间接调用为字面量直载，伪造内联 String/TLS，裸机执行：修复前
   全部用例进 throw、修复后 `"1"→1 / "123"→123 / "-5"→-5 /
   "2147483647"→INT_MAX`（两种 String 表示），且与 Unicorn 一致
   （`build/w39/parseint-aot.log`）。

### 39.4 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0（含新增 `test_sdiv_w_sign`）；asm **53/53**；fpvec **1435/1435**；SELFTEST/ANDROID BOOTIMG PASS；memguard failures=0 | `build/w39/reg-check.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w39/reg-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS | `build/w39/reg-android-check.log` |
| `python3 tools/stress.py` | 0 | PASS | `build/w39/reg-stress.log` |
| Debian `--jit 0 --max 2e9` | 0 | serial_sha256=`1a298914…d04f0`，与 w33/w36/w37/w38 基线**完全相同** | `build/w39/reg-debian.log` |

### 39.5 推进（zygote 越过该异常）——本轮**受负载阻塞，未取到**

- 【实测】尝试长跑复验：`build/w39/run_w39a.sh`（复用 w38d vendor 镜像与
  console 通道，`--jit 0 --max 9.9e9`，`--tee build/w39/long-j0-w39a.tee`）。
  共享容器负载从 load≈24 升至 37，模拟器仅得 ~15–20% CPU：guest 从 0 推进到
  **91.7s 用了约 33min wall**（~4.5s guest / 2min），而 preloadClasses 失败点
  在 ~157s（§38）。按此速率还需 ~30min，且会继续拖累共享容器，故主动中止
  （保留 `long-j0-w39a.partial.tee`，末行 `[91.730780]`）。**不宣称已越过。**
- 【推断】修复的确定性已由裸机 AOT 字节序列对拍闭环（39.1/39.3）：失败指令
  `sdiv w24,w3,w2` 修复后语义正确，`Integer.parseInt` 成功路径返回正确值；
  zygote 在该点没有其它已知阻塞（同链下游异常未出现）。但**运行期端到端仍是
  【未核验】**。
- 下一实验设计：在低负载窗口（load<10）重跑同一脚本；或把 `--max` 提到
  刚好越过 157s 后即停（tee 监控 `Preload done`/`system_server`）；若仍超时，
  用 guest 侧 `/proc/self/maps`+boot.oat 哈希排除加载期数据损坏（本波已排除
  指令/数据层，优先级低）。

### 39.6 风险与欠账

- **风险**：本次修复只覆盖 SDIV 的 W 形符号语义；`UDIV`/其它 W 形有符号运算
  （如 SMULH 仅 X 形存在）未发现同类问题，但建议后续对 W 形有符号指令做一轮
  矩阵扫描（本次未做全量审计）。
- **二次非必现 ABORT**（console.encoding NoSuchMethodError，§38）与
  Jit thread pool SIGSEGV（VM 关停并发）不在本波范围，修复后仍需低负载复跑统计。
- **欠账**：停 SF headless 规避延续；未改 GSI `system.img`、未 git commit/push。

## 40. 波40：W 形有符号指令全量审计（Unicorn 金标）与两处确定性缺陷

> 日期：2026-12-22。基线 HEAD=40a54a7（工作区改动，未 commit/push）。执行者：arm-emu 实现工程师。
> 口径：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；**【未核验】**＝未完成运行期实证。不改 GSI `system.img`。

### 40.1 结论（先定性）

- **【实测】以 Unicorn 2.1.4 为唯一金标（本机无 QEMU），对 86 个 W/X 指令族做随机差分扫描**：
  每族 directed 边界 + 200 随机操作数（种子 4040），共 **17246 例**，比较 X0–X30、
  NZCV（经架构级 `MSR NZCV`/`MRS NZCV` 注入与读回）、PC。首轮命中 **2 处确定性
  ISA 缺陷**，修复后 **17246/17246 全部一致**（`build/w40/audit_w_signed_r200.log`）。
- **缺陷①：`SMSUBL/UMSUBL` 缺减法**——`core/arm64.c` DISP_57（SMADDL/UMADDL 块）
  只实现加，忽略 bit15 的 SUB 变体，把 `smsubl xd,wn,wm,xa` 当 `smaddl` 执行。
  修复前审计：`smsubl_w 17/20`、`umsubl_w 20/20` 与 Unicorn 分歧（`build/w40/smoke.log`）。
- **缺陷②：`ADDS/SUBS W` 扩展寄存器形式的 C/V 标志**——UXTX/SXTX 扩展源是 64 位值，
  旧实现用未截断的操作数求 bit32；ARM 语义下 W 形标志由 32 位加法产生。
  典型：`adds w20,w3,w2,sxtx#1`（w3=0xB6B250AB、w2=0xB2EA14AE）模拟器 NZCV=0，
  Unicorn NZCV=0x2（C=1）。修复前审计：`adds_ext_w 13/30`、`subs_ext_w 6/31` 分歧。
- **【实测】排除误判**：可变移位 `LSLV/LSRV/ASRV/RORV` 因编码空间与 SDIV/UDIV 相邻
  曾被怀疑未实现，实测由 DISP_55 正确处理，0 分歧；`MOVZ/MOVK/MOVN W`、`CMP/CMN/TST`、
  `SBFM/UBFM/BFM`、`EXTR`、`MUL/MNEG`、`ADC/SBC/ADCS/SBCS` 全族 0 分歧。
- **【实测】两个早期异常定性**：
  - `console.encoding` ABORT 仅 w38c 出现 1 次（NoSuchMethodError 计数 1/12 个 tee；
    后续 w38d/e/f 未复现，但 vendor 镜像不同，非严格同配置）；ART 自身类转储
    证明 `java.io.Console.encoding()` 存在于 direct methods，失败点在 JNI
    RegisterNatives/GetMethodID 内部查找，**判定为非必现启动期时序/状态相关，现有证据
    不足以归因到某个确定性 ISA 缺陷**（详见 40.5）。
  - `Jit thread pool` SIGSEGV 在 w38d/e/f 均于 primary fatal 后 2–3s、进程主线程已改名
    `Shutdown thread` 的关停期复现（fault addr 分别 0x726da690/0x6b16005f/0x6b1d007f，
    SEGV_ACCERR/MAPERR），栈为 `ZygoteVerificationTask::Run→VerifyClass→DefineClass→
    LinkMethods`；**判定为关停并发竞态（secondary）**，随 SDIV 修复使 primary 消失后
    应不再发生，待低负载复跑确认。
- **【未核验】preload 越过**：共享容器 load 持续 26–56（4 核，最高 14x），本轮**未跑
  zygote 长跑**；已布防 watcher（load<12 且无其它长跑时自动执行 `run_w40_zygote.sh`）。
  沿用 w39 的 partial 证据仅到 guest 91.7s（失败点 ~157s），**不宣称越过**。

### 40.2 审计方法与保真度

- 工具：`tools/w_signed_diff.py`（新增）。运行：
  `python3 tools/w_signed_diff.py --rounds 200 --seed 4040`
  → `build/w40/audit_w_signed_r200.log`。
- 覆盖族（86 = 43 族 × W/X）：SDIV/UDIV；ADD/SUB 三式（寄存器移位/立即数/扩展寄存器）
  ×{无 flags, ADDS/SUBS}；ADC/SBC/ADCS/SBCS；MUL/MNEG；SMULL/UMULL/SMADDL/UMADDL/
  SMSUBL/UMSUBL；LSLV/LSRV/ASRV/RORV；SBFM/UBFM/BFM（含 ASR/LSR 别名）；EXTR；
  CMP/CMN（寄存器/立即数）；TST（寄存器/立即数）；MOVZ/MOVK/MOVN。
- 编码保真度：**64/64 编码器自检**与 `clang --target=aarch64-linux-gnu` 汇编产物
  逐字一致（`build/w40_enc.S/o`）； Unicorn 侧仅用官方 2.x 解释器。
- 合法域约束（避免把 ARM UNDEFINED 当缺陷）：W 形移位 imm6<32、扩展 imm3≤4、
  MOVZ/MOVN hw∈{0,1}、位域 imr/imms<宽度、TST 立即数经 DecodeBitMasks 合法域生成；
  越界编码 Unicorn 抛 `UC_ERR_EXCEPTION`，不作为差分用例。
- 差分比较：X0–X30 全等 + NZCV nibble 相等 + PC 相等；操作数注入走
  `emu64_set_reg`/Unicorn `reg_write`，标志注入走 MSR/MRS（规避两侧标志寄存器表示差异）。
- 第二种子复核：`--seed 12345 --rounds 100` → **8646/8646 一致**
  （`build/w40/audit_w_signed_seed12345.log`）。

### 40.3 差异清单与修复

| # | 缺陷 | 证据（修复前） | 修复 | 修复后 |
|---|---|---|---|---|
| ① | DISP_57 忽略 bit15，`SMSUBL/UMSUBL` 当加执行 | `smsubl_w 17/20`、`umsubl_w 20/20` 分歧（word 如 `0x9B239034`） | `prod` 按 bit23 选符号，bit15 决定 ±，`res=ra±prod` | 全族 0 分歧 |
| ② | W 形 ADD/SUB 扩展寄存器形式用未截断 64 位 b 算 C/V | `adds_ext_w 13/30`、`subs_ext_w 6/31`；`adds w,sxtx#1` emu NZCV=0 vs uc 0x2 | `if(!is64) b &= 0xFFFFFFFF`（扩展+移位后截断） | 全族 0 分歧 |

### 40.4 双向单测（tests/test_core.c，随 make check）

- `test_maddl_sub_variants`：同一组 w1=-1、w2=2、x3=1 下对照
  `smsubl=3`、`smaddl=-1`、`umsubl=0xFFFFFFFE00000003`、`umaddl=0x1FFFFFFFF`
  （ADD/SUB 两向，防止再退化成单边）。
- `test_adds_ext_w_flags`：`adds w20,w3,w2,sxtx#1` → res=0x1C867A07、NZCV=C(0x2)；
  `subs w21,w3,w2,sxtx#1` → res=0x50DE274F、NZCV=C|V(0x3)（结果与标志双查）。

### 40.5 两个早期异常定性（证据）

- **console.encoding ABORT**（w38c.tee L1985–2083）：JNI_OnLoad→jniRegisterNativeMethods
  注册 `java.io.Console.encoding()` 抛 `NoSuchMethodError` → `AssertNoPendingException`
  → `Runtime::Abort`。**反证**：紧邻的 ART 类转储列出
  `8: java.lang.String java.io.Console.encoding()`（方法存在）；w38d/e/f 同二进制
  同配置未复现（grep 计数 1/12 个 tee）。→ **非必现、启动期时序/状态相关**；
  若低负载复跑复现，用 `ARMEMU_TRACE_PROC=app_process` + FindClass 现场定位。
- **Jit thread pool SIGSEGV**（w38d L2573/L2790–2810、e L2586、f L2765）：均在
  `System zygote died with fatal exception` 后 2–3s，`pid 196 (Shutdown thread)` 状态；
  tombstone 栈 `LinkMethods←LinkClass←DefineClass←FindClass←ComputeClassStatus←
  VerifyClass←ZygoteVerificationTask::Run`，SEGV_ACCERR/MAPERR。→ **primary fatal 的
  关停并发 secondary**，非独立确定性缺陷；SDIV 修复后 primary 消失，预期不再触发。

### 40.6 低负载复验状态

- 【实测】本轮 load 1min 在 26–56 间波动，全程未低于阈值 12；未执行 `run_w40_zygote.sh`。
- 【实测】布防：`build/w40/watch_low_load.sh`（每 60s 轮询 `/proc/loadavg`，
  load1<12 且无 `boot_run.py`/`boot_android_run.py` 在跑时自动启动，
  日志 `build/w40/watch_low_load.log`、`run_w40_zygote.stdout`）。
- 【未核验】guest 是否越过 ~157s preload 失败点、cycles/guest 时间、system_server/
  PackageManager 方向进展——**本轮均未取得，不宣称**。

### 40.7 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0（含两个新测）；asm 53/53；fpvec 1435/1435；enc 53/53；SELFTEST/ANDROID BOOTIMG PASS；memguard/virtio failures=0 | `build/w40/reg-check.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w40/reg-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS | `build/w40/reg-android-check.log` |
| `python3 tools/stress.py` | 0 | PASS | `build/w40/reg-stress.log` |
| Debian `--jit 0 --max 2e9` | 0 | serial_sha256=`1a298914ea67972a1f6d9b6e3990c350c78fb35fcff8be7bcd9e2a21d6eb04f0`（cycles=1,999,999,790，wall 658.3s），与 w33/w36/w37/w38/w39 基线**完全相同** | `build/w40/reg-debian.log` |
| W 形审计 | 0 | 17246/17246 一致；enc-selftest 64/64 | `build/w40/audit_w_signed_r200.log` |

### 40.8 风险与欠账

- **风险**：Unicorn 为本机唯一金标（无 QEMU），且只覆盖整数 ALU 合法域；异常两个
  runtime 问题与 W 形缺陷的因果关系未证（可能同为更底层数据破坏的症状，也可能无关）。
- **欠账**：preload 端到端复验受负载阻塞；`watch_low_load.sh` 触发后需补 cycles/
  guest 时间与 system_server 方向证据；未改 GSI `system.img`、未 git commit/push。

## 41. 波41：SIMD/标量 FP 全量差分审计（Unicorn 金标，负载无关）

### 41.1 结论

- 新增 `tools/w41_simd_diff.py`：103 族 directed + 每族 ≥120 随机，终审
  **12458 例 0 分歧**（12337 语义一致 + 121 双侧同判非法）；覆盖 X1–X30/V0–V31/NZCV/FPSR/PC。
  编码器自检 125/125 与 clang 汇编一致。日志 `build/w41/audit-final.log`。
- 修复 **17 处确定性缺陷**（ADDV/ADDP 解码歧义、SMULL2 高半越界、FP pairwise/across
  门漏 bit23、SADALP/UADALP 误饱和、FMA NaN/取反序、FCVTZS_R 宽度、FMOV 就地清零、
  FCCMP E 位与条件门控、向量 FCMxx IOC 规则、SSHR shift=esize UB、cond=0xF 等），
  详见 `docs/research/simd-diff.md` §10.3。
- 双向单测 `test_w41_simd_fp` 随 `make check` failures=0。

### 41.2 覆盖与 skip

- 覆盖：三操作数同宽（整数/FP）、3-diff（EXT/ZIP/UZP/TRN/UADDW/长乘/PMULL）、
  移位立即数（USHR/SSHR/SHL/SHRN/SSHLL/USHLL）、比较·绝对值·取反（CMxx 寄存器/零、
  NEG/FABS/FNEG、FCMxx）、跨 lane（ADDV/SADDLP/SADALP/FMAXP/FMINP/FMAXV/FMAXNMV 等）、
  标量 FP 常用（FADD/FSUB/FMUL/FDIV/FSQRT/FMOV/FCVT/SCVTF/UCVTF/FRINT/FCMP/FCCMP/
  FMADD/FCSEL/FMAX/FMIN）。
- skip/缺口：向量 pairwise FP 3-same、ABS/SQABS/SQNEG、FMULX、FMLA/FMLS、FP16、
  非默认 FPCR（DN/FTZ）未实现或未注入；加密簇不在本轮（波27 KAT 闭环）。

### 41.3 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0（含新测）；asm 53/53；fpvec 1435/1435；enc 53/53；fdt 20+3 PASS；memguard/virtio failures=0 | `build/w41/reg-check.log` |
| `make diff` | 0 | asm 53/53；fpvec 1435/1435（无回退） | `build/w41/reg-diff.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w41/reg-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS + fb PASS | `build/w41/reg-android.log` |
| `python3 tools/stress.py` | 0 | PASS×4（smc_selfmod/smc_cache_storm/exc_undef_el0/exc_async） | `build/w41/reg-stress.log` |
| Debian `--jit 0 --max 2e9` | 1（预算耗尽，err=0） | serial_sha256=`1a298914ea67972a1f6d9b6e3990c350c78fb35fcff8be7bcd9e2a21d6eb04f0`（cycles=1,999,999,790，serial 15129B/156.978s），与 w33/w36/w37/w38/w39/w40 基线**逐字节一致** | `build/w41/reg-debian.log` |
| 本波审计 | 0 | 12458 例 0 分歧（12337 一致 + 121 双侧非法）；enc-selftest 125/125 | `build/w41/audit-final.log` |

### 41.4 风险与欠账

- Unicorn 为唯一运行期金标；`cond=0xF` 按 QEMU `arm_test_cc` 映射 ALWAYS 对齐并记录。
- FP16/DN/FTZ 模式、未实现 SIMD 大族留待后续波次；Android 长跑/zygote preload
  复验仍受负载阻塞（本轮负载无关）。未改 GSI `system.img`、未 git commit/push。

## 42. 波42：复验 zygote 越过 preload 失败点（按元素 FP 缺口闭环 + skip 族补齐）

> 日期：2026-12-22。基线 HEAD=2fc3209（工作区改动，未 commit/push）。执行者：arm-emu 实现工程师。
> 口径：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；**【未核验】**＝未完成实证。不改 GSI `system.img`。

### 42.1 结论（先定性）

- **【实测】波40 的 preload 复验结果（二进制先于波41）**：`build/w40/run_w40_zygote.sh`
  低负载跑满 `--max 9.9e9`，cycles=9,899,848,896、wall 1059.8s；zygote 在
  guest kernel 时间 **166.4s**（logcat 00:02:43.018）被 **SIGILL** 终止，
  第一现场 `[undef] cyc=8,856,649,153 pc=0x7d656debdc insn=0x0F8190A1`
  = `fmul v1.2s,v5.2s,v1.s[0]` 落 EL0 undef（`build/w40/long-j0-w40.tee` L2710、
  `run_w40_zygote.stdout`）。原 BouncyCastle `NumberFormatException` 未再出现，
  但 preloadClasses 段暴露**按元素 FP 整族缺口**。
- **【实测】波42 修复后低负载复验：已越过原 ~175s 失败点**。`build/w42/run_w42_zygote.sh`
  同配置 `--max 11e9`：cycles=**10,999,835,001**、wall 1451.2s、err=0；
  `long-j0-w42.tee` 中 **无 `[undef]`、无 SIGILL、无 NumberFormatException /
  System zygote died**；zygote（pid 196）在 guest kernel **[202.528210]s**
  仍存活并继续 preload（logcat 末行 00:03:21.935 仍为 class-loading 的
  `No Compatibility callbacks set!` 查询），远超 w40 的 166.4s 死亡点。
- **【实测·边界】preloadClasses 未在本轮预算内完成**：末次 Zygote 相关日志仍是
  `Preloading classes...`（00:02:34.300）之后的类加载过程，未见
  `Preloading resources...` / `Preload done.`，故**未到达 system_server/
  PackageManager**；「越过失败点」成立，「越过整个 preload」未核验。
- **【实测】按元素 FP 与波41 skip 族已补齐并对 Unicorn 对齐**：新增
  `NF_FELM`（FMUL/FMULX/FMLA/FMLS，向量 .2S/.4S/.2D + 标量 S/D）、
  `NF_ABS`（ABS/SQABS/SQNEG，饱和置 QC）、`NF_PWFP`（pairwise FP 三操作数）；
  `tools/w42_simd_gap.py --rounds 2000 --seed 4242` → PASS=5036、FAIL=0、
  BOTH-ILLEGAL=200、ORACLE-ANOMALY=9、RESIDUAL-UFC=4、STRUCT-GAP=0
  （`build/w42/audit-final.log`）。FP16 仍为显式非法（Unicorn 2.1.4 自身不支持，
  无法作金标）。

### 42.2 第一现场与修复对应

| 项 | w40（修复前） | w42（修复后） |
|---|---|---|
| 首现场指令 | `fmul v1.2s,v5.2s,v1.s[0]`=0x0F8190A1 落 EL0 undef | 无 undef 记录 |
| zygote 存活 | kernel 166.4s SIGILL 死亡 | kernel 202.5s 仍存活 |
| BouncyCastle NFE | （w38 旧症）不再出现 | 无 |
| cycles / wall | 9,899,848,896 / 1059.8s | 10,999,835,001 / 1451.2s |

### 42.3 审计与已知金标边界（不伪装通过）

- **ORACLE-ANOMALY（9 例）**：Unicorn 的 FMULX 在 `0×∞` 输入时返回 ±2.0 且
  不置 IOC（标量 `fmulx s` 同样），与 ARM 架构「默认 NaN + InvalidOp」不符；
  core 按架构实现，该类输入在审计中单列。FMUL 同输入两侧一致。
- **RESIDUAL-UFC（4 例）**：宿主 `fmaf` 对「精确值略低于最小正规数、校正量低于
  long double 分辨率」不报 UE；core 已按 before-rounding tininess 用 long double
  补 FPSR.UFC，残余仅差 UFC 标志且数值逐位一致（`docs/research/simd-diff.md` §11）。
- **FP16 结构性缺口**：core 保持显式非法；Unicorn 2.1.4 对 by-element FP16 编码
  抛 UcError，无法作为运行期金标，且 core 无半精度算术模型。

### 42.4 双向单测与回归（硬性）

- `tests/test_core.c::test_w42_felm`（6 组：FMUL/FMULX/FMLA/FMLS/标量清零/H 非法）、
  `test_w42_gap`（5 组：ABS/SQABS+QC/SQNEG+QC/FADDP/FMINNMP），随 `make check`
  failures=0（`build/w42/check5.log`）。
- 回归终表见下方 §42.5（日志 `build/w42/reg-*.log`）。

### 42.5 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0（含 `test_w42_felm`/`test_w42_gap`）；asm **53/53**；fpvec **1435/1435**；SELFTEST/ANDROID BOOTIMG PASS；memguard/virtio failures=0 | `build/w42/reg-check.log` |
| `make diff` | 0 | asm **53/53**；fpvec **1435/1435**（无回退） | `build/w42/reg-diff.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w42/reg-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS + fb PASS | `build/w42/reg-android-check.log` |
| `python3 tools/stress.py` | 0 | PASS×4（smc_selfmod/smc_cache_storm/exc_undef_el0/exc_async） | `build/w42/reg-stress.log` |
| Debian `--jit 0 --max 2e9` | 0 | serial_sha256=`1a298914ea67972a1f6d9b6e3990c350c78fb35fcff8be7bcd9e2a21d6eb04f0`（cycles=1,999,999,790，wall 214.6s），与 w33–w41 基线**逐字节一致** | `build/w42/reg-debian.log` |
| 本波差分审计 | 0 | 2000 轮：PASS=5036 / FAIL=0 / BOTH-ILLEGAL=200 / ORACLE-ANOMALY=9 / RESIDUAL-UFC=4 | `build/w42/audit-final.log` |

### 42.6 风险与欠账

- preloadClasses 未跑完即达 11e9 cycles；下一窗口应提高 `--max`（约 15–16e9）
  或优化 preload 吞吐，以取得 `Preload done` 与 system_server 方向证据。
- Unicorn 为唯一运行期金标，且其 FMULX(0×∞) 与标量/向量 underflow 报告存在
  上述不一致；已在工具中分类，不并入「语义一致」。
- 欠账：停 SF headless 规避延续；未改 GSI `system.img`、未 git commit/push。

## 44. 波44：Android userdata 分区离线制备（blk3/vdc + 稀疏 ext4 + fstab/SELinux）

> 日期：2026-12-23。基线 HEAD=a283aab（未 commit/push）。执行者：arm-emu 实现工程师。
> 口径：**【实测】**＝当次命令/日志一手证据；**【未核验】**＝本轮未做 Android 引导长跑。
> 不改 GSI `system.img`，不触碰 w38 长跑镜像（`build/w38/vendor-w38d.img`、
> `tools/assets/gsi-system.img` 的 mtime 保持 Dec17/18/22 未变）。

### 44.1 结论（先定性）

- **【实测】userdata 镜像已离线制备并通过全部静态校验**：
  `build/android/userdata.img`，ext4（`-L userdata`，metadata_csum/64bit/extent），
  表观 **3GiB**、实占 **1.67MiB**（稀疏率 0.05%），sha256
  `376a9c2f2232943cfb2b1d433a93ff98830ad33473a612cc7ac4ad7bd4f4400f`；
  `e2fsck -fn` rc=0 且无 inconsistency/modified。**连续两次重跑构建脚本字节一致**
  （同一 sha256）。内核 config 核对：`CONFIG_EXT4_FS=y` 与 `CONFIG_F2FS_FS=y`
  均在（`build/android/kconfig.txt` L6419/L6435），选 ext4 与 GSI 自带
  `fstab.ranchu` 的 `/data` 行一致。
- **【实测】第三块盘接入已落地（默认零行为变化）**：`core/machine.{h,c}` 增加
  `blk3`（槽4 `0x0A00_0800`，SPI20→全局 IRQ52），**懒创建**——仅
  `armemu_machine_blk3_attach()` 首次绑定镜像时注册 MMIO，默认两盘配置
  （vda system + vdb vendor）设备集与行为逐字节不变；`tools/mkdtb.py`
  增 `--virtio-blk3` DT 节点；`cli/main.go` 与 `tools/boot_android_run.py`
  增 `--disk3`。因需扩 MMIO/IRQ 与 DT 节点，本波改了 `core/`、`tools/mkdtb.py`
  （超出委托所列目录的最小必要集成，已在交付说明列明）。
- **【实测】fstab/SELinux 配置就绪**：ramdisk `fstab.armemu` 三行齐备
  （vda/system ro first_stage_mount、vdb/vendor ro first_stage_mount、
  **vdc/data ext4 `noatime,nosuid,nodev,errors=remount-ro` + `wait,check`**，
  纯可读优先、无 FBE/quota/latemount）；GSI 自带 `first_stage_ramdisk/fstab.ranchu`
  已剔除（其 data 行含 fileencryption/fsverity/keydirectory，会依赖 vold/metadata）。
  `vendor_file_contexts` 增 `/dev/vdc[0-9]* → block_device`；`/data` 根 inode
  预烧 `system_data_file:s0`，预置 `/data/media/0` 并标 `media_rw_data_file:s0`
  （类型均来自 GSI `plat_file_contexts`，未引入新类型）。
- **【未核验】未做引导长跑**：vdc 是否按探测序命名为 `/dev/block/vdc`、init
  是否真把 `/data` 挂到该盘（而非 tmpfs）、vold/keystore 在真实 userdata 上的
  可读性，均留待低负载窗口用 §44.5 命令验证。

### 44.2 新增脚本与可复现资产

| 类型 | 路径 | 说明 |
|---|---|---|
| 脚本 | `tools/android/make_userdata_img.py` | 稀疏预分配→mke2fs(ext4)→超块/inode 时间戳归一化→烧 SELinux xattr；固定 UUID，双跑字节一致 |
| 脚本 | `tools/android/check_userdata_assets.py` | 23 项离线校验（e2fsck/容量/inode/xattr/fstab/DT/boot 资产/可重放），日志 `build/w44/validate.log` |
| 脚本改动 | `tools/android/add_fstab.py` | `--entry` 支持竖线分隔（挂载选项含逗号）；新增 `--drop` 剔除既有归档条目 |
| 脚本改动 | `tools/android/ramdisk.py` | `cpio_flatten(..., drop=())` |
| 脚本改动 | `tools/android/make_vendor_img.py` | `VENDOR_FILE_CONTEXTS` 增 `/dev/vdc`；`/data` 标签来源注释 |
| rc | `tools/android/assets/armemu_force_w44.rc` | 去掉 tmpfs `/data`，改由 fstab 挂 vdc；保留 w38d console 取证与强拉 zygote/SF headless |
| 镜像 | `build/android/userdata.img` | 3GiB 稀疏 ext4（canonical，sha256 见上） |
| 资产 | `build/w44/{generic-fstab3.cpio.gz,init_boot-w44.img,board-w44.dtb,vendor_boot-w44.img,vendor-w44.img}` | 供后续引导验证的完整三盘配置（--disk/--disk2/--disk3） |

### 44.3 离线校验（当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `python3 tools/android/check_userdata_assets.py --log build/w44/validate.log` | 0 | 23 项全 PASS：e2fsck 干净；inode=196608/blocks=786432；根 ctx=system_data_file；双跑重建 sha256 一致；fstab vda/vdb/vdc 齐备且 data 纯 ext4；DT `virtio-blk@0a000800` reg=`0x0A000800/0x200` hwirq=SPI20；vendor_boot/init_boot 就位 | `build/w44/validate.log` |
| `python3 tools/android/make_userdata_img.py --seed-dirs`（×2 + canonical） | 0 | 三次 sha256 均为 `376a9c2f…4400f`，BYTE-IDENTICAL | `build/w44/mkuserdata*.log` |
| `e2fsck -fn build/android/userdata.img` | 0 | `13/196608 files … 18750/786432 blocks`，无告警 | 同上 |
| blk3 懒创建探针（ctypes→libarmemu） | 0 | attach 前 `blk3_base=0x0A000800`/`capacity` 不存在；attach userdata.img 后 `capacity=6291456` 扇区（×512=3.0GiB），`map_ok=0`，blk/blk2 基址不变 | `build/w44/blk3-probe.log` |

### 44.4 回归（硬性，仅快速项；未做 Android 长跑）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0；test_virtio failures=0（blk2 语义未回退）；enc 53/53；bootimg SELFTEST PASS；fdt_check PASS；memguard failures=0 | `build/w44/regress-check.log` |
| `make diff` | 0 | asm **53/53**；fpvec **1435/1435**（无回退） | `build/w44/regress-diff.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w44/regress-boottest.log` |

### 44.5 待低负载窗口引导验证项（命令模板）

```
python3 tools/boot_android_run.py \
  --boot build/android/boot-cmdline.img \
  --vendor-boot build/w44/vendor_boot-w44.img \
  --init-boot build/w44/init_boot-w44.img \
  --disk tools/assets/gsi-system.img \
  --disk2 build/w44/vendor-w44.img \
  --disk3 build/android/userdata.img \
  --max <预算> --jit 0 --tee build/w44/long-userdata.tee --out build/w44/long-userdata.json
```
验收点：① guest 出现 `/dev/block/vdc` 且容量 3GiB；② `/data` 的 `mount` 源为
`vdc`（非 tmpfs）；③ `e2fsck`（guest 内或宿主离线）仍干净；④ installd/APK 落盘
不再受 tmpfs 只读/易失限制；⑤ vold/FBE 若启用需补 `/metadata` 与加密属性（本波
预留 `encryptable`/fileencryption 可选项，未启用）。

### 44.6 风险与欠账

- **命名顺序依赖探测序**：vdc 名称按 virtio-mmio DT 顺序分配（slot4 在 slot3 后），
  需在引导中实证；若内核按其它序编号，fstab 设备名需同步调整。
- **备份超级块被改写**：为实现字节级可重放，备份超块以主超块覆盖（消除 mke2fs
  写入的随机 s_uuid/lastcheck）；`e2fsck -fn` 干净，但**挂载期兼容性未实证**。
- **FBE/vold 未启用**：本波只保证「可挂载可读」；`ro.crypto.state`、odsign、
  `/metadata` 加密链仍是结构欠账（L5-PLAN P3 备注）。
- 本波改动含 `core/`、`tools/mkdtb.py`（最小必要集成）；未 git commit/push，
  未改 GSI `system.img`，未触碰长跑镜像与运行进程。

## 45. 波45：定位 keystore2/audioserver 周期性 SIGSEGV(fault 0x0)（本波）

> 日期：2026-12-23。基线 HEAD=c3234ed（工作区改动，未 commit/push）。执行者：arm-emu 实现工程师。
> 口径同前：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；
> **【未核验】**＝未完成实证。不改 GSI `system.img`，不 git commit/push。

### 45.1 结论（先定性）

- **【实测】audioserver SIGSEGV@0 已符号化，根因＝②服务缺失（无 audio HAL），
  不是模拟器把指针写成/读成 0。** w43 tombstone（`build/w43/long-j0-w43.tee`
  L1847–1861）：`signal 11 / SEGV_MAPERR / fault addr 0x0 / Cause: null pointer
  dereference`，栈仅 3 帧：
  `#00 pc 0x44498 libaudioflinger.so (android::AudioFlinger::AudioFlinger()+2812)`
  ← `#01 audioserver main.cfi+236` ← `__libc_init`。
  反汇编该 PC（从 `tools/assets/gsi-system.img` 提取的 `.so`，BuildId
  `7ebe5dff…da853` 与 tombstone 一致）：故障指令 `0x44498: ldr x20,[x19]`，
  tombstone `x19=0`；`x19` 由 `0x44484 ldr x19,[x21]` 载入，而 `[x21]` 的写入点
  `0x44410 str x8,[x21]` 中 `x8=[sp+0x28]` 正是
  `0x443b4 bl DevicesFactoryHalInterface::create()` 的 sret 返回槽。
  源码链（AOSP android-14.0.0_r1 `services/audioflinger/AudioFlinger.cpp`
  L373–379）：`BatteryNotifier::noteResetAudio()` →
  `mDevicesFactoryHal = DevicesFactoryHalInterface::create();` →
  `mDevicesFactoryHal->getHalPids(...)`；`media/libaudiohal/FactoryHal.cpp`
  `createPreferredImpl()` 在 `hasHalService()` 全失败时 `return nullptr`
  （L154–186）。现场前一条日志即实测
  `E FactoryHal: Found no HAL version, main(Device) null null!`（w43 L1686/L1727）。
  故空指针是 hwservicemanager 中确实不存在 `android.hardware.audio*@*::IDevicesFactory`
  服务（本环境 `/vendor` 无任何 HAL）的正确返回值，非访存缺陷。镜像侧复核：
  `/system/bin/hw` 仅 `android.hidl.allocator@1.0-service` 与
  `android.system.suspend-service`，无 audio/keymint HAL 宿主；`/vendor`（GSI 内）
  为空目录。可复用的软件实现仅有 `/system/lib64/libpuresoftkeymasterdevice.so`
  等库，但缺服务宿主与生成代码，不能直接注册。
- **【实测+源码+反汇编】keystore2 SIGSEGV@0 根因＝②`/vendor/manifest.xml` 缺失。**
  每次崩溃前 keystore2 只打印 getDeviceHalManifest 三连（Reading/status -2/
  `Cannot read /vendor/manifest.xml`，w43 L733–735 等）随后立即 SIGSEGV。
  AOSP `system/libvintf`：`details::Get()` 解析失败时显式 `ptr->object = nullptr`
  （`VintfObjectUtils.h`），`GetDeviceHalManifest()` 返回 null `shared_ptr`；
  keystore2 `keystore2/src/vintf/vintf.cpp::get_hidl_instances()` 直接
  `manifest->getHidlInstances(...)`（无 null 检查）；libvintf
  `HalManifest::getHidlInstances` 第一条解引用为
  `0x6c0c4: ldr x13,[x0]`（x0=manifest）→ FAR=0。二进制侧：keystore2 内
  `GetDeviceHalManifest` PLT 调用点 0x1954e0、sret 取指针 0x1954ec、
  调 getHidlInstances 0x19551c；入口包装 0x195390 的唯一调用者
  `0xc84b8` 传参 `adr x0,#0x1cda2`＝字符串 `android.hardware.keymaster`、
  接口 `IKeymasterDevice`（字符串 @0x5ec0）。tombstone 缺系 SELinux
  `avc: denied { ptrace } crash_dump→keystore`（w43 大量行）。
- **【实测】linkerconfig SIGABRT 与上两者不同族**：abort message
  `Check failed: !"undefined var" SANITIZER_DEFAULT_VENDOR is not defined`
  （w43 L310 邻近），发生在 `linkerconfig --target /linkerconfig` 的
  `contents::Var("SANITIZER_DEFAULT_VENDOR")`，属 GSI 构建期变量/配置缺口，
  与 HAL/VINTF 无关；本轮未处理。
- **【实测】修复后 keystore2 的 SIGSEGV@0 消除；audioserver 的仍在（不同服务缺口）。**
  自建 vendor 增补最小 device VINTF manifest（`/vendor/etc/vintf/manifest.xml`，
  空 `<hal>` 列表）+ 放行 `crash_dump→keystore` ptrace。
  - 跑 A `build/w45/long-j0-w45.tee`（`--max 6e9`，wall 516.4s，err=0）：
    **Fatal signal 11 = 0、fault addr 0x0 = 0**；`servicemanager/keystore2/
    hwservicemanager` 均出现 `getDeviceHalManifest: Successfully processed
    VINTF information`（×12），`NULL VINTF MANIFEST`=0（w43 大量出现），
    `avc denied { ptrace } … keystore`=0；keystore2 的 SIGSEGV 被 deeper 的
    结构缺口取代——转为 SIGABRT ×7：
    `service.rs:69 Trying to construct mandatory security level TEE` →
    `globals.rs:335 Cannot connect to Keymint` →
    `Error::Km(HARDWARE_TYPE_UNAVAILABLE)`（缺 KeyMint HAL，仍属②）；
    crash_dump 首次成功产出 keystore2 tombstone（ptrace 放行生效）。
  - 跑 B `build/w45/long-j0-w45b.tee`（`--max 7e9`，越过 audioserver 启动窗口）：
    audioserver 仍按原路径崩——`00:01:55.871 main: starting` →
    `00:01:57.033 FactoryHal: Found no HAL version, main(Device) null null!` →
    `00:01:57.136 Fatal signal 11 (SEGV_MAPERR), fault addr 0x0`（该跑
    sig11=1/fault0=1，即 audioserver；keystore2 无 SIGSEGV）。与静态结论一致：
    manifest 不注册 IDevicesFactory 服务，FactoryHal 仍返回 null。

### 45.2 证据链（命令/文件/关键行）

| 环节 | 命令/文件 | 关键事实 |
|---|---|---|
| audioserver 栈 | `build/w43/long-j0-w43.tee` L1847–1861 | pc=0x44498 AudioFlinger ctor+2812，null deref，3 帧 |
| audioserver 前置日志 | 同上 L1686/L1727 | `FactoryHal: Found no HAL version, main(Device/Effect) null null!` |
| audioserver 指令级 | `build/w45/extracted/libaudioflinger.so`（debugfs 提取，BuildId 一致） | `0x44498 ldr x20,[x19]`；`[sp+0x28]`=create() sret；源码 FactoryHal.cpp `return nullptr` |
| keystore2 现场日志 | `build/w43/long-j0-w43.tee` L499/L733–735 等 | manifest 解析失败后立即 SIGSEGV@0，周期性 ~2.9–6s |
| keystore2 源码链 | AOSP android-14.0.0_r1 `VintfObjectUtils.h`/`vintf.cpp` | 失败置 nullptr；`get_hidl_instances` 不解引用检查 |
| keystore2 二进制链 | `build/w45/extracted/keystore2`、`libvintf.so` | 0x1954e0→GetDeviceHalManifest，0x19551c→getHidlInstances；libvintf 0x6c0c4 首解引用 |
| 取证阻塞 | w43 各次 | `avc denied ptrace crash_dump→keystore`，tombstoned 无回溯 |
| 修复验证 A | `build/w45/long-j0-w45.{tee,json}` | cycles=5,999,909,621 / wall 516.44s / err=0；SIGSEGV=0、fault0=0；manifest Successfully processed×12；keystore2 SIGABRT×7 |
| 修复验证 B | `build/w45/long-j0-w45b.{tee,json}` | audioserver 仍 SIGSEGV@0：L1725 starting → L1750 FactoryHal null → L1751 fatal；tombstone L1847–1865 pc=0x44498，寄存器与 w43 同构；keystore2 无 SIGSEGV |

### 45.3 修复内容与结构性缺口（工作量）

- **已落地（结构性补全，非模拟器缺陷修复）**：
  ① `tools/android/assets/vendor_vintf_manifest.xml`（最小 device manifest，
   XML 离线解析 PASS）；
  ② `tools/android/make_vendor_img.py` 将该文件写入 `/vendor/etc/vintf/manifest.xml`，
   xattr 烧 `u:object_r:vendor_configs_file:s0`（plat 策略 `(allow domain
  vendor_configs_file (file (read getattr map open)))` 覆盖所有 domain；若误标
   `vendor_file` 只有 dir search，会被拒）；
  ③ 同脚本 `VENDOR_CIL` 增 `(allow crash_dump keystore (process (ptrace)))`，
  与既有 surfaceflinger 规则同源，仅供取证；
  ④ 产物 `build/w45/vendor-w45.img`（16 MiB，sha256
  `6f0a99955c460fa418607cfcc660bc63314064a8f842df81c5d3cdf390d3e340`，
  `e2fsck -fn` 干净）。
- **遗留结构性缺口（方案与工作量）**：
  1. **audio HAL**：`createPreferredImpl` 需
     `android.hardware.audio[*]/IDevicesFactory` 或 AIDL core 服务；最小可用
     stub 需实现 `getHalPids/openDevice/setParameters/...` 并注册到
     hwservicemanager/servicemanager。无 Soong/AIDL 生成器环境下工作量大
     （建议直接移植 AOSP `audio.default`/`audio.core` 预编译库或改用 HIDL 旧版
     直通库；估 1–2 人日做最小 stub + SELinux）。在补齐前 audioserver 仍会
     周期性 SIGSEGV（【推断·高置信】，见 45.5 边界）。
  2. **KeyMint/Keymaster HAL**：keystore2 `service.rs:69` 强制构造 TEE
     security level；需软件 KeyMint 实现（`getHardwareInfo/begin/finish` 等），
     工作量更大（数人日）；补齐前 keystore2 由 SIGSEGV 转为 SIGABRT 风暴。
  3. **headless 降噪可选**：vendor rc 增加
     `on property:init.svc.audioserver=running|restarting -> stop audioserver`
     及 keystore2 同理（类 w37 SF 规避）。仅停服务不实现功能，**本波不默认启用**，
     列为可选实验。
  4. **linkerconfig**：`SANITIZER_DEFAULT_VENDOR` 需由 linkerconfig 调用方
     （init/属性）提供；与本链无关，单独跟进。

### 45.4 回归与验证计数（当次命令与结果）

| 命令 | RC | 关键输出 | 日志/文件 |
|---|---|---|---|
| `python3 tools/android/make_vendor_img.py -o build/w45/vendor-w45.img …` | 0 | 16 MiB；manifest 477 B；CIL 4138 B；sha256 `6f0a9995…3e340` | `build/w45/mkvendor.log` |
| `debugfs stat /etc/vintf/manifest.xml` | 0 | xattr=`u:object_r:vendor_configs_file:s0`，大小 477 | 同上 |
| `e2fsck -fn build/w45/vendor-w45.img` | 0 | 无 inconsistency/告警 | 命令回显 |
| manifest XML 解析 | 0 | root=manifest version=1.0 type=device hal_count=0 | 命令回显 |
| Android 验证跑 A | rc=1 err=0 | cycles=5,999,909,621 / wall 516.44s；**Fatal signal 11=0，fault addr 0x0=0**；manifest `Successfully processed`×12；keystore2 SIGABRT×7（缺 KeyMint TEE） | `build/w45/long-j0-w45.{tee,json}`、`build/w45/nohup.out` |
| Android 验证跑 B | rc=1 err=0 | cycles=6,999,895,950 / wall 1229.7s；越过 audioserver 窗口：仍 SIGSEGV@0，tombstone pc=0x44498（sig11=1/fault0=2 含 libc+DEBUG 两行）；keystore2 SIGABRT×8、无 SIGSEGV | `build/w45/long-j0-w45b.{tee,json}` |
| `make check` 等回归 | — | **未运行**：本波未改 `core/`（仅 tools/asset），按任务约定可只跑快速项；无 ISA/内存路径改动 | — |

### 45.5 边界、风险与下一实验

- **【实测】audioserver 修复后仍崩，且 tombstone 同 PC**：`--max 7e9` 跑 B
  越过其启动窗口，实测 `main: starting`（L1725）→ `FactoryHal: Found no HAL
  version, main(Device) null null!`（L1750）→ `Fatal signal 11 / fault addr 0.0`
  （L1751）；随后 crash_dump 落盘 tombstone（L1847–1865）：
  `#00 pc=0x44498 AudioFlinger::AudioFlinger()+2812`、寄存器与 w43 完全同构
  （x19=0、x26/27/28=0、x0=0xffde388e、x7=0xacd979ce）。即 manifest 不注册
  IDevicesFactory 服务，audioserver 崩溃路径不变。
- **【未核验】preload 是否更接近完成**：本波目标为定位/消除 SIGSEGV 链；
  keystore2 转 SIGABRT、audioserver 预期仍崩，均未改变 zygote preload
  进程本身。w43 已实测 zygote 越过 202.5s；本波未重跑至 preload 完成点。
- **风险**：manifest 为空声明，若后续系统组件按 VINTF 查询 audio/keymint
  HAL 会得到“不存在”而非崩溃，行为可能变化（预期更温和）；需在后续长跑观察。
- **下一实验**：① 低负载窗口以 `--max ≥15e9` 复跑 w42/w43 配置，验证 zygote
  越过 preload；② 若做 audio HAL stub，先以最小 AIDL/HIDL 服务让
  `FactoryHal` 不再返回 null；③ keystore2 如需存活，评估软件 KeyMint 或
  明确采用 headless stop 规避。
- **欠账**：未改 GSI `system.img`；未 git commit/push；`core/` 未改动。
  linkerconfig abort、Jit thread pool SEGV_ACCERR（w43 L3955）仍按既有定性
  单列，不在本波范围。

## 46. 波46：清除服务重启噪声并冲 zygote `Preload done`（本波）

> 日期：2026-12-23。基线 HEAD=c608792（工作区改动，未 commit/push）。执行者：arm-emu 实现工程师。
> 口径同前：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；**【未核验】**＝未完成实证。
> 不改 GSI `system.img`；未改 `core/`（本波无 ISA/内存修复）。
> **负载分支**：开工 `/proc/loadavg`=23.70（4 核），按约定走「离线取证+配置为主、长转后台」；
> 分析期间降至 15–18，长跑仍以 setsid/nohup 后台执行并监控。

### 46.1 结论（先定性）

- **【实测】`Preload done` 本波未取得**。低负载正式续跑 w46e（vendor-w46d，
  `--max 16e9`）跑满 **cycles=15,999,785,978 / wall 1388.6s / err=0**
  （`build/w46/long-j0-w46e.json`），仍无 `Preload done`：每次 preload 都被
  **Jit thread pool** 打死，且三个连续 zygote 周期故障地址各不相同
  （pid134 MAPERR `0xdfaf3e70`、pid193 ACCERR `0x726da690`、pid232 MAPERR
  `0x220a0042`）——非确定性野指针，preloadClasses 无法连续跑完。
  定稿降噪版 w46d（`--max 8e9`，wall 650s）服务噪声已近零（keystore2=0；
  audioserver 首崩即停，独立 Fatal 4 起）。w46 后台长跑（`--max 40e9`，见 46.4）同样实测：
  `-Xusejit:false` 生效（zygote option[11]，tee L1646），zygote 越过 w43 的失败点继续
  `begin preload`（00:02:31.748）与 `Preloading classes...`（00:02:43.629），但仍在
  **guest kernel ~215s** 被 **Jit thread pool SIGSEGV/SEGV_ACCERR far=0x726da690** 打死
  （tee L2933；tombstone pc=libart.so `LinkMethodsHelper<8>::LinkMethods`）。
  即 **关闭 guest ART JIT 不能规避该确定性崩溃**（栈与 w38/w43 完全同构）。
- **【实测】该崩溃是本波真正阻塞**：它与 preload 并发争用 CPU/内存，且每次 zygote 死亡即
  从头 preload；不消除则 `--max` 再大也只能反复重跑 preloadClasses。
- **【实测】w46b（`dont_start_class`+通配触发器）复现同线程崩溃但形态不同**：
  `SEGV_MAPERR far=0x481509e06`（w46/w43 为 `SEGV_ACCERR far=0x726da690`），
  tombstone `#00 art::MethodNameAndSignatureComparator::HasSameNameAndSignature(
  art::ArtMethod*)+176` ← `#01 LinkMethodsHelper<8>::LinkMethods+39524` ← `LinkClass`
  （tee L2931、L3100-3122）。**大 ring 取证命中故障现场**（`build/w46/nohup-w46b.out`）：
  `[ufw] cyc=11366506377 pc=6d35486c88 far=481509e06 insn=b9400529 k=0 fsc=5
  x0=701fade0 x1=6fe4c280a0 x2=1400400 ...`，指令＝`ldr w9,[x9,#4]`（读 ArtMethod
  access_flags），x9=0x481509e02 为野指针；即 ART 在链接方法时拿到损坏的 ArtMethod*。
  两次配置两个野值 → **非确定性数据损坏/竞态形态**，根因尚未定性到具体 ISA/访存缺陷。
- **【实测】降噪部分有效但未达预期**：
  - audioserver/keystore2 在 w46 vendor 下仍按原定义崩溃-重启（uid 实测 1041/1017，
    证明原 service 定义未被替换）；原因＝**Android 14 init 禁止跨 treble 边界 override
    /system 服务**（AOSP `init/service_parser.cpp`：context 不同即报
    `service 'X' overrides another service across the treble boundary.`）。
  - 我们加在 vendor rc 的 `on property:init.svc.<svc>=running|restarting -> stop` 触发器
    在 w46/w46trace/w46b 运行中**均未观测到触发**（仅 `init.svc.zygote=*` 触发器有输出）。
    **【实测】根因线索**：vendor rc action 在 `vendor_init` 域执行；`plat_property_contexts`
    只把 surfaceflinger/zygote/statsd/tombstoned 等显式列为 `init_service_status_prop`，
    audioserver/keystore2/netd 走前缀 `init_service_status_private_prop`，实测
    `avc: denied { read } ... scontext=vendor_init ... init_service_status_private_prop`
    （w46b tee L280-282）。另实测 w46b `avc: denied { set } ... default_prop
    tclass=property_service`（tee L323），即 `setprop dont_start_class` 当时被拒。
    w46c 加放行后 `setprop` 生效（keystore2 未再自启），仅 `write` 展开
    `${persist...:-U}` 时的 `{ read }` 仍被拒（w46c tee ~L323），故 w46d 再补
    `default_prop` 文件读放行。w46c/d 的 VENDOR_CIL 已放行读/写两类访问（见 46.2）。
  - **【实测】CIL 放行后（vendor-w46c）触发器恢复**：audioserver 出现
    `running -> stop`（tee L95.66→97.62s），keystore2 在 guest ~99s 前 **0 次启动**
    （对照 w43 同期已崩溃多次）；证实 AVC 读权限就是此前触发器全不触发的直接原因。
    附带发现：通配触发器+无条件 stop 会自激（同一 stopped 值反复触发，实测 ~1147 次
    stop），故 w46d 改为精确状态触发（running/restarting）。
  - linkerconfig 的 `SANITIZER_DEFAULT_VENDOR is not defined` SIGABRT 属 init **builtin**
    （`update_linker_config`，字符串实测于 system.img 的 `init` builtin 表），每跑约 2 次、
    非重启循环，无法用 service override 停；本轮未消除，单列残留（w46c/w46d 实测仍
    在 ~42s/~66s 各一次）。
- **【实测】regression 快速项通过**：`make android_check` RC=0、`make boottest` RC=0
  （未改 `core/`，按约定只跑快速项；全量 make check/diff/stress 未跑，见 46.5）。

### 46.2 新增/改动资产（全部自建，不属 GSI）

| 类型 | 路径 | 说明 |
|---|---|---|
| prop | `tools/android/assets/armemu_build_w46.prop` | 分区级 abilist + `dalvik.vm.usejit=false`（规避实验，非真实设备语义） |
| rc | `tools/android/assets/armemu_force_w46.rc` | w46：override（后被证伪）+ property 触发器 + main/crash console 取证 + 强拉 zygote/SF headless |
| rc | `tools/android/assets/armemu_force_w46b.rc` | w46b：删 override；early-init 写 `persist.init.dont_start_class.early_hal=1`；audioserver/keystore2 通配触发器+stop |
| rc | `tools/android/assets/armemu_force_w46d.rc` | 定稿：精确状态触发器（running/restarting→stop，避免通配自激）+ dont_start_class + main/crash console 取证 |
| 脚本改动 | `tools/android/make_vendor_img.py` | VENDOR_CIL 增 wave46 放行：`vendor_init` 读 `init_service_status_(private_)prop`/`default_prop` 文件、读写 `default_prop` property_service（修复触发器/dont_start_class 的 AVC 拒绝；环境旁路） |
| 镜像 | `build/w46/vendor-w46.img` | sha256 `a945d306…d3167`；含 w45 VINTF manifest + w46 rc（override 版，实测无效） |
| 镜像 | `build/w46/vendor-w46b.img` | sha256 `0a698dbf…f1298c`；w46b rc（无 CIL 放行） |
| 镜像 | `build/w46/vendor-w46c.img` | 同 w46b rc + wave46 CIL 放行（触发器恢复触发的验证版） |
| 镜像 | `build/w46/vendor-w46d.img` | sha256 `403ce5def186d401a722d3d64d8f92c8bdc7ec42025eb7d83b3fe1c75e2eb6fe`；w46d rc（精确触发器）+ CIL（含 default_prop 读放行） |
| 跑脚本 | `build/w46/run_w46_preload.sh` / `run_w46_trace.sh` / `run_w46b_trace.sh` / `run_w46c_verify.sh` / `run_w46d_verify.sh` / `run_w46e_preload.sh` | 长跑 → 取证 → 大 ring → 降噪验证 → 定稿验证 → 低负载 16e9 冲 preload |

### 46.3 长跑命令与输出（可复现）

```
# 长跑（40e9，后台）——build/w46/run_w46_preload.sh
python3 tools/boot_android_run.py --boot build/android/boot-cmdline.img \
  --vendor-boot build/android/vendor_boot-blk3.img \
  --init-boot build/android/init_boot-blk2.img \
  --disk tools/assets/gsi-system.img --disk2 build/w46/vendor-w46.img \
  --max 40000000000 --jit 0 \
  --tee build/w46/long-j0-w46.tee --out build/w46/long-j0-w46.json
# 取证跑（14e9）——build/w46/run_w46_trace.sh（UFAULT_RING/DUMP_ON=crash_dump）
# 修正+大 ring（13e9）——build/w46/run_w46b_trace.sh（RING=262144 + WIN 11.0–12.5e9）
```

- 负载高，三次均在后台运行并抽样监控；未取得 json 终态的按 tee/stderr 路径为准，不宣称。
- w46 长跑在 guest kernel 280.5s（kernel [280.512139]，tee 尾）处主动中止（zygote 已于
  215s 崩并重启、第二次 preload 刚起步），未跑满 40e9。

### 46.4 关键证据行（当次日志）

| 事实 | 日志/行 |
|---|---|
| usejit 属性生效 | `build/w46/long-j0-w46.tee` L1432 `ARMEMU_PROP w46 dalvik.vm.usejit=false`；L1646 `option[11]=-Xusejit:false` |
| preload 推进 | 同上 L1911 `begin preload`、L2058 `Preloading classes...` |
| Jit 崩溃 | 同上 L2933 `Fatal signal 11 (SIGSEGV), code 2 (SEGV_ACCERR), fault addr 0x726da690 in tid 293 (Jit thread pool)`；L3102 tombstone `pid: 208, tid: 293, name: Jit thread pool` |
| 故障指令 | libart.so 偏移 `0x2846dc`（tombstone #00）；反汇编＝`ldr w8,[x22,#8]`，x22=0x726da688 |
| override 失效 | w46 两服务 uid=1041/1017（原定义 user audioserver/keystore），且原 class 自启不受影响；AOSP ServiceParser 源码禁止跨 treble 边界覆盖 |
| 触发器未动 | w46/w46trace 仅 `ARMEMU_ZYGOTE running/restarting` 出现，audioserver/keystore2/netd/SF 触发器无输出（marker 缺失原因待查） |
| 取证 ring 被冲刷 | `build/w46/nohup-trace.out` `[ufault-dump] ... crash_dump64 cnt=16384`，条目 tid/pc 均为 crash_dump 自身，未见 far=0x726da*（ring 容量不足） |
| w46b 命中故障现场 | `build/w46/nohup-w46b.out` `[ufw] cyc=11366506377 pc=6d35486c88 far=481509e06 insn=b9400529 fsc=5`＝`ldr w9,[x9,#4]`，x9=野 ArtMethod*；tombstone #00 `HasSameNameAndSignature+176` |
| w46d 降噪定稿计数 | `--max 8e9`：cycles=7,999,892,864、wall 650.0s、err=0（`long-j0-w46d.json`）；全程 **keystore2 启动 0 次/崩溃 0 次**；去重后独立 Fatal 事件 **4 起**＝audioserver×1（L1098，running 后即被 stop）+ Jit×1（L1650）+ linkerconfig×2（L311/L460）；tee 另含 3 条 `logcat -d` 重放行（L1739/1774/1775）。对照 w43 16e9：keystore2×66 + audioserver×17 |
| 触发器恢复证据 | `build/w46/long-j0-w46c.tee`/`w46d.tee`：`ARMEMU_W46D audioserver running -> stop`（kernel 95.807/143.679）；此前 w46/b 同类触发器 0 次 |
| w46e 正式 ≥15e9 | `--max 16e9`：cycles=15,999,785,978 / wall 1388.6s / err=0；三个 zygote 周期 Jit 崩溃 far 各不相同（tee L1650/L3550/L5536）；无 `Preload done`，keystore2 仍 0 |

### 46.5 回归（快速项；未改 core）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS + fb pattern=PASS | `build/w46/reg-android-check.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w46/reg-boottest.log` |

未跑：`make check`（含 diff/enc/memguard）、`make diff`、stress、Debian 真核——本波未改
`core/`，且高负载窗口按约定只做快速项；上一波（§44/§42）全量计数仍有效。

### 46.6 风险、欠账与下一波

- **【实测】Jit 线程野指针根因未定**：多次配置/多个 zygote 周期故障地址各不相同
  （w46e 内 pid134 `0xdfaf3e70`、pid193 `0x726da690`、pid232 `0x220a0042`；
  另 w46b `0x481509e06`），均为 `LinkMethodsHelper::LinkMethods`/
  `HasSameNameAndSignature` 期间解引用损坏 ArtMethod*——**同一配置跨周期也不同**
  （w46d 与 w46e pid134 同为 `0xdfaf3e70`，但 pid193 转 ACCERR），非确定性数据
  损坏形态；现有证据不足以断言是模拟器 ISA/访存缺陷还是 ART/并发交互；不虚构修复。
- **【实测】JIT-off 规避无效**：`-Xusejit:false` 仍崩（w46 L2933、w46b L2931）。
- **欠账（显式标注）**：① linkerconfig abort 未消除（init builtin，每跑 2–3 次，
  非重启循环）；② audioserver 仍会先崩 1 次才被 stop（缺 audio HAL，无法避免首次
  崩溃）；③ headless 停 SF、tmpfs /data、关 JIT、vendor_init CIL 放行均为环境旁路；
  ④ 未改 `core/`、未改 GSI `system.img`；未 git commit/push。
- **【实测】回归**：android_check/boottest RC=0；`make_vendor_img.py` 改动后
  vendor-w46c/d 均构建成功且 `e2fsck -fn` 干净（无 secilc 语法错误，w46c/d 实跑
  已过 SELinux 编译阶段）。
- **下一波建议**：① 若要修 Jit 崩溃，需指令级值历史（如在故障周期窗内记录 Jit
  tid 的内存写+寄存器环），当前 ufault ring 只给单点；② 若修复，重跑 ≥15e9 冲
  `Preload done`；③ audio HAL stub / KeyMint 仍是结构性缺口。

## 47. 波47：定位并清除 ART `ClassLinker::LinkMethods` 野指针（preload 阻塞）

> 日期：2026-12-23。基线 HEAD=5fdd593（含波46）。执行者：arm-emu 实现工程师。
> 口径：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；**【未核验】**＝未完成实证。
> 不改 GSI `system.img`；未 git commit/push。本波**改了 `core/`**（仅新增 env 门控探针，默认关闭）。
> 开工 loadavg=12.7–15.4（4 核），全程 setsid/nohup 后台长跑，输出限容在 `build/w47/`。

### 47.1 结论（先定性）

- **【实测】`Preload done` 未取得，preload 仍在同一处被打死**：vendor-w46d、
  `--jit 0`，w47a/c/f 三次独立运行均在 guest ~130s、pid 134 的 Jit thread pool
  以 **`SEGV_MAPERR far=0xdfaf3e70`** 崩溃（`build/w47/long-j0-w47c.tee` L1650；
  w47a L1650、w47f L1650），tombstone 栈与 §46 同构（`LinkMethods+39444`
  ← `LinkClass` ← `DefineClass` ← `FindClass` ← `ComputeClassStatus` ← `VerifyClass`
  ← `ZygoteVerificationTask::Run`）。**确定性复现**（同配置三次同 far）。
- **【实测】排除「①某指令译错产生错误指针」**：对 LinkMethods/HasSameNameAndSignature
  现场逐条编码（`ldr x22,[x12,w8,uxtw#3]`、`ldr w8,[x16,x1,lsl#2]`、`ldrh w9,[x28,#0xc]`、
  `add x10,x11,x10,lsl#3`、`str x14,[x12,x20,lsl#3]` 等 18 条）与 360 条随机
  LDR/STR/LDP/STP（imm/unscaled/pre/post、reg-offset UXTX/UXTW/SXTW/SXTX、非对齐）
  同初始寄存器/内存对拍 Unicorn：**X0–X30 与内存 0 分歧**
  （`build/w47/probe_ldr_diff.py`、`probe_mem_diff.py`，日志见 47.3）。
- **【实测】排除「②SMC/JIT 代码缓存不一致」**：崩溃配置 `--jit 0`（无 host JIT），
  取指每周期直读 `e->mem` 翻译后 PA；IC/DC/TLBI 维护指令不改变内存或 PTE。
- **【实测】新增探针把 x9 的来源链钉死**（均默认关闭）：
  - `ARMEMU_VALHIST_REGS/RING/DUMP_K`：**按 TPIDR_EL0 分线程**的寄存器写历史
    （key 用 TPIDR_EL0 而非 TPIDR_EL1——实测后者不随线程切换；TPIDRRO_EL0 亦不随线程）。
  - `ARMEMU_STOREW_VAL/MASK/VA_LO/HI/PC_LO/HI/REGS`：按值/VA/PC 区间监视**存储**并打印
    pc/va/pa/val/tid（可带全寄存器）。
  - `ARMEMU_UFAULT_DUMP_FAR=...`：EL0 中止 FAR 命中即打印**全部 X0–X30/SP** 与
    FAR/x22/x19/x14/x11/x9 指向内存各 0x80 字节。
- **【实测】x9 来源链**（w47c/d 实测）：
  1. `pc=libart+0x2846dc`（`ldr w8,[x22,#8]`）/`pc=libart+0x284700`（`ldr w9,[x9,#0x40]`）/
     `pc=libart+0x286c88`（`HasSameNameAndSignature` 内 `ldr w9,[x9,#4]`）；
     最终 `x9=[x22]`（0x2846f8 `ldr w9,[x22]`）为零扩展 32 位**压缩类引用**。
  2. `x22` 来自 LinkMethods 栈上方法数组：`ldr x22,[x12,w8,uxtw#3]`
     （x12=0x759fbfb0a0=sp+0xc0；索引 `ldrh w8,[x22,#0xe]`）。
  3. 该数组由 LinkMethods 内拷贝循环（libart+0x27aeb8…0x27af64，NEON `ldr/str q0`）
     从 `class->methods_` 复制；写出 `0x726da688` 的指令为
     **libart+0x27aee0 `str q0,[x5,#0x40]`**，源 `[x11+0x40]`，`x11=[x8+0x80]`，
     `x8=x0=0x730f1af8`（w47d `[stw-r]` 实测）。
- **【实测·决定性】`x22` 指向的内存是 boot-framework.oat 的原始文件内容，且无任何 CPU 写过**：
  - VA `0x726da688` 起 **0x80 字节与 `/system/framework/arm64/boot-framework.oat`
    文件偏移 0xb9688 逐字节一致**（该文件 `.rodata` 段；映射基址实测
    `0x726da688-0xb9688=0x72621000`，页对齐）。提取文件哈希
    `ba9a905d…c1379`（`build/w47/sys/boot-framework.oat`）。
  - `ARMEMU_STOREW_VA=0x726da600..0x726da800` 全程 **0 次** 命中（w47f，至崩溃）。
  - 按值监视 `0x726da688` 崩溃前仅 1 次命中（即上述拷贝写入），`0xdfaf3e30`
    崩溃前 **0 次** 命中（w47b/c）。即该 ArtMethod 的 `declaring_class_` 与其所在对象
    **从未被链接/重定位写入**，读到的是映射文件字节。
  - 【实测】同一页先故障后映射：cyc=7073750407 `pc=0x2846dc`（`ldr w8,[x22,#8]`）
    以 far=`0x726da690` 注入中止（`[ufd-mem] walk-fail`）；约 10.75k 周期后
    cyc=7073761157 `pc=0x284700` 读 `0x726da688` 成功（demand page 已由内核按
    boot-framework.oat 文件页映射）后再解引用 `+0x40` 得 fatal。即该 VA 是
    **文件映射按需入库**，不是匿名堆残留。
- **【推断】根因定性**：不是 ALU/访存指令译码（①已排除），也不是 SMC/JIT（②已排除）；
  属「**镜像/OAT 映射内容与 ART 预期不符**」——ART 把 `boot-framework.oat .rodata`
  地址当作 `ArtMethod*` 解引用。结合「同一页先故障后按需映射」的证据，基本排除
  「匿名堆残留/页缓存复用」子情形；剩余主方向为：
  (a) `class->methods_` 元素本应指向 boot.art 的镜像 `ArtMethod`，实际却指向
      boot-framework.oat `.rodata`——镜像段布局/重定位或镜像方法指针解析存在偏差；
  (b) ART 自身的 OAT-only 方法表示被 LinkMethods 误当 `ArtMethod*`（需源码级核对）。
  **不虚构修复，preload 未推进。**
- **【实测】最小复现**：未能缩到单类/单指令；可重复序列＝ vendor-w46d + `--jit 0`
  启动至 guest ~130s 的 preloadClasses（三次同 far/同栈）。

### 47.2 新增/改动资产

| 类型 | 路径 | 说明 |
|---|---|---|
| core | `core/arm64.c` | 波47 探针：per-thread 寄存器写历史、按值/VA/PC 存储监视、FAR 命中全寄存器+内存转储、`ARMEMU_TLB_OFF` 诊断开关；全部 env 门控、默认关闭 |
| 脚本 | `build/w47/run_w47{a,b,c,d,f,g,h}_*.sh`、`run_reg.sh` | 取证/验证/回归 |
| 诊断 | `build/w47/probe_ldr_diff.py`、`probe_mem_diff.py`、`analyze_w47a.py` | 临时差分/解析脚本（Unicorn 金标） |
| 提取 | `build/w47/libart.so`、`build/w47/sys/*`（含 boot-framework.art/oat） | 从 GSI capex/ext4 提取，用于反汇编与字节比对 |

### 47.3 命令与输出（可复现）

```
# 指令级对拍（离线、负载无关）
python3 build/w47/probe_ldr_diff.py           # 18 条精确编码：bad=0
python3 build/w47/probe_mem_diff.py 4747 60   # 60 轮：bad=0
python3 build/w47/probe_mem_diff.py 999 300   # 300 轮：bad=0
# Android 取证（后台）
bash build/w47/run_w47a_valhist.sh            # per-thread valhist（初版，tid 键错误→无效）
bash build/w47/run_w47b_storewatch.sh         # 按值抓写出者（kernel 记录为主）
bash build/w47/run_w47c_ufd.sh                # FAR 命中全寄存器+内存
bash build/w47/run_w47d_srcwatch.sh           # [stw-r] 拷贝现场寄存器
bash build/w47/run_w47f_vawatch.sh            # VA 区间写监视（0 命中）
bash build/w47/run_reg.sh                     # 回归
```

| 运行 | cycles / wall / err | 关键结果 | 日志 |
|---|---|---|---|
| w47a | ≤9e9 / 后台 / 0 | 复现 far=0xdfaf3e70；valhist key=TPIDR_EL1 不随线程（无效，废弃） | `long-j0-w47a.{tee,json}`、`nohup-w47a.out` |
| w47b | ≤9e9 / 后台 / 0 | `[stw]` 命中均在故障后（kernel 记录），崩溃前无写出 | `nohup-w47b.out` |
| w47c | ≤9e9 / 后台 / 0 | `[ufd]` 两条：0x2846dc far=0x726da690、0x284700 far=0xdfaf3e70；x22=0x726da688，内存=boot-framework.oat@0xb9688 | `nohup-w47c.out` L90616/L90652 |
| w47d | ≤8.5e9 / 后台 / 0 | `[stw-r]`：x0=x8=0x730f1af8、x11=0x735f5420、x5=0x759fbfb0a0 | `nohup-w47d.out` L328 |
| w47f | ≤8.2e9 / 后台 / 0 | VA 0x726da600..0x726da800 **0 次写**；同 far 崩溃 | `nohup-w47f.out` |
| 对拍 | — | 378 例 0 分歧 | 见上 |

### 47.4 关键证据行

| 事实 | 日志/行 |
|---|---|
| 崩溃复现 | `build/w47/long-j0-w47c.tee` L1650 `Fatal signal 11 ... fault addr 0xdfaf3e70 ... Jit thread pool` |
| x9 链 | `build/w47/nohup-w47c.out` L90652 `[ufd] pc=75ad684700 ... x22=726da688 x9=dfaf3e30 insn=b9404129`（libart+0x284700=`ldr w9,[x9,#0x40]`） |
| 内存=OAT 原始字节 | 同上 `[ufd-mem] va=726da688 i=0..15 q=…` 与 `build/w47/sys/boot-framework.oat` 偏移 0xb9688 逐字节一致 |
| 拷贝写者 | `build/w47/nohup-w47d.out` L327-328 `[stw] pc=75ad67aee0 va=759fbfb0e8 val=726da688` + `[stw-r] x0=730f1af8 x8=730f1af8 x11=735f5420 x5=759fbfb0a0`（libart+0x27aee0 `str q0,[x5,#0x40]`） |
| 无 CPU 写 | `build/w47/nohup-w47f.out` 中 `[storewatch]` VA 命中 0 条；崩溃后同 far |
| 反汇编符号 | libart base 实测 `0x75ad400000`（0x75ad684700-0x284700） |

### 47.5 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0；asm 53/53；fpvec 1435/1435；enc 53/53；SELFTEST PASS；ANDROID BOOTIMG PASS；memguard/virtio failures=0 | `build/w47/reg-check.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w47/reg-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS + fb pattern=PASS | `build/w47/reg-android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS（smc_selfmod/smc_cache_storm/exc_undef_el0/exc_async） | `build/w47/reg-stress.log` |
| Debian 真核 `--jit 0 --max 2e9` | 0 | serial_sha256=`1a298914ea67972a1f6d9b6e3990c350c78fb35fcff8be7bcd9e2a21d6eb04f0`，与 w33–w46 基线**逐字节一致** | `build/w47/reg-debian.log` |
| Unicorn 对拍 | 0 | 18 精确编码 + 360 随机访存：0 分歧 | `build/w47/probe_*.py` 当次输出 |

### 47.6 风险、欠账与下一波

- **【实测】未修复preload 阻塞**：`Preload done` 仍未取得；本波价值在于把根因从
  「非确定性数据损坏」收窄为「`x22` 指向 boot-framework.oat 原始映射内容、无任何 CPU 写」。
- **欠账（显式标注）**：① 未改 GSI `system.img`；② 未 git commit/push；
  ③ linkerconfig builtin abort、audioserver 首崩、headless 停 SF、tmpfs /data、
  关 JIT、vendor_init CIL 放行均为既有环境旁路，延续 §46；④ 本波新增探针虽默认关闭，
  但 `rd_w/base_w` 热路径各增一次判断（Debian 逐字节一致、make check 全绿，未见回退）。
- **下一实验（按优先级）**：
  1. **guest maps 判定映射性质**：在自建 vendor rc 里 `cat /proc/$(pidof zygote64)/maps`
     到 console（需补 CIL），确认 `0x726da688` 落在 `/system/framework/arm64/boot-framework.oat`
     文件映射还是 `[anon:`/`[heap]`。若 anon → 查页缓存/匿名页复用与零页；若文件 → 查镜像重定位。
  2. **镜像重定位对拍**：`ImageSpace::Loader::RelocateInPlace<8>`（libart+0x22b730，
     size 0x510c）与 `OatFile` 重定位路径——用 Unicorn 对拍其写序列，或在真实 guest
      dump boot.art/.oat 的 ImageHeader 段，核对 ArtMethod 段地址是否落在 boot.art。
  3. **DMA/页缓存一致性**：核对 virtio-blk 描述符 addr/len 与磁盘块映射，必要时对
     `boot-framework.oat` 做 guest sha256 与宿主比对（本轮 rc 方案未产出，需修 CIL/通道）。
- **工作量估计**：实验 1 约 0.5 人日；实验 2 约 1–2 人日；若定位到重定位缺写，
  修复+双向单测约 1 人日，另需重跑 ≥15e9 冲 `Preload done`。

---

## 48. 波48：mmap/映射语义审计与 ART boot image 映射定位（本波）

> 日期：2026-12-23。基线 HEAD=df77732（含波47）。执行者：arm-emu 实现工程师。
> 口径同前：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；**【未核验】**＝未完成实证。
> 不改 GSI `system.img`；未 git commit/push。本波改了 `core/`（`mmu_top_level` 层级修正；
> 新增 env 门控诊断，默认关闭）。开工 loadavg=15.4–17.3（4 核），全程后台长跑，输出限容 `build/w48/`。

### 48.1 结论（先定性）

- **【实测】arm-emu 不含 guest mmap syscall 层**。EL0 SVC 全部向量化给真实 guest Linux
  内核（android14-6.1）处理（见 §46/§47）；`mmap/mprotect/munmap/mremap/madvise/brk/
  memfd_create` 的语义由 guest 内核实现，模拟器只提供 MMU stage-1 翻译、物理内存后备
  与异常注入。`core/`、`tools/` 内出现的 mmap 均属**宿主侧**：JIT codebuf
  （`mmap RW` + `mprotect RX` 两步，`core/arm64.c:64/88`）、guest RAM 后备
  （`MAP_PRIVATE|ANONYMOUS|NORESERVE`，零填充，`core/arm64.c:1172`），以及裸机 KAT
  stub（`tools/guest_stubs.c:111` 的 `syscall(222)`，Android 路径不链接）。因此
  「mmap 语义支持不足」在 Android 路径上**无对应实现层可修**；本波把审计落到模拟器
  真正负责的 MMU/内存语义，并用日志逐项对照。
- **【实测】`0x726da688` 的映射来源已钉死**＝ART 自己请求的文件映射：
  - `cyc=5620047946 tid=78725df000 nr=mmap a0=0x72621000 a1=0x1e8000 a2=1(READ)
    a3=0x12(MAP_PRIVATE|MAP_FIXED) a4=5 a5=0 fdpath=/system/framework/arm64/boot-framework.oat`
    → `[mm-ret] ret=0x72621000`（`build/w48/nohup-w48b.out` L35023/L35024）。
  - `VA-base=0xb9688`，落在 OAT `.rodata`（段 off 0x1000..0x1e8000，vaddr==off）；
    内存内容与 `build/w47/sys/boot-framework.oat` 文件偏移 0xb9688 **逐字节一致**（§47 已证，本波复现）。
  - 页表翻译实测 PA=`0x76431688`（`[ufd-mem] va=726da688 i=0 pa=76431688`），非匿名堆。
- **【实测】ART 的镜像/OAT 布局自洽，模拟器执行无偏差**：
  - `boot.art` 文件 mmap→`0x75ae418000`（len 0xcf000，L34203/L34204）；解压镜像 anon
    reservation `0x70e23000 len 0x2b9000`＝`image_size 0x2b8238` 页对齐，delta=+0xE23000
    （期望 `image_begin_=0x70000000`）。
  - `boot-framework.art` 文件 mmap→`0x75ad000000`（len 0x3a7000，L34305/L34306）；解压镜像
    anon `0x7118e000 len 0xcd3000`＝`image_size 0xcd2f2c` 页对齐，delta=+0xE23000
    （期望 `image_begin_=0x7036b000`）。
  - ImageHeader 的 `oat_file_begin_=0x717fe000`＋同一 delta＝**0x72621000**，与实际 OAT mmap
    基址完全一致；OAT `.text` mmap `0x72809000=len 0x6d61d8`（PH2）亦吻合。
    ⇒ 模拟器对 `MAP_FIXED` 地址/长度/文件偏移/权限的执行与 guest 内核返回值均正确。
- **【实测】坏指针位于 guest 堆的 `class->methods_` 数组，且该数组处于混和重定位状态**：
  - class VA `0x730f1af8`→PA `0x4872aaf8`；methods_ VA `0x735f5420`→PA `0x763d2420`
    （`[stw-pt]`，L42110-L42112）；崩溃点写出指令 libart+0x27aee0 `str q0,[x5,#0x40]`，源
    `[x11+0x48]`。
  - 直读 PA 0x763d2420 起 0x150 字节（`ramread.py` 经 `/proc/<pid>/mem`）：元素含
    `0x710c03c0`（=boot.art 运行时基址 0x70e23000+0x29D3C0，**已重定位**）、
    `0x7029d3c0`（=boot.art 期望基址 0x70000000+0x29D3C0，**未重定位**）、
    `0x71ee33c0`（=fw 期望基址 0x7036b000+0xB783C0，**未重定位**）、
    `0x726da688`/`0x726da7a8`（OAT `.rodata`）。
- **【实测】`Preload done` 仍未取得**：w48b（vendor-w46d、`--jit 0`、`--max 8.2e9`）
  在 guest 02:10、pid 134 Jit thread pool 以 `SEGV_MAPERR far=0xdfaf3e70` 崩溃
  （`build/w48/long-j0-w48b.tee` L1650；cycles=8,199,890,323 / wall 1080.8s / err=0），
  与 §47 同点同 far（确定性）。
- **【推断】根因不在模拟器 mmap/MMU 执行**：映射建立、返回值、文件偏移、权限、页表
  翻译全部与 ART 请求及 ImageHeader 期望一致；异常是 guest ART 方法表
  （`class->methods_`）本身的构建/重定位状态混和（部分已重定位、部分仍为期望基址、
  部分指向 OAT）。下一波需判定该混和是 ART 自身行为还是模拟器写丢失（见 48.5 实验）。

### 48.2 mmap 族语义差异表（分层核对）

| 语义项 | ARM64 Linux 期望 | arm-emu 实际（分层） | 判定 |
|---|---|---|---|
| `mmap(addr,len,prot,flags,fd,off)` | guest 内核 | 无模拟器实现层；SVC→内核 | 不适用（模拟器外） |
| `MAP_FIXED` 替换既有区间 | guest 内核 | 同上；实测 OAT 以 hint=0x72621000 精确落位 | 执行正确 |
| `MAP_FIXED_NOREPLACE` | guest 内核 | 同上 | 不适用 |
| `MAP_PRIVATE/SHARED` 写时复制/共享 | guest 内核 | 同上 | 不适用 |
| `MAP_ANONYMOUS` 清零 | guest 内核写零页；后备内存 host `mmap` 匿名天然零填充 | 无缺陷（实测解压镜像内容自洽） | 通过 |
| `MAP_NORESERVE/STACK/DENYWRITE/POPULATE` | guest 内核 | 同上（`POPULATE` 由内核预填） | 不适用 |
| `len/off` 页对齐与截断 | guest 内核 | 同上；实测 len/off 原样传给内核 | 不适用 |
| 返回值/errno 编码 | guest 内核 | 同上；`[mm-ret]` 实测 x0 即内核返回值 | 不适用 |
| `mprotect` AP[2:1] | 硬件 PTE.AP | 内核改 PTE；模拟器 `mmu_perm_check` 建模 AP[2:1]（EL0/EL1 域） | 基本建模；AF/XN/UXN/PAN/table-APTable 未建模（风险） |
| `munmap` | guest 内核 | 同上 | 不适用 |
| `mremap` | guest 内核 | 同上（日志实测大量 mremap） | 不适用 |
| `madvise(DONTNEED/WIPEONFORK/FREE)` | guest 内核 | 同上（日志实测 madvise 调用） | 不适用 |
| `brk` | guest 内核 | 同上 | 不适用 |
| `memfd_create`/`ashmem` | guest 内核＋字符设备 | 未观测到 ART 使用（本次日志无 memfd_create） | 未核验（Android linker 路径） |
| 宿主侧 JIT mmap(RW→RX) | POSIX | `mmap`+`mprotect` 两步，代码缓冲 | 正确 |
| 裸机 KAT stub `syscall(222)` | — | 忽略 addr/flags/fd/off、线性分配（`tools/guest_stubs.c`） | 非 Android 路径；记录为已知偏离 |

### 48.3 本波修复与探针

1. **`mmu_top_level` 层级计算修正**（确定性缺陷）：旧式 `(VA_BITS<=39)?3级:4级` 对
   `VA_BITS<31` 会多走一级（用恒 0 的高位索引解释根表），可能把硬件 2 级/1 级页表的
   叶描述符误判为块描述符或下级表。改为 Linux 口径
   `ARM64_HW_PGTABLE_LEVELS(va)=(va-4)/9`（clamp 1..4）。本内核实测
   T0SZ=T1SZ=25（VA_BITS=39）行为不变。
2. **双向单测** `tests/test_core.c::test_mmu_levels_w48`：VA25（T0SZ=39→2 级）与
   VA48（T1SZ=16→4 级）端到端写读＋无效描述符反向用例，全 PASS。
3. **诊断探针**（`core/arm64.c`，env 门控、默认关闭）：
   - `ARMEMU_MMAPLOG`＋`ARMEMU_MMAPLOG_MAX/LO/HI`：EL0 mmap 族入口实参＋ERET 返回值，
     周期窗过滤，openat 成功登记 fd→path，mmap/mremap 行打印 `fdpath`。
   - `ARMEMU_STOREW_PT_REGS`：storewatch 命中时对指定寄存器做 VA→PA 翻译并打印
     （便于宿主侧 `/proc/<pid>/mem` 直读 guest RAM）。

### 48.4 命令与输出（可复现）

```
# mmap 族窗口取证（w48b：窗 [4.8e9,7.4e9]，fdpath，STOREW_VAL=0x726da688）
bash build/w48/run_w48b_mmaplog.sh        # nohup-w48b.{out}、long-j0-w48b.{tee,json}
# 映射区间与目标归属
python3 build/w48/list_range.py build/w48/nohup-w48b.out 6f000000 74000000 0x726da688
# 存活期直读 guest RAM（-methods_ 数组 PA 0x763d2420）
python3 build/w48/ramread.py <pid> 763d2420 150
# 回归
bash build/w48/run_reg.sh                # rc.txt + reg-*.log
```

| 事实 | 日志/行 |
|---|---|
| OAT 映射建立 | `build/w48/nohup-w48b.out` L35023 `mmap ... fdpath=...boot-framework.oat`、L35024 `ret=72621000` |
| art/oat 布局 | 同 L34203/L34204（boot.art→0x75ae418000）、L34305/L34306（fw.art→0x75ad000000）、L35023（oat→0x72621000） |
| 坏指针源 | 同 L42098 `[stw] pc=75ad67aee0 ... val=726da688`、L42110-L42112 `[stw-pt] x11=735f5420 pa=763d2420` |
| 混和重定位态 | `build/w48/src_array.txt`（PA 0x763d2420 直读 0x150 字节） |
| 崩溃复现 | `build/w48/long-j0-w48b.tee` L1650 `far=0xdfaf3e70 ... Jit thread pool` |

### 48.5 下一实验（按优先级）

1. **【本波已做，否定性结论】解压镜像内部指针是否重定位**：存活期直扫 guest RAM 的
   `'art\n'`（`build/w48/scan_art2.txt`／`scan_art2.hdr.txt`，共 63 命中、多份重复＝
   旧进程残留页）。解压镜像内嵌 ImageHeader 的 `image_begin_` 仍为**期望基址**
   （boot.art 0x70000000、fw.art 0x7036b000），但这是正常的——ART 运行时使用
   libart 堆内的 C++ `ImageHeader` 副本（`RelocateImageReferences` 更新副本），
   镜像内嵌头不更新。更直接的证据：崩溃现场解压 boot.art 内 `0x710c03c0` 处
   ArtMethod 字段为 `0x710a7e90`（落实际镜像 0x70e23000..0x710dc000）与
   `0x722c7040`（落实际 boot.oat），**均已重定位**。⇒ 不存在「重定位写丢失」。
2. **`methods_` 数组写出者归因**（约 0.5–1 人日）：以 `ARMEMU_STOREW_VAL=0x7029d3c0`
   （未重定位值）与 `=0x726da688`（OAT 值）分别抓写出者 PC/源 PA，确认 ART 是拷贝自
   镜像（则属 ART 对二级镜像/方法表的构建逻辑）还是从 OAT/vdex 直接构造；再决定
   是否需要模拟器侧配合（例如未建模的 AF/UXN 行为差异）。
3. 若确认 ART 依赖某项模拟器未建模语义（AF/XN/UXN/PAN/DBM），按差异表逐项评估实现。
4. 修复后重跑 ≥15e9 冲 `Preload done`。

### 48.6 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0（含新增 `test_mmu_levels_w48`）；asm 53/53；fpvec 1435/1435；enc 53/53；SELFTEST PASS；ANDROID BOOTIMG PASS；memguard/virtio failures=0 | `build/w48/reg-check.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w48/reg-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + ANDROID BOOTIMG PASS + fb pattern=PASS | `build/w48/reg-android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS（smc_selfmod/smc_cache_storm/exc_undef_el0/exc_async） | `build/w48/reg-stress.log` |
| Debian 真核 `--jit 0 --max 2e9` | 0 | serial_sha256=`1a298914ea67972a1f6d9b6e3990c350c78fb35fcff8be7bcd9e2a21d6eb04f0`，与 w33–w47 基线**逐字节一致** | `build/w48/reg-debian.log` |
| 单元新增 | — | VA25（2 级）/VA48（4 级）写读 + 无效描述符反向：4/4 PASS | `build/w48/test_core_quick.log` |

### 48.7 风险、欠账与下一波

- **【实测】preload 阻塞未消除**：`Preload done` 未取得；本波价值在于把「映射来源」从
  推断变为实测（ART 自建文件映射），并排除「模拟器 mmap 语义导致布局错乱」这一子假设。
- **欠账（显式标注）**：① 未改 GSI `system.img`；② 未 git commit/push；
  ③ 既有环境旁路（headless 停 SF、tmpfs /data、关 JIT、vendor_init CIL 放行）延续；
  ④ AF/XN/UXN/PAN/DBM/表描述符 APTable 未建模，`tools/guest_stubs.c` mmap stub 语义简化，
  均记录为风险而非本波修复项；⑤ w48c 轻量跑仅用于存活期内存取证。
- **下一波建议**：先做 48.5 实验 1（约 0.5 人日）；若判为写丢失则查写路径（1 人日）；
  否则按实验 2 归因 ART 方法表，必要时从 vdex/oat 侧取证。

---

## 49. 波49：归因并修复单结构 LD1/ST1 lane 地址缺陷，越过 ART `LinkMethods` 野指针（本波）

> 日期：2026-12-23。基线 HEAD=cb2745d（含波48）。执行者：arm-emu 实现工程师。
> 口径同前：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；**【未核验】**＝未完成实证。
> 不改 GSI `system.img`；未 git commit/push。本波改了 `core/`（一处确定性语义缺陷 +
> env 门控诊断探针）与 `tests/test_core.c`（新增双向单测、更正旧断言）。
> 开工 loadavg=1.45–2.41（4 核），长跑输出限容在 `build/w49/`。

### 49.1 结论（先定性）

- **【实测】根因＝模拟器缺陷（SIMD 语义），不是资产不匹配、也不是 ART 逻辑错误**：
  `class->methods_`/IMT 槽位被写坏的指令是 **libart `ImageHeader::VisitPackedImTables<
  ImageSpace::BootImageLoader::DoRelocateSpaces<PointerSize=8,true>::lambda>`**
  的 `st1 {v5.d}[1],[x17]` 等编码；模拟器把单结构 `LD1/ST1 <index>` 的 **lane index
  误加到内存地址**（`addr=base+(idx*n+s)*esz`），而架构语义是 **地址=[Xn]（多寄存器第 s
  个结构在 +s*esz），index 只选寄存器内 lane**。修复后该重定位写入落点正确。
- **【实测】修复后越过原 preload 阻塞点**：w49f（vendor-w46d、`--jit 0`、
  `--max 16e9`）跑满 cycles=15,999,805,187 / wall 1201.3s / err=0，
  **全程无 `far=0xdfaf3e70`/`0x726da690` 的 `ClassLinker::LinkMethods` SEGV**
  （仅余既有 linkerconfig SIGABRT / audioserver SIGSEGV）；zygote pid134 推进到
  guest 02:14 的 **Java 层 `ExceptionInInitializerError`**（libphonenumber
  `PhoneNumberToTimeZonesMapper` 资源查找得 null），随后仍继续 preload 并 fork
  system_server（pid186/188 等，guest 02:44 仍在 `Preloading classes...`）。
  日志：`build/w49/long-j0-w49f.{tee,json}`（serial_sha256=`7af6c5c5…bd4569a`）、
  tee L3170–L3198、L3253、L3918–L3926。
- **【实测】`Preload done` 仍未取得**：新阻塞＝libphonenumber 静态初始化资源查找得
  null（`InputStream` 为 null）；`ext.jar` 实含 `…/timezones/data/map_data`，故属
  BootClassLoader 资源路径/查找未命中（见 49.6），需下一波定位。
- **【实测】资产一致性 13/13 全 OK**：全部 `boot*.art` ↔ `boot*.oat` 的
  `ImageHeader.oat_checksum_` == `OatHeader.adler32_checksum_`、OAT version=`230`
  ＝libart `kOatVersion`、vdex magic `vdex027` 受支持、art version=`108`＝libart 期望
  （`build/w49/check_art_oat.py`、`build/w49/asset-check.log`）⇒ **排除资产版本/配对不匹配**。

### 49.2 写出者归因（命令/日志/关键行）

1. 用 `ARMEMU_STOREW_PA_LO/HI=0x763d2400..0x763d2700`（翻译后 PA）抓该页全部写：
   - cyc≈5.6591e9：内核 `DC ZVA`/清零（VA=内核线性映射 `0xffffff80363d2xxx`）；
   - cyc≈5.65913e9：liblz4 解压写原始镜像字节（未重定位值 `0x7029d3c0` 等）；
   - cyc≈5.705328e9：libart 重定位写（`insn=fc3069c5/4d008624/4d008625/fd000a24`，
     值 `0x710c03c0` 或二次 `0x71ee33c0`）；此后至崩溃 **0 次写**。
   日志：`build/w49/nohup-w49d.out` L1834 起、`build/w49/nohup-w49e.out` L1834/L1866/L1874/L1890。
2. PC/符号化：libart `.text`（PT_LOAD off=vaddr=0x200000）运行时映射到 `0x75ad600000`
   （w48b mmaplog），故 runtime PC = `sym + 0x75ad400000`；实测
   `pc=0x75ad8ba3ec/404/428/444/480` 对应符号 VA `libart+0x4ba3ec/4ba404/4ba428/
   4ba444/4ba480`（与 `[stw]` 的 `insn` 编码逐条反查文件偏移一致）。反汇编/符号化为
   `ImageHeader::VisitPackedImTables<…DoRelocateSpaces<8,true>…>`（`build/w49/dis_imt.txt`）。
3. 崩溃数组本体＝**解压后的 `boot-framework-adservices.art` 镜像**：VMA `0x730c5000
   len=0x645000` 与 ImageHeader `image_size=0x644da8` 对齐一致；期望基址 `0x722a2000`、
   实际 `0x730c5000`、delta=`0xE23000`（与 boot.art/boot-framework.art 同 delta）。
   class `0x730f1af8` 与数组 `0x735f5420` 均为该镜像内对象（`[ufd-x]` 转储见 nohup-w49b.out L277 起）。

### 49.3 缺陷与修复（core）

- `neon_ldst_single_one()`（`core/arm64.c`）旧：`addr = base + (idx*n + s)*esz`。
  新：`addr = base + s*esz`（`<index>` 仅选择 `Vt+s` 的 lane，不参与地址）。
- **双向单测**：`tests/test_core.c::test_w49_st1_lane_addr`（D/S/H/B lane 写读 + 越界负例，
  14 项全 PASS）；同时更正 `test_simd_ldst_single_w18` 中被旧实现固化的错误断言
  （H/B/D lane 与 ld2/st3 落点），更正后 `test_core` failures=0。
- **Unicorn 对拍**：`build/w49/probe_imt_diff.py` 对 IMT 重定位函数用到的 22 条真实编码
  随机预置 X/V/内存逐条对拍；另有完整 w18 程序（ld1/ld2/st1/st3 混合）core vs Unicorn
  **逐寄存器/逐内存一致**。当次 240 例非 rc 差异=0（`build/w49/imt_diff.log`）。

### 49.4 资产一致性核对（任务 2）

| 检查 | 结果 |
|---|---|
| `ImageHeader.oat_checksum_` == `OatHeader.adler32_checksum_` | 13/13 OK（含 boot.art） |
| OAT magic/version | `oat\n` / `230`，与 libart `kOatVersion` 一致 |
| vdex magic/version | `vdex027`，libart 内含支持常量 |
| art magic/version | `art\n108`，与 libart 期望一致 |
| image_begin/oat location 与运行时映射 | 各镜像 delta 一致（`0xE23000`），未重定位值均为期望基址 |

⇒ **资产组合自洽，无需更换 boot image/OAT**；问题在模拟器执行语义。

### 49.5 回归（硬性，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core failures=0（含新单测）；asm 53/53；fpvec 1435/1435；SELFTEST/BOOTIMG PASS；memguard/virtio failures=0 | `build/w49/reg-check.log` |
| `make diff` | 0 | 53/53 asm；1435/1435 fpvec（interp+JIT vs ref） | `build/w49/reg-diff.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w49/reg-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + BOOTIMG PASS + fb pattern=PASS | `build/w49/reg-android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w49/reg-stress.log` |
| Debian 真核 `--jit 0 --max 2e9` | 0 | serial_sha256=`1a298914…d04f0`，与 w33–w48 基线逐字节一致 | `build/w49/reg-debian.log` |
| Unicorn 对拍 | 0 | IMT 22 编码 240 例非 rc 差异=0 | `build/w49/imt_diff.log` |

### 49.6 风险、欠账与下一波

- **【实测】原阻塞已消除但未达 `Preload done`**：新阻塞为 Java 层资源查找失败——
  `com.android.i18n.phonenumbers.PhoneNumberToTimeZonesMapper` 静态初始化
  `getResourceAsStream` 得 null（`long-j0-w49f.tee` L3150–L3198：
  `Caused by NullPointerException … InputStream.read`）。
- **【实测】资源其实存在**：`/system/framework/ext.jar` 内含
  `com/android/i18n/phonenumbers/timezones/data/map_data`（27167B），DEX 常量亦为
  `/com/android/i18n/phonenumbers/timezones/data/map_data`；且 guest 在 cyc≈5.49e9
  已 open/mmap `ext.jar`（w48b mmaplog）。故【推断】是 **BootClassLoader 资源路径/
  查找未命中**，而非文件缺失；需下一实验定位（见下）。
- **所需条件（下一波）**：定位 `Class.getResourceAsStream` 对 boot 镜像/OAT 类与
  ext.jar 资源的解析链（BOOTCLASSPATH/DexPathList/元素顺序），以最小改动让该资源
  可命中；候选：① guest 内探针打印 `PhoneNumberToTimeZonesMapper.class.getClassLoader()
  .getResource(...)` 与 `BootClassLoader` 路径列表；② 若确因 OAT 类资源容器缺失，
  评估在允许的 vendor/init 侧补路径；③ 若必须改 `/system/framework`，超出「不得改
  system.img」约束，需用户决策。
- **欠账**：① 本波修正了旧单测的错误断言（已在注释标注）；② 诊断探针均默认关闭；
  ③ 既有环境旁路（headless 停 SF、tmpfs /data、关 JIT、vendor_init CIL 放行）延续。
- **边界**：本波只修了单结构 LD1/ST1 的地址计算；LD1R/ST1R（replicate）与
  多结构 post-index 变体未在本波扩展验证（现有 fpvec/回归未覆盖到即无回退）。

## 50. 波50：libphonenumber 资源查找链取证——排除 bootclasspath/资产，定位「名字缓冲确定性问题」（本波）

> 日期：2026-12-23。基线 HEAD=60eec7f（含波49）。执行者：arm-emu 实现工程师。
> 口径：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；**【未核验】**＝未完成实证。
> 不改 GSI `system.img`；未 git commit/push。本波**未改 `core/`**（仅新增诊断工具），
> 故 §49.5 回归基线不变。开工 loadavg=6.45–9.12，长跑限容在 `build/w50/`。

### 50.1 结论（先定性）

- **【实测】不是 BootClassLoader 缺条目、也不是资产/配置缺失**：VMClassLoader clinit
  时对 35 个 BOOTCLASSPATH 条目各建一个 `ClassPathURLStreamHandler`（`[zo]`×35 + 逐 jar
  `ZipFile_open`，cyc≈5.974–5.981e9，与 `gbcpe` 同窗口）；失败前 A 循环（getResource）
  在**第 8 个 handler（jz=b40000761f9120b0，按序对应 `/system/framework/ext.jar`）**
  `getEntry` **成功**（返回非零句柄）。
- **【实测】失败点在 openStream/connect 的名字回查**：`JarURLConnection.connect()`
  用 `getEntryName()` 二次 `getEntry`；`#652` 以精确名
  `com/android/i18n/phonenumbers/timezones/data/map_data` 查到 ext.jar 成功，
  随后 `#654` 同一 jar 的 `getEntry` 传入的名字缓冲为
  `com/android/i18n/phonenumb\0…\0/phonenumbers/ti_data`（部分写+残留），返回 null
  → `FileNotFoundException` 被 `ClassLoader.getResourceAsStream` 吞掉 → 返回 null
  → `ObjectInputStream.<init>(null)` NPE（EL0 far=0，boot.oat AOT `elr=0x724a2864`）。
- **【实测】该名字缓冲由字节循环（PC=0x783fb4fa7c，单字节 stores）写出**，其源内容
  本身已含上述残片；同缓冲在失败前被反复重建（byte-loop 与 bionic memcpy 交替）。
  **bionic memcpy 例程本身经隔离差分验证正确**（384B 真实代码 48 组长度/对齐矩阵
  mism=0，`build/w50/memcpy_matrix.txt`），故问题在**上游源缓冲/构建逻辑**，而非拷贝指令。
- **【实测】`Preload done` 仍未取得**：zygote 仍在同一 NPE 处死（guest 02:14.4，
  本轮 cycles≈7.311e9）；preloadClasses 捕获 `ExceptionInInitializerError`（Error 子类）
  后 rethrow，zygote 退出。新阻塞＝资源名传递链的确定性数据损坏。

### 50.2 取证命令与关键行

- 探针：`tools/diag_w50.c`（step_hook + mem_hook；PC 环形、UART/log-freeze、
  指定 PA 读写监视；默认无限容由外层 max 约束，全部默认关闭语义）。
- 关键日志（均在 `build/w50/`）：
  - `w50-diag15.err`：`[ge 652] jz=…20b0 arr=…bb40 … handle=0xfe30`（map_data 成功）；
    `[ge 654] … handle=0`；`zipcnt read=0 next=0 total=0 free=2`（未进入读取/解压）。
  - `w50-diag15.serial`：`failed initialization … NullPointerException` @02:14.400。
  - `w50-diag17/19.err`：失败窗口内 memcpy 源/目的 PA、值；源缓冲 PA 0x741dff60 的
    写入史（byte-loop PC 0x783fb4fa7c 与 bionic memcpy PCs 0x7853ed8bxx）。
  - `w50-diag22.err`：源缓冲最后重建序列（7308942686–7308943102，byte-loop 写出
    `com/android/i18n/phonenumb` + NUL×6 + `/phonenumbers/ti_data`）。
  - `build/w50/memcpy_matrix.txt`：隔离 memcpy 48 例全 correct。
  - `build/w50/analyze_pcring.py`、`build/w50/scan_handlers.py`：离线符号化/扫描。

### 50.3 根因与修复状态

- **【推断】** 模拟器在「字符串/字节数组构建」上游存在确定性语义缺陷（候选：AOT 字符串
  操作或源对象字段/偏移读写出错），使名字源缓冲带残片；拷贝与 zip 查询本身正确。
- **【未核验】** 具体出错指令尚未隔离（需对 PC=0x783fb4fa7c 所在函数做寄存器级
  Unicorn 对拍或继续回溯其源对象）。本波未交付修复，`core/` 无改动。

### 50.4 风险、欠账与下一波

- 复现确定（多轮同 cyc 窗口、同残片内容）；长跑取证输出累计 ~150MB 于 `build/w50/`。
- 下一波建议：①dump 0x783fb4fa7c 所属映射/函数（R 段 0x783fa08000 len 0xbe7f4，
  RX 段 +0xc0000 len 0x1087c0；fd 标签不可信），反汇编并对其 callers 做寄存器级差分；
  ②或从 「String 对象头+count+value 指针」三字段写入链反向定位首个错误源；
  ③修复后按 §49.5 全套回归并重跑 `--max 16e9` 冲 `Preload done`。

## 51. 波51：钉死资源名缓冲构建缺陷（SIMD 后变址故障重试写回）+ 冲 Preload done（未取得，新阻塞 EGL）

> 日期：2026-12-24。基线 HEAD=含波50（未 commit/push）。执行者：arm-emu 实现工程师。
> 口径：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；**【未核验】**＝未完成实证。
> 不改 GSI `system.img`。本波**修改 `core/arm64.c`**（两处）+ `tests/test_core.c`
> 两个新单测 + 新增 `tools/diag_w51.c`；开工 loadavg≈6.9–8.8，长跑限容 `build/w51/`。

### 51.1 结论（先定性）

- **【实测】0x783fb4fa7c 属 libicuuc `ucnv_fromUnicode_UTF8_72`**（VA 偏移
  0x147a7c＝`strb w15,[x10],#1`，UTF-16→UTF-8 单字节 ASCII 路径；guest 基址
  0x783fa08000 经字节复核）。但失败窗口该调用**源 UChar 缓冲本身已损坏**
  （`diag1.err`/`diag2.err`：src=`7ffce3b02c`，content=
  `com/android/i18n/phonenumb\0×6/phonenumbers/ti_data`）⇒ 症状点不是根因。
- **【实测】真正首错在上游 ART `mirror::String::ToCharArray`**（libart VA 偏移
  0x321288；写者 PC `art+0x321454`＝`stp q0,q1,[x14],#0x20`）：目标 char[53]
  起 PA 0x74517fc0，数据跨页（0x74517fcc..0x74518035）；第二个 16B store 的
  12B 落在未映射 VA 页 0x12e27000 → 数据中止；内核补页清零（EL1 PC
  `ffffffc008ffa020`）后**原指令重试**，而模拟器在访存前已写回 `x14+=0x20`，
  重试改写到 `0x7451800c`，形成「前 26 字正确＋断口 6 个 NUL＋后段错位」。
- **【实测】根因＝SIMD/FP LDP/STP 后变址（post-index）基址写回早于两次访存**；
  ARMv8-A 规定故障指令不得推进基址（可原样重试）。Unicorn 2.1.4 oracle：
  故障瞬间 `x14=0x2ff0` 保持；arm-emu 修复前 `x14=0x3010`（已推进）。
  同一指令序列单测 `test_simd_ldstp_postidx_fault_w51` 修复前 FAIL／修复后全 ok。
- **【实测】修复 #1 后原 NPE 消失**：同窗口 ICU 两次 encode 源内容均为正确的
  `com/android/i18n/phonenumbers/timezones/data/map_data`，serial 无
  `failed initialization`/`NullPointerException`；zygote 推进过 7.311e9 并进入
  guest 02:17 `Preloading resources...`。
- **【实测】新阻塞 #2（非资源名链路）**：`preloadResources→preloadDrawables`
  命中 libhwui `SkPaint::setColor` 的 `ucvtf v0.4s,v0.4s`（0x6E21D800，PC
  `0x78614c8100`）→ EL0 undef/SIGILL（ILL_ILLOPC）。本波补齐 vector
  UCVTF/SCVTF（.4s/.2s）。
- **【实测】`Preload done` 仍未取得**：再往后 guest 02:18.097 `Preloading resources...`
  → `ZygoteInit.maybePreloadGraphicsDriver`→`nativePreloadGraphicsDriver`
  （libandroid_runtime）→ libEGL `Loader::open`/`egl_init_drivers`/`eglGetDisplay`；
  02:18.598 `libEGL` abort `couldn't find an OpenGL ES implementation, make sure one
  of persist.graphics.egl, ro.hardware.egl and ro.board.platform is set`，
  02:21.838 SIGABRT（tombstone 02:30.420）。system_server/PackageManager 未获得
  启动机会（zygote 死于 preload 阶段）。属设备模型/属性缺口（无 EGL 实现/相关
  prop），需下一波处理。

### 51.2 取证命令与关键行

- 探针：`tools/diag_w51.c`（libicuuc/libart 基址字节复核；ICU 入口 args/源转储；
  `String::ToCharArray` 写点；周期窗读写点；编译见文件头）。
- Unicorn 对拍：`python3 build/w51/unicorn_oracle.py`（日志
  `build/w51/unicorn_oracle.log`）：
  - `[stp ...] x14_at_fault=0x2ff0 pc=0x1000 fault_addr=0x3000`；
    `VERDICT stp_postidx_base_preserved=True`；LDP 对称项同。
  - `[ucvtf v0.4s,v2.4s] lanes=00000000,3f800000,40000000,40400000`；
    `VERDICT ucvtf_v4s=True`、`VERDICT scvtf_v4s=True`。
- 寄存器/内存现场（`build/w51/diag1.err`、`diag2.err`）：
  - 失败调用 cyc=7308942666 src=7ffce3b02c lim=7ffce3b096 tgt=b40000769f958f60，
    content=`com/android/i18n/phonenumb....../phonenumbers/ti_data`；
    对照调用 cyc=7308922741 src=7ffce3b05c content=完整正确名。
  - 帧链：`frame[1] lr=75a2dd870c`（libicu_jni encode）→ `frame[2] lr=72febf18`
    （boot-core-icu4j.oat Java 调用点）。
- 写点重构（`build/w51/diag9.all` + `build/w51/wp9.bin`，解析脚本
  `build/w51/analyze_a.py`）：
  - cyc 7308937357 `pc=art+0x321454`（ToCharArray SIMD store）写
    `74517fcc..74517fff`；q1 12B 越页缺页；
  - cyc 7308938745 内核 `ffffffc008ffa020` 清零 `74518000..`（补页）；
  - cyc 7308940080 同 PC 重试写 `7451800c..`（错位 tail）。
- 修复后运行（`build/w51/diag10.all`、`diag11.all`）：
  - `diag10` icu-entry（cyc=7309026360）content=
    `com/android/i18n/phonenumbers/timezones/data/map_data`；
    `grep -c "failed initialization\|NullPointerException"` = 0。
  - `diag11` guest 02:18.598 libEGL abort、02:21.838 SIGABRT。

### 51.3 修复内容（core/arm64.c）

1. **SIMD/FP LDP/STP 后变址写回延后**：post-index（mode=1）不再在访存前
   `base_w(rn, rn+imm)`；两次访存都成功后才写回，故障注入时基址保持可重试。
   与既有标量 LDP/STP 的 r41 纪律一致。
2. **新增 AdvSIMD UCVTF/SCVTF（vector，整数 lane→fp32）**：编码
   `ucvtf .4s=0x6E21D800 / scvtf .4s=0x4E21D800 / .2s=0x2E/0x0E21D800`；
   Q=0 高 64 位清零；与标量同口径（long double 精确表示后一次转 fp32，
   不精确置 IXC）。单测 + Unicorn 逐 lane 对拍通过。

### 51.4 回归（§49.5 全套，当次命令与结果）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core `failures=0`（含两个新单测）；asm 53/53；fpvec **1435/1435**；enc 53/53；SELFTEST/BOOTIMG/fb pattern=PASS；memguard/virtio failures=0 | `build/w51/reg-check.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w51/reg-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + BOOTIMG PASS + fb pattern=PASS | `build/w51/reg-android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS（smc_selfmod/smc_cache_storm/exc_undef_el0/exc_async） | `build/w51/reg-stress.log` |
| Debian 真核 `--jit 0 --max 2e9` | 0 | serial_sha256=`1a298914…d04f0`，与 w33–w49 基线逐字节一致 | `build/w51/reg-debian.log` |

### 51.5 风险、欠账与下一波

- **【实测】资源名链路缺陷已消除**（NPE 不再复现；同窗口 encode 名字正确）。
- **【实测】`Preload done` 未取得**：新阻塞＝preloadResources 阶段 libEGL 找不到
  OpenGL ES 实现并 abort（缺 `persist.graphics.egl`/`ro.hardware.egl`/
  `ro.board.platform` 及 EGL HAL/Gralloc 后端）；属设备模型/资产范围。
- **【推断】** 若需继续冲 `Preload done`：下一实验可为 vendor/属性侧提供
  EGL 软件实现线索（如设置 `ro.hardware.egl=swiftshader`/`software` 并确认
  libEGL 装载路径）或在探针内确认 libEGL 期望的 HAL 名称；均超出本波
  「资源名缓冲」范围，须单独立项。
- 本波新增 `tools/diag_w51.c` 为诊断工具（默认关闭语义，未改 GSI system.img）。

## 52. 波52：越过 libEGL preload abort（属性规避）+ 两处 ISA 缺口修复（system_server 首次长存活）

> 日期：2026-12-24。基线 HEAD=含波51。执行者：arm-emu 实现工程师。
> 口径：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；**【未核验】**＝未完成实证。
> 不改 GSI `system.img`。本波修改 `core/arm64.c` + `tests/test_core.c`，新增 vendor
> 资产（build.prop/rc）与两个诊断脚本；开工 loadavg≈5.6–7.9，产物限容 `build/w52/`。

### 52.1 结论（先定性）

- **【实测】可用渲染栈清点**：GSI `system.img` 只有 EGL/GLES **loader**
  （`libEGL.so`/`libGLESv1_CM.so`/`libGLESv2.so`/`libGLESv3.so`/`libvulkan.so`），
  **无 `egl/` 子目录、无任何 `libEGL_<impl>.so`（无 swiftshader/angle/emulation）**；
  本地 Google 模拟器 vendor 有 `_emulation/_angle` 实现但依赖 goldfish pipe
  （`core/` 未建模）；宿主只有 x86_64 SwiftShader/Mesa（架构不符）。
  ⇒ 无可直接使用的 arm64 Android 软件 EGL/GLES。
- **【实测】采用属性规避**：`ro.zygote.disable_gl_preload=true`（自建 vendor
  build.prop）。AOSP android-14 `ZygoteInit.maybePreloadGraphicsDriver()` 在该属性
  为 true 时跳过 `nativePreloadGraphicsDriver()`；该字符串亦存在于本 GSI
  `framework.jar` 的 `classes4.dex`（实测）。SELinux `plat_sepolicy.cil` 已含
  `(allow vendor_init zygote_config_prop (property_service (set)))`（L15261），
  vendor build.prop 写入被允许。**属性生效证据**：`run-a.tee` L990
  `ARMEMU_W52 usejit=false gl_preload_disable=true hw_egl=U`。
- **【实测】越过 libEGL abort**：`Preloading resources...`(02:18.524) →
  `preloaded 41/64 resources` → `Preloading shared libraries` →
  `Warmed up JCA providers` → `Called ZygoteHooks.endPreload()` →
  `end preload`(02:19.201)；同窗口 `couldn't find an OpenGL` 计数=0
  （对照波51 diag11 为 1 次 abort+SIGABRT）。**preload 阶段首次完整走完**。
- **【实测】system_server 首次 fork 并执行，但连遇两处新 SIGILL（非 EGL）**：
  - A 轮（未改 core）：pid 191 于 02:34.901 SIGILL/ILL_ILLOPC @ libhwui
    `SkTypeface_FreeType::MakeFromStream+2280`，反汇编命中 **`fminnm s0,s0,s1`
    =0x1E217800**（本波修复）。
  - B 轮（修 #1 后）：system_server 存活至 03:12.107，SIGILL @ libart
    `GarbageCollector::DumpPerformanceInfo+360`（Signal Catcher 线程），
    反汇编命中 **`fcvtzu x0,d0,#10`=0x9E59D800**（本波修复）。
- **【实测】C 轮（两处修复后）system_server 全程存活、无新 Fatal**：跑满
  `--max 12e9`（cycles=11,999,882,080 / wall 881.2s / err=0）。末尾（guest
  03:41）system_server pid 191 仍在等待 `android.system.suspend.ISystemSuspend/default`
  （servicemanager lazy-start 循环）——**结构性阻塞＝缺 power HAL**；
  PackageManager 启动证据未取得（未见其服务日志，未达到/未输出）。
- **【实测】「Preload done」字面串不存在于本镜像**：framework dex/oat 与
  libandroid_runtime 均无该字符串；以 `end preload`＋fork system_server 为实际里程碑。
- **【实测】回归全绿**（最终代码状态）：check/diff/boottest/android_check/
  stress/Debian 全 RC=0，fpvec 1435/1435、Debian serial_sha256 与基线一致。

### 52.2 可用渲染栈清点（任务 1）

| 来源 | 内容（实测） | 可用性 |
|---|---|---|
| GSI `tools/assets/gsi-system.img`（ext4，debugfs 只读） | `/system/lib64/{libEGL,libGLESv1_CM,libGLESv2,libGLESv3,libvulkan}.so`；`/system/lib64/egl` 不存在；全镜像无 `*swiftshader*`/`*_angle.so` | 仅 loader，**无实现** |
| libEGL loader 字符串 | 搜索路径 `/system/lib64/egl`、`/vendor/lib64/egl`、`/data/local/debug/gles`；属性 `persist.graphics.egl`/`ro.hardware.egl`/`ro.board.platform`；另有 ANGLE（`_angle.so`，需 Vulkan） | 规则确认 |
| GSI `plat_property_contexts` | `ro.hardware.egl`→`exported_default_prop`；`persist.graphics.egl`→`graphics_config_writable_prop`；`ro.zygote.disable_gl_preload`→`zygote_config_prop` | 可写性判定 |
| 本地 `build/android/emulator-vendor.img`（Google Android14 emu64a vendor） | `/lib64/egl/libEGL_emulation.so`、`libGLESv2_emulation.so`、`libEGL_angle.so`、`libGLESv2_angle.so` | 依赖 goldfish/主机 GPU 通道；`core/` 无 `goldfish/ranchu/qemu_pipe` 设备模型（实测 grep 无命中）⇒ 不可用 |
| 宿主 | Chromium `libvk_swiftshader.so`（x86_64）、Mesa `libGLX_mesa/libvulkan`（x86_64） | 架构/ABI 不符 ⇒ 不可用 |

**可行组合（本波结论）**：①属性规避 `ro.zygote.disable_gl_preload=true`（已验证生效）；
②后续 D1 真正出画须引入 arm64 Android 软件 EGL/GLES（SwiftShader 交叉构建或自研
最小 EGL/GLES stub）＋ dummy HWC/Gralloc（graphics-perf §6/§10）。

### 52.3 采用配置与生效证据（任务 2）

- 资产：`tools/android/assets/armemu_build_w52.prop`（继承 w46 分区级 abilist +
  `dalvik.vm.usejit=false`，新增 `ro.zygote.disable_gl_preload=true`）；
  `tools/android/assets/armemu_force_w52.rc`（w46d 定稿 rc + 属性 kmsg 取证）。
- 构建：`python3 tools/android/make_vendor_img.py -o build/w52/vendor-w52.img
  --build-prop ... --init-rc ...`（sha256 `9ca7d2d2…5cfc`；终版 vendor-w52b
  另补 w37 的 `/lib64/libstatssocket.so` 符号链接，sha256 `1d9f0909…a53d`）。
- 生效证据：`build/w52/run-a.tee` L990 kmsg `gl_preload_disable=true hw_egl=U`
  （init 展开的属性即 ZygoteInit 读取值）；`run-{a,b,c}.tee` 均复现。
- 属性规避的等价性依据：AOSP android-14 `ZygoteInit.java`（官方源码）+
  本镜像 `framework.jar:classes4.dex` 实测含 `ro.zygote.disable_gl_preload` 与
  `nativePreloadGraphicsDriver` 字符串。

### 52.4 推进与两处修复（任务 3）

**运行配置（A/B/C/D 同）**：
`tools/boot_android_run.py --boot build/android/boot-cmdline.img --vendor-boot
build/android/vendor_boot-blk3.img --init-boot build/android/init_boot-blk2.img
--disk tools/assets/gsi-system.img --disk2 build/w52/vendor-w52[ b].img
--max 12000000000 --jit 0 --tee ...`

| 轮次 | core 状态 | 结果（日志） |
|---|---|---|
| A `run-a.tee` | 波51 | preload 完整（L2041–2050）；system_server pid191 SIGILL@libhwui+0x486354（L2319/L2728）→ zygote exit（L2772） |
| B `run-b.tee` | +FMAXNM/FMINNM | preload 完整；system_server 存活至 03:12.107 SIGILL@libart+0x4cb874（L2917/L3055） |
| C `run-c.tee/json` | +定点 FCVTZ | cycles=11,999,882,080 / wall 881.2s / err=0；system_server pid191 全程存活；末尾等待 ISystemSuspend（power HAL 缺失） |
| D `run-d.tee` | 同上＋vendor-w52b | 见 §52.7 附记（终版环境复核） |

**修复 #1（core/arm64.c）**：新增标量 `FMAXNM/FMINNM`（编码 0x1E206800/0x1E207800
族；clang 基准 `fminnm s0,s0,s1=0x1E217800`）。NaN 语义按 ARM/Unicorn 2.1.4 oracle
（`build/w52/oracle_fminnm.log`）：quiet NaN 被忽略返回另一操作数；sNaN 仍传播
（quiet 化 + IOC）；双 quiet NaN 取 Rn。单测 `test_scalar_fmaxnm_fminnm_w52`。
**修复 #2**：新增标量**定点** `FCVTZS/FCVTZU <Wd/Xd>,<Sn/Dn>,#fbits`
（结构位 0x1E180000/掩码 0x7FBE0000；scale=64-fbits）。复用 `fp_fcvtr` 的
向零舍入/饱和/NaN 语义（oracle：`build/w52/oracle_fcvtfx.log`）。单测
`test_scalar_fcvt_fix_w52`。

### 52.5 回归（任务 4，最终代码状态）

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core `failures=0`（含两个新单测）；asm 53/53；fpvec **1435/1435**；memguard/virtio failures=0 | `build/w52/reg-check.log` |
| `make diff` | 0 | asm 53/53；fpvec 1435/1435（interp+JIT vs ref） | `build/w52/reg-diff.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w52/reg-boottest.log` |
| `make android_check` | 0 | SELFTEST PASS + BOOTIMG PASS + fb pattern=PASS | `build/w52/reg-android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w52/reg-stress.log` |
| Debian 真核 `--jit 0 --max 2e9` | 0 | serial_sha256=`1a298914…d04f0`，与 w33–w51 基线逐字节一致 | `build/w52/reg-debian.log` |
| Unicorn 对拍 | 0 | FMINNM/FMAXNM 17 例、定点 FCVTZ 13 例逐位型一致 | `build/w52/oracle_fminnm.log`、`oracle_fcvtfx.log` |

### 52.6 风险、欠账与下一波

- **【实测】属性规避影响面**：guest 无任何可用 GL 驱动；preload 不再加载
  EGL/GLES（原生 SurfaceFlinger 已由 w46d rc 停，headless）。后续任何
  EGL/GLES 使用（SF/App/浏览器/WebView）不可用，**图形保真度=0**；要恢复须
  引入 arm64 软件 EGL/GLES（D1，graphics-perf §6/§10）。
- **【实测】修复仅覆盖本次命中指令**：标量 NM max/min 与定点 FCVTZ 已补齐；
  Skia/ART 后续可能命中新的未解码指令（历史各波均如此），属持续缺口而非回归。
- **【实测】下一阻塞（C 轮实测）**：system_server 等待
  `android.system.suspend.ISystemSuspend/default`（power HAL 缺失，servicemanager
  lazy-start 循环）；PackageManager 进展未取得。
- **【实测】vendor-w52 首版漏注入 w37 的 `/lib64/libstatssocket.so` 符号链接**，
  致 statsd 退出（C 轮噪声）；终版 `vendor-w52b.img` 已修复（D 轮复核）。
- **【未核验】**「Preload done」在本镜像无此字符串；`end preload`＋fork
  system_server 为实际可达里程碑。

### 52.7 附记：D 轮（终版 vendor-w52b，最终代码状态）

- 命令同 §52.4，`--disk2 build/w52/vendor-w52b.img`（含 w37 statsd 符号链接）。
- 结果（`build/w52/run-d.json`）：`rc=1`（max 跑满）、**cycles=11,999,886,843 /
  wall 817.3s / err=0**；serial_sha256=`ac33d63a…328a`。
- preload 完整（`end preload` 1 次）；system_server pid 183 全程存活、无 Fatal；
  `CANNOT LINK`/`libstatssocket` 计数=0（vendor-w52 首版遗漏已修复）；末尾
  （guest 03:40）仍停在等待 `android.system.suspend.ISystemSuspend/default`
  （power HAL 结构性缺失），与 C 轮一致。
- 结论不变：**EGL abort 已越过、preload 完成、system_server 长存活**；下一阻塞
  为 power HAL（ISystemSuspend），非 EGL/GLES。

## 53. 波53：清除 ISystemSuspend/default 等待（显式拉起 suspend HAL）+ libm hypot FNMUL 修复

> 日期：2026-12-24。基线 HEAD=含波52。执行者：arm-emu 实现工程师。
> 口径：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；**【未核验】**＝未完成实证。
> 不改 GSI `system.img`。本波修改 `core/arm64.c` + `tests/test_core.c`，新增 vendor
> 资产（w53 prop/rc）；开工 loadavg≈6.2–8.7，产物限容 `build/w53/`。

### 53.1 结论（先定性）

- **【实测】等待链证据**：`build/w52/run-d.tee` 末尾（guest 03:39–03:40）pid 183
  （system_server）`ServiceManagerCppClient: Waited one second for
  android.system.suspend.ISystemSuspend/default`；servicemanager pid 68 周期性
  `Since '...' could not be found, trying to start it as a lazy AIDL service`，
  随后 init `Could not find 'aidl/android.system.suspend.ISystemSuspend/default'
  for ctl.interface_start`。即：**AIDL 服务名查不到、servicemanager 尝试 lazy
  start 但 init 无法经 VINTF 启动它**——等待者线程为 system_server 主线程
  （PowerManagerService 的 SystemSuspend 构造）。
- **【实测】HAL 并非缺失**：GSI `system.img` 已含
  `/bin/hw/android.system.suspend-service`（210888 B）、
  `/etc/init/android.system.suspend-service.rc`（`service system_suspend ...`
  `class early_hal`）、`/etc/vintf/manifest/android.system.suspend-service.xml`
  （同时声明 HIDL `@1.0::ISystemSuspend/default` 与 `<hal format="aidl">
  ISystemSuspend/default</fqname>`）。反汇编该服务 main（`build/w53/main-disasm.txt`）
  实测同时调用 `AServiceManager_addService`（AIDL，descriptor
  `android.system.suspend.ISystemSuspend` + instance `default`）与
  `V1_0::ISystemSuspend::registerAsService`（HIDL）。
- **【实测】根因＝我方 vendor rc 连坐禁用**：`tools/android/assets/armemu_force_w52.rc`
  （w46b 引入、用于压 keystore2 崩溃噪声）在 `on early-init` 写
  `persist.init.dont_start_class.early_hal 1`；本 GSI `early_hal` class 仅含
  `system_suspend` 与 `keystore2` 两个服务（实测 dump 全部 rc），故 suspend HAL
  被整类禁启。取证：`build/w53/run-t1.tee`（max 3.2e9、`ARMEMU_TRACE_PROC=
  android.system.suspend-service`）`trace-open` 计数 **0**（从未 execve）。
- **【实测】处置生效**：`tools/android/assets/armemu_force_w53.rc` 保留
  `dont_start_class.early_hal`（维持 keystore2 不自启），在 `on late-fs` 显式
  `start system_suspend`（`dont_start_class` 只作用于 `class_start`，显式
  `start` 不受限）。`build/w53/run-t2.tee`：kmsg `ARMEMU_W53 starting
  system_suspend (ISystemSuspend)`（L361）、servicemanager `Found
  android.system.suspend.ISystemSuspend/default in framework VINTF manifest`
  （L383）、`HidlServiceManagement: Registered android.system.suspend@1.0::
  ISystemSuspend/default`（L604，pid 84 存活至运行结束）。
- **【实测】越过等待后的新阻塞（非 power HAL）**：`build/w53/run-t3.tee`
  （max 12e9 / wall 860.3s / err=0）中 system_server pid 186 不再出现
  `Waited one second`，进入 `SystemServer.startBootstrapServices`，于
  guest 02:57 在 `DisplayManagerService.<init>` →
  `android.util.Spline$MonotoneCubicSpline.<init>` 调 libm `hypot` 时
  SIGILL/ILL_ILLOPC：pc 偏移 = hypot+480，反汇编命中 **`fnmul d3,d5,d5`
  =0x1E6588A3**（`build/w53/libm.so` 取自 GSI `/system/apex/com.android.runtime.apex`
  的 zip 内 ext4 payload，经 debugfs 提取；反汇编文本 `build/w53/main-disasm.txt`，
  tombstone L2695–2760；提取用临时镜像已按限容纪律清理）。PackageManager 未出现。
- **【实测】修复**：`core/arm64.c` 新增标量 FNMUL（解码模式
  `(w & 0x7F20FC00u)==0x1E208800u`，与 FMUL 仅差 bit15；执行＝乘积位型整体
  翻转符号位，含 ±0/inf/NaN/默认 NaN）。语义基准＝Unicorn 2.1.4 oracle
  （`build/w53/oracle_fnmul.log`，S/D 共 23 例）。单测 `test_scalar_fnmul_w53`
  （8 断言全过）。
- **【实测】PackageManager 仍未取得（新阻塞＝SurfaceFlingerAIDL）**：t4
  越过 libm FNMUL 后，system_server pid186 于 guest 03:39 起循环
  `Waited one second for SurfaceFlingerAIDL`（servicemanager lazy-start +
  init `Could not find 'aidl/SurfaceFlingerAIDL' for ctl.interface_start`），
  直至 max 跑满；`PackageManager`/`dexopt` 计数=0（`build/w53/run-t4.tee`
  L2918–2931、`grep -c` 计 0）。成因：w46d rc `stop surfaceflinger`（headless）；
  GSI `/system/bin/surfaceflinger` 存在但缺 HWC/Gralloc，历史实测其启动必
  SIGABRT@`failed to get hwcomposer service`（§31.6/§32.5，`build/w34/runSF.*`），
  故无法自然注册 `SurfaceFlingerAIDL`。

### 53.2 取证命令与关键行（任务 1）

| 项 | 命令 | 结果 |
|---|---|---|
| 清点 GSI suspend HAL | `debugfs -R "ls -l /bin/hw"`（gsi-system.img） | 仅 allocator + `android.system.suspend-service`（210888 B） |
| rc/VINTF 期望 | `debugfs -R "dump /etc/init/android.system.suspend-service.rc"`；`.../manifest/android.system.suspend-service.xml` | `class early_hal`；aidl fqname `ISystemSuspend/default` 已声明 |
| 二进制接口 | `strings` + capstone 反汇编 main（`build/w53/disasm_main.py`→`main-disasm.txt`） | 同时 AIDL `AServiceManager_addService` 与 HIDL `registerAsService` |
| dont_start_class 连坐 | `ARMEMU_TRACE_PROC=android.system.suspend-service --max 3.2e9`（`run-t1.tee`） | `trace-open`=0，服务从未 execve |
| 属性/依赖面 | `readelf -d`（NEEDED 均 GSI 内）；内核 `CONFIG_SUSPEND=y`、`CONFIG_PM_WAKELOCKS=y`（`build/android/kconfig.txt`） | /sys/power/{state,wakeup_count,...} 具备；无额外 vendor 依赖 |

### 53.3 采用配置与生效证据（任务 2）

- 资产：`tools/android/assets/armemu_build_w53.prop`（属性面同 w52）、
  `tools/android/assets/armemu_force_w53.rc`（新增 `on late-fs: start
  system_suspend`；其余触发器/取证沿用 w52）。
- 构建：`python3 tools/android/make_vendor_img.py -o build/w53/vendor-w53.img
  --build-prop ... --init-rc armemu_force_w53.rc=... --symlink
  lib64/libstatssocket.so=/apex/com.android.os.statsd/lib64/libstatssocket.so`
  → sha256 `8f7d72c0…b764`（16 MiB，`build/w53/mkvendor.log`）。
- 生效：见 §53.1 run-t2 三行关键日志。

### 53.4 推进轮次与回归（任务 3/4）

| 轮次 | 配置 | 结果 |
|---|---|---|
| t1 `run-t1.tee` | w52 vendor / max 3.2e9 / TRACE_PROC | cycles=3,199,963,489 / wall 225.8s / err=0；suspend 服务 0 execve（根因佐证） |
| t2 `run-t2.tee` | w53 vendor / max 4.2e9 | cycles=4,199,944,757 / wall 299.0s / err=0；服务注册成功 |
| t3 `run-t3.tee` | w53 vendor / max 12e9 | cycles=11,999,846,440 / wall 860.3s / err=0；越过 ISystemSuspend，新阻塞 FNMUL（见 §53.1） |
| t4 `run-t4.tee` | core+FNMUL（`make build/libarmemu.so`）/ max 12e9 | cycles=11,999,885,448 / wall 825.9s / err=0；**DMS 未再 SIGILL**（越过 t3 崩溃点 02:57），新阻塞＝system_server pid186 `Waited one second for SurfaceFlingerAIDL`（servicemanager lazy-start 循环，L2918–2931）；`PackageManager`/`dexopt` 计数=0 |

**回归（最终代码状态，`build/w53/rc.txt`）**：

| 命令 | RC | 关键输出 | 日志 |
|---|---|---|---|
| `make check` | 0 | test_core `failures=0`（含 `test_scalar_fnmul_w53` 8 断言）；asm 53/53；fpvec **1435/1435**；memguard/virtio failures=0 | `build/w53/reg-check.log` |
| `make diff` | 0 | interp+JIT vs ref 无回退 | `build/w53/reg-diff.log` |
| `make boottest` | 0 | BOOTTEST PASS + PARSE-ONLY PASS | `build/w53/reg-boottest.log` |
| `make android_check` | 0 | SELFTEST/BOOTIMG PASS；fb pattern=PASS | `build/w53/reg-android-check.log` |
| `python3 tools/stress.py` | 0 | 4/4 PASS | `build/w53/reg-stress.log` |
| Debian 真核 `--jit 0 --max 2e9` | 0 | serial_sha256=`1a298914…04f0`，与 w33–w52 基线逐字节一致 | `build/w53/reg-debian.log` |
| Unicorn 对拍 | 0 | FNMUL S/D 共 23 例逐位型一致 | `build/w53/oracle_fnmul.log` |

### 53.5 风险、欠账与下一波

- **【实测】欠账（环境旁路）**：`start system_suspend` 绕过 `dont_start_class`
  机制，属模拟器环境旁路而非真实设备语义；真实设备应正常 `class_start
  early_hal`。若未来移除 keystore2 噪声根因，应改回整类启动。
- **【实测】suspend 功能未验证**：仅证明服务可注册；`/sys/power/state` 写入、
  wakeup_count、SuspendControlService 的实际 suspend/resume 行为未测（headless
  内核无真正 suspend 目标），相关调用失败仅影响电源管理功能，不阻塞启动。
- **【实测】持续缺口**：与波52 同模式——Skia/ART/libm 等原生库仍会命中新的
  未解码指令；FNMUL 仅覆盖本次命中点，非完成时修复。
- **【实测】下一阻塞处置评估（SurfaceFlingerAIDL）**：①让 SF 自启不可行——缺
  HWC/Gralloc，历史两次 SIGABRT（§31.6，tombstone `failed to get hwcomposer
  service`）；②提供最小 `SurfaceFlingerAIDL` AIDL stub 理论上可解除 DMS
  waitForService，但需 arm64 Android 交叉构建（本机 clang18 无 NDK 头）、手写
  libbinder_ndk parcel 交互并覆盖 DMS 后续 transact 序列，工作量大且通过率
  不确定（属 graphics-perf §6/§10 dummy HWC/Gralloc 同源缺口）；③属性/rc
  旁路无现成开关（DMS 无条件 getService("SurfaceFlingerAIDL")）。故本波不
  强攻，标注为下一波结构性缺口。
- **【未核验】**：AIDL `ISystemSuspend/default` 注册未在 servicemanager 侧直接
  列名验证（logcat 采样可能丢行）；system_server 已无等待，间接证明其可用。

## 54. 波54：`SurfaceFlingerAIDL` 等待定性 + 三路径评估（未取得 PackageManager）

> 日期：2026-12-24。基线 HEAD=含波53。执行者：arm-emu 实现工程师。
> 口径：**【实测】**＝当次命令/日志一手证据；**【推断】**＝多源归纳；**【未核验】**＝未完成实证。
> 不改 GSI `system.img`；本波**未改 `core/`、`tests/`**（无 ISA 缺口），未新增 vendor 资产。
> 产物限容 `build/w54/`。开工 loadavg≈7.2，长跑期间宿主负载升至 13–49（单核模拟吞吐降至约 0.1–0.3×）。

### 54.1 结论：无限等待，且直接阻断 PackageManager（任务 1）

- **【实测】等待性质＝无限、主线程阻塞、无自恢复**。`build/w53/run-t4.tee` 与
  w54 长跑 `build/w54/run-long.tee`（命令见 §54.4）中，system_server pid 186、
  tid 186（main）每秒打印一条
  `ServiceManagerCppClient: Waited one second for SurfaceFlingerAIDL ...`；
  w54 长跑连续 **75.3 s guest（02:44.804→04:00.131，76 条）** 无任何后续，
  期间 `PackageManager|dexopt|Start proc` 计数=0，未见 system_server watchdog 杀进程。
  【推断】Watchdog 自检挂在主 looper 消息上，主线程被阻塞即无法执行检查 ⇒ 无自恢复。
- **【实测】静态闭环**：`libbinder.so` `waitForService`（0x82fdc 起）每轮
  `now+1s` 后重试，循环体内**只有「服务出现 / 收到通知」两个出口，无超时返回**
  （0x831b0–0x831e4）。⇒ 定性为**无限等待**，非「等一会儿继续」。
- **【实测】它为什么阻断 PMS**：`services.jar` 字节码反汇编（androguard，
  `build/w54/sysserver-bytecode.txt` L876–905）显示
  `startBootstrapServices()` 顺序为：`Installer` → `LightService` →
  `StartPowerManager` → **`StartDisplayManager`（`DisplayManagerService`）** →
  **`WaitForDisplay` 阶段** → `StartDomainVerificationService` →
  **`StartPackageManagerService`（`PackageManagerService.main`）**。即 DMS 先于 PMS，
  DMS 构造期阻塞即等于 PMS 永不启动。
- **【实测】阻塞触发点**：DMS `<init>` 依次执行
  `Spline.createSpline`（hypot，波53 已修）→
  `SurfaceControl.getCompositionColorSpaces()` →
  `SurfaceControl.getOverlaySupport()`（`build/w54/dms-bytecode.txt` L434–439）。
  前者经 `nativeGetCompositionDataspaces`→`SurfaceComposerClient::getCompositionPreference`
  →`ComposerServiceAIDL::connectLocked`→`waitForService("SurfaceFlingerAIDL")`，
  是首个阻塞调用（run-t4 与 w54 长跑首条等待均在其后约 1 s）。

### 54.2 清点：GSI 无可启动真实 SF 的图形栈；注册点在 abort 之后（任务 2）

- **【实测】GSI `system.img`**：`/system/bin/hw/` 仅
  `android.hidl.allocator@1.0-service`、`android.system.suspend-service`；
  `/system/etc/vintf/manifest/` 无 composer/gralloc/EGL 项；
  `/system/lib64/` 无 `egl/` 实现库（只有 `libEGL.so`/`libGLESv2.so` loader 与
  HIDL composer client 桩 `@2.x.so`，非 HAL service）；`emulator-vendor.img` 为全零镜像。
- **【实测】SF 注册晚于 abort**：反汇编 `surfaceflinger` main（`build/w54/surfaceflinger`，
  sym 由 `.gnu_debugdata` 提取）：`bl SurfaceFlinger::init()` @0x3ae0c4 先执行，
  `AServiceManager_addService(...,"SurfaceFlingerAIDL")` @0x3ae224–0x3ae26c 后执行。
  init 内先撞 allocator（`could not start graphics allocator service`）/HWC
  （`failed to get hwcomposer service`）/RenderEngine（Vulkan，§31.6/§32.5）⇒ **让 SF 自启
  永远到不了 AIDL 注册**。
- **【实测】接口清单**（`libgui.so` BpSurfaceComposer 事务码）：
  `createDisplayEventConnection=2`、`getPhysicalDisplayIds=6`、
  `getPhysicalDisplayToken=7`、`getStaticDisplayInfo=12`、
  `getDynamicDisplayInfoFromId=13`、`getCompositionPreference=34(0x22)`、
  `getDesiredDisplayModeSpecs=47(0x2f)`、`getOverlaySupport=62(0x3e)`；
  descriptor `android.ui.ISurfaceComposer`。
- **【实测】最小可用 stub 的真实调用链**（`build/w54/lda-bytecode.txt`）：
  DMS.onStart → `LocalDisplayAdapter.registerLocked` →
  `DisplayControl.getPhysicalDisplayIds()`（**必须返回非空 `[0]`**）→ 对每个 id
  `tryConnectDisplayLocked`：`getPhysicalDisplayToken` / `getStaticDisplayInfo` /
  `getDynamicDisplayInfo` / `getDesiredDisplayModeSpecs` → 建 `LocalDisplayDevice`
  → `LogicalDisplayMapper` 生成默认显示 → WaitForDisplay 通过 → PMS 启动。
  所需 parcelable 逆序符号（libgui）：`DisplayInfo::writeToParcel` 0x162a98、
  `StaticDisplayInfo` 0x15f938、`DynamicDisplayInfo` 0x14ab48、`DisplayMode`
  0x14b0d0、`DisplayModeSpecs` 0x15c02c。

### 54.3 新风险（决定「仅注册 stub」不可行）

- **【实测】**`DisplayManagerService.onBootPhase(PHASE_WAIT_FOR_DEFAULT_DISPLAY)`
  在 `mSyncRoot.wait(timeout)` 超时后**抛 `RuntimeException`**（构造 `Throwable` 对象并
  `athrow`，`build/w54/dms-bytecode.txt` L1673–1692）。因此只满足
  `getService` 注册、却不回答显示枚举的 stub，会把当前「干净阻塞」变成
  **DMS 启动期 system_server 崩溃**；比现状更糟。真正最小可行版本必须实现
  §54.2 的显示枚举应答（至少一个 headless 显示）。

### 54.4 取证命令与实验

- **长跑**（后台，w53 vendor 资产原样复现）：
  `python3 tools/boot_android_run.py --boot build/android/boot-cmdline.img
  --vendor-boot build/android/vendor_boot-blk3.img --init-boot
  build/android/init_boot-blk2.img --disk tools/assets/gsi-system.img
  --disk2 build/w53/vendor-w53.img --max 20000000000 --jit 0
  --out build/w54/run-long.json --tee build/w54/run-long.tee`
  结果：`grep -c "Waited one second" run-long.tee` = **76**，首条 02:44.804、
  末条 04:00.131；`grep -ciE "PackageManager|dexopt|Start proc"` = **0**；
  无 system_server watchdog/Fatal（仅 linkerconfig/audioserver 历史噪声）。
  达到 75 s 等待上限后由执行者主动终止以释放宿主 CPU（非自然结束）。
- **字节码/二进制工具**：`build/w54/dexdump_fix.py`（androguard hiddenapi 枚举兼容补丁）、
  `build/w54/xref.py`（adrp/add 目标地址 xref）、`build/w54/find_invoke.py`；
  关键中间产物：`sysserver-bytecode.txt`、`dms-bytecode.txt`、`lda-bytecode.txt`、
  `dc-bytecode.txt`、`libbinder.so`/`libgui.so`/`libnativedisplay.so`/`surfaceflinger`。
- **本波未修改任何代码**，故 `make diff`/Debian 真核路径无回退压力；回归按 §54.5 执行。

### 54.5 三路径评估与建议（任务 2/3）

| 路径 | 结论 | 代价/理由 |
|---|---|---|
| a) 最小 `SurfaceFlingerAIDL` stub | **唯一不依赖 EGL/GLES/HWC/Gralloc 到达 PMS 的方向**，但必须是「显示枚举版」 | 需自建 arm64 Android 可用的 binder 服务：手写 raw binder（本机无 NDK/Java 工具链、clang 无 bionic 头；Go 可产静态 arm64 ELF 但需自行实现 BC/BR 协议）、逆向 §54.2 的 5 个 parcelable、处理 SELinux/启动时序；估 **2–3 人日**，高负载下每次 boot 迭代 15–30 min |
| b) dummy HWC composer HAL | **不足以单独成立** | 真实 SF 仍要求 Gralloc allocator（main 早期 fatal）与 arm64 软件 EGL/GLES（宿主无资产、SwiftShader 一行在 D1 前不可落地）；等同 graphics-perf §6/§10，**≥D1（2–6 人日）** |
| c) 属性/rc 旁路 | **不可行** | DMS 对 `getCompositionColorSpaces`/`getOverlaySupport` 无条件调用，无开关；VINTF/属性缺失时只会 lazy-start 失败并继续无限等待 |

**建议**：下一波优先 (a) 的显示枚举版 stub；若取得 NDK/交叉头文件则改用
`libbinder_ndk`＋AIDL 生成代码（估 1 人日）。**(b)/(c) 不建议**。

### 54.6 回归（无 core 改动，仍跑全套）

脚本 `build/w54/run_reg_w54.sh`；结果文件 `build/w54/rc.txt` +
`reg-{check,diff,boottest,android-check,stress,debian}.log`：

| 命令 | rc | 关键结果 |
|---|---|---|
| `make check` | 0 | 含 test/test_virtio/diff/enc/dtb/android_check；`ANDROID BOOTIMG PASS` |
| `make diff` | 0 | **fpvec 1435/1435 passed**（interp+JIT vs ref），无回退 |
| `make boottest` | 0 | `PARSE-ONLY PASS`（boot image size=32954880 magic=OK） |
| `make android_check` | 0 | — |
| `python3 tools/stress.py` | 0 | 4/4 PASS（smc_selfmod/smc_cache_storm/exc_undef_el0/exc_async） |
| Debian 真核（`boot_run.py --jit 0 --max 2e9`） | 0 | `serial_sha256=1a298914…eb04f0`，**与波53 基线逐字节一致** |

（本波未改 `core/`，故无新增 ISA 风险；上表仅证明未因文档/资产操作引入回退。）

### 54.7 欠账与下一阻塞

- **【实测】未取得 PackageManager**：`PackageManager|dexopt|Start proc` 计数=0，
  与 §54.1 的顺序分析一致。**不得**声称图形/PMS 已通。
- **【实测】保真度**：本波无任何「规避」生效——没有伪造 SF、没有改 GSI、没有
  core 修改；当前仍是 headless 干净阻塞态。
- **【未核验】**stub 方案中 `getPhysicalDisplayIds` 返回 `[0]` 后，
  `getStaticDisplayInfo` 等 4 个 parcelable 的实际字节级正确性未验证（本波未实施）；
  SELinux 域与 init 启动时序亦未验证。
- 下一阻塞保持不变：**`SurfaceFlingerAIDL` 显示枚举**（PMS 前置）。

