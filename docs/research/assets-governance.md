# arm-emu 大体积 / 外部资产治理方案（只读分析）

> 分析日期：2026-12-13（只读盘点，未删除/移动/修改任何既有文件）
> 范围：项目目录 `arm-emu/`（项目根目录）
> 关联：`docs/research/audit.md` §3、§8.1-R4；`docs/PLAN-NEXT.md` TD-07 / R9

---

## 0. 结论摘要（TL;DR）

- 项目实测 **6,483,674,245 B（6.48 GB）**，其中 `tools/kernel-db/` 独占 **6,405,616,060 B（5.97 GiB，98.8%）**，且已被 `.gitignore` 排除、不受版本控制。
- `kernel-db/` 内部是「两个 deb + 一份完整解包」的三重冗余：两个 deb 共 **859,847,120 B**，解包目录 `pkg/` 另占 **5,545,768,940 B**；`pkg/usr/lib/debug`（4.9 GB）本身可从 dbg deb 随时 `dpkg-deb -x` 重建。
- 源码（`core/`、`cli/`、`tests/`、`tools/*.py|c|sh`）对 `kernel-db` **零引用**（grep 实测为空）；`make check && make boottest` 的最小外部资产只有 **1 个文件：`build/Image`（32,954,880 B）**。
- 建议：`kernel-db/` 移出项目目录/改为按需下载 + sha256 锁定；`build/` 保持全忽略但引入产物哈希/时间戳纪律；新增 `tools/fetch-assets.sh`（仅设计，未创建）。
- 清理收益：只删解包可释放 **5.55 GB**；整目录按需化可释放 **6.41 GB**，项目稳态体积从 6.48 GB 降到约 **78 MB**（不含按需下载部分）。

---

## 1. 盘点（只读实测）

### 1.1 顶层构成

`du -sb`（apparent size，逐目录串行统计）：

| 路径 | 字节 | 说明 |
|---|---:|---|
| `.`（合计） | 6,483,674,245 | 约 6.48 GB |
| `tools/kernel-db/` | 6,405,616,060 | 5.97 GiB，git 忽略 |
| ├ `pkg/`（解包） | 5,545,768,940 | 5.17 GiB |
| │ ├ `pkg/usr/` | 5,218,203,611 | 其中 `usr/lib/debug/` = 5,189,281,965（4.83 GiB） |
| │ ├ `pkg/lib/` | 294,319,042 | 模块树（来自 unsigned 包） |
| │ └ `pkg/boot/` | 33,246,287 | vmlinuz/config/System.map（占位） |
| ├ `linux-image-…-dbg_6.1.176-1_arm64.deb` | 800,336,016 | 带符号 dbg 包 |
| └ `linux-image-…-unsigned_6.1.176-1_arm64.deb` | 59,511,104 | 官方镜像包 |
| `build/` | 68,724,491 | git 忽略；含 Image 33 MB + 日志 14 MB + 二进制 |
| `.git/` | 8,039,107 | 跟踪库本体 |
| `docs/` | 360,551 | 全部文档（含 research） |
| `tests/` | 167,963 | |
| `core/` | 169,669 | |
| `cli/` | 6,803 | |
| `tools/programs/` | 8,152 | 裸机测试汇编 |

> 注：`du -sh` 块大小统计下 `build/` 显示 68M、`.git/` 12M，与上表 apparent size 属正常差异。

### 1.2 最大资产 Top5（按占用排序）

| # | 资产 | 大小 | 来源 | 用途 | 是否 `make check && make boottest` 必需 |
|---|---|---:|---|---|---|
| 1 | `tools/kernel-db/pkg/usr/lib/debug/`（目录） | 4.9 GB | dbg deb 解包 | `addr2line`/capstone 反汇编带符号 `vmlinux`、逐模块 `.ko` | ❌ 否（仅人工诊断） |
| 2 | `tools/kernel-db/linux-image-…-dbg_6.1.176-1_arm64.deb` | 764 MiB | Debian 官方/tuna 镜像 | 重建 `pkg/` 的压缩源 | ❌ 否 |
| 3 | `tools/kernel-db/pkg/usr/lib/debug/boot/vmlinux-6.1.0-50-arm64` | 299 MiB | 同上（解包产物） | 内核 PC 符号化 | ❌ 否 |
| 4 | `tools/kernel-db/pkg/usr/lib/debug/lib/modules/…/amdgpu.ko` | 226 MiB | 同上 | 驱动符号（基本用不到） | ❌ 否 |
| 5 | `tools/kernel-db/pkg/usr/lib/debug/lib/modules/…/nouveau.ko` | 194 MiB | 同上 | 驱动符号（基本用不到） | ❌ 否 |

单文件 >50MB 全量清单（`find -size +50M`，仓库内共 7 个，全部位于 `tools/kernel-db/`）：

| 文件 | 大小 |
|---|---:|
| `linux-image-6.1.0-50-arm64-dbg_6.1.176-1_arm64.deb` | 764 MiB |
| `pkg/usr/lib/debug/boot/vmlinux-6.1.0-50-arm64` | 299 MiB |
| `pkg/usr/lib/debug/lib/modules/6.1.0-50-arm64/kernel/drivers/gpu/drm/amd/amdgpu/amdgpu.ko` | 226 MiB |
| `pkg/usr/lib/debug/lib/modules/6.1.0-50-arm64/kernel/drivers/gpu/drm/nouveau/nouveau.ko` | 194 MiB |
| `pkg/usr/lib/debug/lib/modules/6.1.0-50-arm64/kernel/drivers/net/ethernet/mellanox/mlx5/core/mlx5_core.ko` | 99 MiB |
| `linux-image-6.1.0-50-arm64-unsigned_6.1.176-1_arm64.deb` | 57 MiB |
| `pkg/usr/lib/debug/lib/modules/6.1.0-50-arm64/kernel/drivers/gpu/drm/radeon/radeon.ko` | 53 MiB |

> `build/` 中最大文件为 `build/Image` 32,954,880 B（33 MB），未达 50 MB 阈值，但未来自建/下载产物必须有上限约束（见 §3.5）。

### 1.3 版本控制状态（`git status --ignored --porcelain`）

```
 M tools/diag_r50f.c
 M tools/t_r50d.c
?? docs/PLAN-NEXT.md
?? docs/research/
!! .local-tools/
!! build/
!! tools/__pycache__/
!! tools/kernel-db/
```

- 受跟踪文件 122 个，最大跟踪文件 `core/arm64.c`（124 KB）——**源码本体不足 1 MB**。
- `docs/research/` 尚未纳入版本控制（本报告即写入该目录），属于待提交内容而非垃圾。
- `.local-tools/` 被忽略并非顶层 `.gitignore` 生效，而是其内部 `local/.gitignore`、`artifacts/.gitignore` 各自写了 `*`；`git check-ignore -v` 已确认。属于“意外忽略”，建议显式声明。

### 1.4 现有 `.gitignore` 逐条评估

现状：

```
build/
__pycache__/
*.o
*.bin
*.so
*.dtb
tools/kernel-db/
```

| 条目 | 评价 |
|---|---|
| `build/` | ✅ 方向正确，构建产物全忽略；⚠️ 过于粗放，导致 `build/` 下所有验收日志（549 个 `.log/.err/.ts`，共 14 MB，`audit.md` 引用的证据链）也永久不可跟踪，且未来若把源码/夹具放进 `build/` 会被静默吞掉。 |
| `__pycache__/` | ✅ 合理。 |
| `*.o` / `*.so` | ✅ 合理（覆盖 `build/libarmemu.so` 等）。 |
| `*.bin` | ✅ 合理（覆盖 `test_kernel.bin`、裸机 `*.bin`）；⚠️ 也会命中未来可能想入库的 `tests/fixtures/*.bin`，需要时为夹具加 `!` 例外。 |
| `*.dtb` | ✅ 合理（`board.dtb` 由 `mkdtb.py` 生成）。 |
| `tools/kernel-db/` | ✅ 唯一正确的大资产防线；⚠️ 只“忽略”不“供给”——没有下载脚本/校验和，新环境无法复现（audit G11 / R4 已记录）。 |
| （缺失） | ❌ 未声明 `.local-tools/`；❌ 未防 `*.deb / *.gz / *.cpio* / *.img / *.vmlinuz* / *.vmlinux*` 等外部下载物散落别处；❌ 无 `*.tar.*` 类归档防护。 |

---

## 2. 资产获取途径梳理（现状 = 无脚本、无锁定）

实测比对与文档交叉验证：

| 资产 | 获取途径（现状） | 可复现性 |
|---|---|---|
| `build/Image`（32,954,880 B） | Debian `linux-image-6.1.0-50-arm64-unsigned_6.1.176-1_arm64.deb` 中 `boot/vmlinuz-6.1.0-50-arm64`；`cmp` 实测与该 deb 解包文件**逐字节相同** | 手工下载，未锁定 |
| `tools/kernel-db/*.deb` ×2 | Debian 官方池 / tuna 镜像手工下载（README §镜像源） | 手工，未锁定 |
| `tools/kernel-db/pkg/` | 对上述 deb 手工 `dpkg-deb -x`（`usr/lib/debug` 4.9 GB + `lib/modules` 292 MB + `boot` 32 MB） | 可由 deb 重建，纯冗余 |
| `build/l4/busybox-static_1.38.0-3+b2_arm64.deb`（858,068 B） | `deb.debian.org`（HANDOFF:141 记录了 SHA256，与本次实测一致） | 半锁定（仅文档） |
| `build/rootfs.cpio.gz`（1,030,528 B） | `tools/mkrootfs.py --busybox <busybox ELF> --init tools/init-l4.sh` 生成 | 可重建（依赖 busybox ELF） |
| `build/board.dtb` / `build/test_kernel.bin` | `tools/mkdtb.py` / `clang + tools/linkbin.py` 生成 | ✅ 已在库工具链，可复现 |

**实测 SHA256（本次只读计算，可作为锁文件初始值）**：

```
b5f01ec0a57e79688872e432bd21767a3f7faa2f3c5c299fe244eb97c23a6030  linux-image-6.1.0-50-arm64-dbg_6.1.176-1_arm64.deb (800,336,016 B)
31ba9c41615c6e3a2c5397671ecd169af9822871cf19a6ac711d56b39833bd08  linux-image-6.1.0-50-arm64-unsigned_6.1.176-1_arm64.deb (59,511,104 B)
da023e41eb0d54659075cf9e007e14b8188fa13341ac8af7204676122c02a068  build/Image == boot/vmlinuz-6.1.0-50-arm64 (32,954,880 B)
1b094307f3d13b2b15841cf42ba2c8610e8f9b7fa1fbe141f762442e609bc89e  build/l4/busybox-static_1.38.0-3+b2_arm64.deb (858,068 B)
```

依赖关系结论（grep 实测）：

- `core/ cli/ tests/ tools/*.[chpygo]` 中 **没有任何** `kernel-db` 引用 → dbg 资产纯属诊断基础设施，不参与构建/测试。
- 唯一硬依赖是 `Makefile` 的 `boottest` 目标：`./build/test_boot build/Image $(DTB) --parse-only`。

---

## 3. 治理方案（设计，不实施）

### 3.1 分类矩阵

| 类别 | 资产 | 处置 |
|---|---|---|
| **A. 必须版本控制** | `core/` `cli/` `tests/` `tools/`（含全部脚本/探针源码）`docs/`（含本报告）`.gitignore` `Makefile` | 保持现状；`docs/research/` 应尽快提交，避免证据文档长期游离 |
| **B. 按需下载 + sha256 锁定** | `build/Image`（boottest 最小依赖）、dbg deb（诊断）、busybox deb（L4 rootfs） | 从 Debian 池下载；哈希/尺寸写入 `tools/assets.lock`；由 `tools/fetch-assets.sh` 校验后落盘/解包 |
| **C. 必须忽略（永不入库）** | `build/**`（生成物+日志）、`tools/kernel-db/**`、`tools/__pycache__/`、`*.o/a/so/bin/dtb`、`.local-tools/**` | 维持忽略；补充外部下载物扩展名防护 |
| **D. 本地证据，不入库但不建议删** | `build/*.log/.err/.trace`（audit 证据链） | 保留本地；建议定期归档到项目外或 `docs/research/audit/` 精选快照 |

### 3.2 `.gitignore` 建议条目（建议稿，不替你改）

```gitignore
# ---- 构建产物：全部不入库 ----
/build/*
!/build/.gitkeep                 # 需要保留空目录时启用（可选）
# 若要让个别验收日志可跟踪，逐条放行，例如：
# !/build/audit-check.log

# ---- Python ----
__pycache__/
*.py[cod]

# ---- 编译产物 ----
*.o
*.a
*.so
*.bin
*.dtb

# ---- 外部下载资产（按需 fetch，sha256 见 tools/assets.lock） ----
/tools/kernel-db/
/tools/cache/
/downloads/
*.deb
*.udeb
*.cpio
*.cpio.gz
*.img
*.iso
*.vmlinuz*
*.vmlinux*
*.tar
*.tar.xz
*.tar.zst

# ---- 工具链本地状态（显式声明，替代当前嵌套 .gitignore 的意外忽略） ----
.local-tools/

# ---- 可选：散落的探针 trace/log（build/ 已整体覆盖） ----
*.trace
```

注意事项：

- `*.deb` / `*.gz` / `*.tar*` 属于“全局扩展名”强规则，若将来确需入库小体积夹具，用 `!tests/fixtures/xxx.bin` 白名单放行；本仓库当前无此冲突。
- 不建议把 `build/` 改成逐文件白名单式忽略——维护成本高于收益；保持“目录级忽略 + 例外放行”即可。
- 不要把 `tools/kernel-db/` 从忽略里去掉：它应作为**下载缓存**存在，而不是版本库内容。

### 3.3 `tools/fetch-assets.sh` 接口设计（仅设计）

单一入口、幂等、哈希强制、缓存与项目分离：

```
用法:
  tools/fetch-assets.sh list [--dest DIR]           # 列出资产清单与状态（缺失/已校验/哈希不符）
  tools/fetch-assets.sh fetch [--kernel|--dbg|--busybox|--all] [--dest DIR] [--force] [--check]
  tools/fetch-assets.sh extract [--dbg] [--dest DIR] # dpkg-deb -x 到约定路径
  tools/fetch-assets.sh verify [--all]               # 只校验既有文件
  tools/fetch-assets.sh clean [--all]                # 删除按需下载/解包产物（不动源码与 build 日志）

选项:
  --dest DIR   资产缓存根目录，默认 ${XDG_CACHE_HOME:-$HOME/.cache}/arm-emu/assets
  --force      忽略缓存重新下载
  --check      下载/解包后强制校验 sha256 与 size，失败即非零退出
```

**清单文件 `tools/assets.lock`（建议 JSON，随源码入库）**：

```json
{
  "version": 1,
  "assets": [
    {
      "name": "debian-kernel-image",
      "file": "linux-image-6.1.0-50-arm64-unsigned_6.1.176-1_arm64.deb",
      "urls": [
        "https://deb.debian.org/debian/pool/main/l/linux/linux-image-6.1.0-50-arm64-unsigned_6.1.176-1_arm64.deb",
        "https://mirrors.tuna.tsinghua.edu.cn/debian/pool/main/l/linux/linux-image-6.1.0-50-arm64-unsigned_6.1.176-1_arm64.deb"
      ],
      "sha256": "31ba9c41615c6e3a2c5397671ecd169af9822871cf19a6ac711d56b39833bd08",
      "size": 59511104,
      "provides": { "path": "build/Image", "member": "boot/vmlinuz-6.1.0-50-arm64" },
      "required_by": ["make boottest"]
    },
    {
      "name": "debian-kernel-dbg",
      "file": "linux-image-6.1.0-50-arm64-dbg_6.1.176-1_arm64.deb",
      "urls": ["https://deb.debian.org/debian/pool/main/l/linux/…-dbg_6.1.176-1_arm64.deb"],
      "sha256": "b5f01ec0a57e79688872e432bd21767a3f7faa2f3c5c299fe244eb97c23a6030",
      "size": 800336016,
      "provides": { "path": "tools/kernel-db/pkg", "extract": "dpkg-deb -x" },
      "required_by": ["人工诊断/addr2line"]
    },
    {
      "name": "debian-busybox-static",
      "file": "busybox-static_1.38.0-3+b2_arm64.deb",
      "urls": ["https://deb.debian.org/debian/pool/main/b/busybox/…"],
      "sha256": "1b094307f3d13b2b15841cf42ba2c8610e8f9b7fa1fbe141f762442e609bc89e",
      "size": 858068,
      "provides": { "path": "build/l4/busybox-static_1.38.0-3+b2_arm64.deb" },
      "required_by": ["make rootfs（可选，L4）"]
    }
  ]
}
```

> URL 为 Debian pool 标准形态示例，落地前应以 `apt-get download` / 镜像目录实际索引核对文件名与版本；镜像是 fallback，官方池为主。

设计约束：

1. **先校验后落盘**：下载到 `$DEST/.part`，`sha256sum -c` + `size` 双检通过后 `mv` 原子改名；失败清理 `.part` 并非零退出。
2. **断点续传 + 超时**：`curl -fL --retry 3 -C - --max-time 1800`（镜像不可达时自动切换下一个 URL）。
3. **缓存与项目解耦**：默认缓存落在 `~/.cache/arm-emu/assets`；项目内只写 `build/Image`、`tools/kernel-db/pkg` 等**被忽略的消费路径**，可用符号链接或解包直写，避免重复占用。
4. **最小默认集**：不带参数时 `fetch` 只拉 `--kernel`（57 MB → 产出 33 MB Image），保证 `make boottest` 可跑；`--dbg` 仅在诊断时拉取（764 MB）。
5. **`clean` 安全边界**：只删清单内“下载类”资产及其解包目录，绝不触碰 `build/*.log`（证据）与源码。

**Makefile 集成点（仅建议，不修改）**：

- 新增 `assets:` 目标调用 `tools/fetch-assets.sh fetch --kernel`；
- 把 `boottest` 的依赖从隐式 `build/Image` 改为显式规则：`build/Image:` 缺失/哈希不符时自动 `fetch --kernel`（可用 order-only 依赖 + 校验函数实现）；
- CI/验收脚本固定为：`tools/fetch-assets.sh fetch --kernel && make check && make boottest > build/acceptance.log 2>&1`。

### 3.4 干净 checkout 下 `make check && make boottest` 的最小资产集合

| 目标 | 必需外部资产 | 大小 | 备注 |
|---|---|---:|---|
| `make check` | **无** | 0 | 仅需 clang / go / python3；`test_kernel.bin`、`board.dtb` 由 `tools/linkbin.py`、`tools/mkdtb.py` 现场生成 |
| `make boottest` | `build/Image` | 32,954,880 B | 由 unsigned deb 的 `boot/vmlinuz-6.1.0-50-arm64` 提供；其余输入全部在库 |
| （可选）L4 rootfs | busybox deb + `mkrootfs.py` | 858 KB → 1.03 MB cpio | 不属于 `make check/boottest` 链路 |
| （可选）诊断 | dbg deb 解包 | 764 MB → 5.2 GB | 仅 addr2line/反汇编用；源码零引用 |

即：**最小集合 = 1 个 33 MB 文件**。当前 `tools/kernel-db/` 对这两条命令的贡献为 0。

### 3.5 磁盘纪律（针对历史“无界输出打满磁盘”事故）

- 大输出一律重定向到文件 + 分批读取（本环境 stable-analysis-workflow 已固化）；禁止把 `du`/日志/trace 全量直接回传终端。
- 所有探针/脚本输出设置上限（沿用 `MAX_EVT` 风格），trace 文件按大小滚动或截断；`build/*.log` 建议单文件上限（如 10 MB）+ 总数配额。
- 每个生成物旁写 `<name>.sha256` 或在验收日志首行记录 `commit + 输入 sha256`，缓解 audit R4 的“同分钟时间戳误用旧二进制”问题。
- `make clean` 之外提供 `make clean-assets`（调用 `fetch-assets.sh clean`）作为磁盘紧急回收手段。

### 3.6 迁移步骤（建议顺序，本次不执行）

1. 先把 `docs/research/` 纳入版本控制（含本报告）。
2. 提交 `tools/assets.lock` + `.gitignore` 修订；更新 `Makefile` 增加 `assets` 目标与 `build/Image` 按需规则。
3. 用 `fetch-assets.sh fetch --kernel` 在干净目录验证 `make check && make boottest`。
4. 将 `tools/kernel-db/` 整体迁到项目外的持久缓存（或删除后按需下载），删除前确认 dbg deb 已可从镜像重新获取。
5. 删除 `pkg/` 解包（5.2 GB，可重建），保留或外迁两个 deb。
6. 把 `.local-tools/` 显式写入 `.gitignore`；归档 `build/` 下 549 个日志到项目外，保留最近一次验收日志。

---

## 4. 清理后可释放空间估算

项目总占用 6,483,674,245 B（6.48 GB）。以下均为**项目目录内**的释放量：

| 场景 | 操作 | 释放空间 | 项目内剩余相关资产 | 代价 |
|---|---|---:|---|---|
| A（保守） | 仅删 `kernel-db/pkg/` 解包，保留两个 deb | **5.55 GB**（5,545,768,940 B） | 859 MB debs | 诊断前需 `dpkg-deb -x` 重建（分钟级） |
| B（推荐常态） | 整个 `kernel-db/` 按需下载，项目内不留 | **6.41 GB**（6,405,616,060 B） | 0（缓存可在项目外） | 诊断需重新下载 764 MB |
| C（折中） | 留 unsigned deb（57 MB），删 dbg deb + pkg | **6.35 GB**（6,346,104,956 B） | 57 MB | boottest 秒级可用；诊断需下载 764 MB |
| D（B + 构建杂物） | 再清理陈旧测试二进制与临时 trace（约 5–15 MB） | **≈6.42 GB** | — | 需保留 audit 证据日志，勿整目录清空 |

稳态体积对比：

| 状态 | 项目目录占用 |
|---|---:|
| 现状 | 6.48 GB |
| 场景 B 后（未 fetch） | ≈ 78 MB（build 68.7 MB + .git 8 MB + 源码/文档 ≈1.4 MB） |
| 场景 B 后（fetch --kernel 跑完 boottest） | ≈ 111 MB（+ Image 33 MB） |

即磁盘占用下降约 **98%–99%**，同时 `make check && make boottest` 在干净 checkout 仍只需一次 57 MB 下载（产出 33 MB Image）。

---

## 5. 风险与回滚

- **镜像失效**：dbg deb 版本 `6.1.176-1` 属定点版本，Debian 池会长期保留；锁文件同时给出官方池 + tuna 镜像，任一可用即可。
- **诊断连续性**：迁移期间若仍需频繁 addr2line，可暂缓删 `pkg/`（场景 A），仅解除“项目必须自带 6 GB”的硬约束。
- **证据链**：`build/*.log` 是 `audit.md`/HANDOFF 的引用对象，清理时必须保留或先归档，不能借治理之名一次性 `rm -rf build/`。
- **回滚**：所有建议均为“新增忽略/新增脚本/外迁资产”，不涉及源码修改；回滚只需恢复 `.gitignore` 与把资产拷回。

---

## 附录：本次只读使用的命令

```bash
du -sh . ; du -sb <各子目录>
find . -path ./.git -prune -o -type f -size +50M -print
git status --ignored --porcelain
git check-ignore -v .local-tools/local/id .local-tools/artifacts/cc132049f20807b0
cmp build/Image tools/kernel-db/pkg/boot/vmlinuz-6.1.0-50-arm64
sha256sum tools/kernel-db/*.deb build/Image build/l4/*.deb
grep -rIn "kernel-db" core cli tests tools --include=*.
```
