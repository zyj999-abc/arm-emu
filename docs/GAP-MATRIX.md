# arm-emu 真机级全能力差距矩阵（GAP-MATRIX）

> 生成日期：2026-12-14（只读分析，未改源码、未编译）
> 基线口径：git HEAD=`789de1a`（波7d）。README/PLAN-NEXT/HANDOFF 头部状态段仍写 `2aa7b12` 或更早，属文档漂移【事实】，本文以 `git log` 为准。
> 输入：`docs/PLAN-NEXT.md`、`docs/research/audit.md` 与 8 篇 research、`docs/design/{devices,jit}.md`、`docs/MILESTONES.md`、`README.md`、`docs/HANDOFF.md` 第 4/5 节、`git log -40`。
> 标注：**【事实】**＝本地代码/实测日志一手证据；**【推断】**＝本文分析结论；**【未核验】**＝需在实现期或外部条件实测核对。
> 用途：驱动波8+开发排序；每个缺口给出可验收判据。全文技术标识符保留英文。

## 0. 方法与口径

- 只读分析：未修改任何源码、未编译、未运行会改变仓库状态的命令；结论均可追溯到 `build/` 日志、git 提交或既有 docs。
- 口径冲突处理：`README.md` 状态段与 `PLAN-NEXT.md`/`HANDOFF.md` 头部仍停留在 `2aa7b12`+波5/6，而 git HEAD 已到 `789de1a`（波7d）。本文「当前状态」以 git log 与 `build/wave7d-*` 日志为准，并把该漂移本身列为工程域缺口（D11）。
- 证据强度：日志/代码/提交＝事实；跨文档综合与排序＝推断；需真机或外部内核配置确认的＝未核验。
- 排序原则：先解除「公共前置」阻塞（被最多下游依赖），再看绝对工作量与风险；同一优先级内按实测证据强度排列。

## 1. 能力域矩阵（11 域）

先给速览（每域详述见下）：

| 域 | 一句话现状 | 最高优先级 | 建议波次 |
|---|---|---|---|
| D1 指令/异常 | 整数+SIMD+FP 主干已绿；crypto/LSE/SMC/SVE 缺 | P0 | 波8 |
| D2 MMU/内存 | 4K/4 级/权限/FSC 已实测；TCR/AArch32/页粒度失效缺 | P0 | 波8+ |
| D3 JIT/性能 | 微基准 1218.7M；真实 boot 仅 39.3%、1.07× | P0 | 波8/10 |
| D4 设备模型 | UART/SP804/GICv2 有；virtio/fb/PSCI/1GiB 全无 | P0 | 波9 |
| D5 内核/引导 | Debian 6.1 到 busybox `/init`；ACK 未开工 | P0 | 波8/11 |
| D6 Android 用户态 | 未开工 | P0 | 波11–12 |
| D7 root/Frida/反检测 | 未开工；信号链可作前置 | P1 | 波13–14 |
| D8 图形/显示 | 无 fb；SwiftShader 路线已调研 | P1 | 波12–13 |
| D9 adb/网络 | 全无；用户态 NIC 方案已设计 | P1 | 波9 |
| D10 测试与度量 | check/diff/stress 全绿；CI/真机基准缺 | P0（工程轨） | 波8 起穿插 |
| D11 工程/版本 | HEAD 与文档漂移；kernel-db 6.41GB | P1 | 波8 穿插 |

### D1 指令集与异常
- 当前状态：整数/分支/访存/LDP-STP/ADR-ADRP/系统寄存器 + AdvSIMD 大子集 + 标量 FP 与 NEON 主干已实现，经 Unicorn(QEMU) 金标准对拍（`make check` RC=0、fpvec 842/842、enc 53/53，HANDOFF 波7d；audit §5.6）；EL0 Undef 注入 EC=0x00/IL/ISS 已实测（exceptions-debug）。
- 真机级目标：glibc/busybox/ART 热路径无「未实现编码」停点；crypto/LSE/SMC 语义正确；ESR/FAR/ELR 满足 Linux 6.1 与 bionic 期望。
- 缺口：①crypto（AES/SHA1/SHA2/SM3/SM4）+ CRC32 未实现（ISA-04）；②LSE 原子族仅 CASP/CAS/LDXP/STXP，LDADD/LDCLR/LDEOR/LDSET… 缺（ISA-05）；③SVE/SVE2/SME 无（ISA-07，P3 决策不做）；④SMC/缓存维护（IC IALLU/IVAU、DC CVAU、TLBI）语义与 JIT 失效耦合，处理策略待固化（ISA-03）；⑤PAC/BTI/MTE 无（ISA-06）；⑥已知回退清单：FCSEL、FCVT 定向舍入变体、FJCVTZS、FMLA/FMLS/FMADD、FRECPE/FRSQRTE、向量 FMOV imm/ZIP/EXT/REV/TBL/BLEND/INS/SMOV/UMOV（jit.md §3.7）。
- 证据：HANDOFF 波7d「make check RC=0（asm 51/51、fpvec 842/842、enc 53/53）」；jit.md §3.7 翻译覆盖矩阵与回退清单；audit §5.6 未实现 gap 表；simd-diff.md D1–D11。
- 优先级：P0＝ISA-03/04/05；P1＝ISA-06；P3＝ISA-07（不做）。
- 依赖：JIT 页粒度失效（波8/10）；Unicorn oracle 语料与 OpenSSL 自测向量。
- 建议波次：波8（P0 批）、波10/14（PAC/BTI/MTE 随指纹对齐）。
- 风险：crypto 向量需离线准备；LSE 内存序语义易错；SMC 与自改代码路径强耦合。

### D2 MMU 与内存
- 当前状态：4K granule、4 级页表、TTBR0/TTBR1 按 VA[63:48] 选择、AP[1]/APTable/PXN/UXN、WnR、权限中止 FSC=0x0F、EL0 按需分页与 COW 已被真实内核代管（audit §5/r41；jit.md §6.6）。
- 真机级目标：Linux 6.1 与 Android GKI 页表契约全通过（含 brk/THP 边界）；fault 类型/地址与真机一致。
- 缺口：①TCR_EL1/TCR_EL2 完整解析（granule/IPS/TBI）未核验；②PAN/PAC 访问语义【未核验】；③AArch32 EL0 不支持（32 位 APK/NativeBridge 受限）；④无 stage-2（不做嵌套虚拟化，可接受）；⑤页粒度失效未做（SMC 仍整体 flush，jit.md §7）。
- 证据：HANDOFF 波4b D13「LDTR/STTR 误用 TTBR1 致信号投递失败」；MILESTONES M4/M6 中权限中止 FSC、AP[1]/APTable、COW 代管记录；jit.md §6.6 jit_fetch_pa 走真实 mmu_walk_core。
- 优先级：P0＝页粒度失效（配合 SMC）；P1＝TCR 解析补全与 AArch32 评估。
- 依赖：ISA-03、JIT-02b。
- 建议波次：波8（页粒度 SMC）、波11+（AArch32 视 APK 组成再定）。
- 风险：AArch32 若为 32 位 APK 前置，工作量数倍于 AArch64；TCR 细节错误会静默破坏内核启动。

### D3 JIT 与性能
- 当前状态：块级 TCG v1，PC 键 TB + jump-slot 直链 + W^X 2MB codebuf + SMC 整体 flush + 预算尾部守卫；紧整数 1218.7M insn/s（纯解释 75.9M，16.1×），访存 231.2M；真实 3e9 boot hits 912.47M/2323.5M（39.3%），端到端 1.07×（HANDOFF 波7d/波7c）。
- 真机级目标：Android 冷启动 ≤120s、交互 ≥30fps（graphics-perf §7 建议初值）；真实负载稳定 ≥1.0× 且不劣化差分。
- 缺口：①真实 boot 覆盖仅 39.3%，其余回退解释器（7.59→8.13M insn/s，距真机级仍远）；②SMC 4096 次维护风暴下 ≈0.03× 退化；③ERET 取当前 EL bank 的限制；④FP/NEON 翻译子集刚起步（波7a）；⑤无 SSA/寄存器分配（JIT-03）；⑥bench_mem 231M < 300M 阈值。
- 证据：HANDOFF 波6/7c/7d 性能表；jit.md §1/§6.6；`build/bench-wave6-{pure,threaded,jit}.log`、`build/wave7d-boot-*-final.*`。
- 优先级：P0＝页粒度 SMC + ERET 修复 + FP/NEON 翻译扩展；P1＝命中率/链率统计优化；P2＝JIT-03。
- 依赖：ISA-01/02/03。
- 建议波次：波8（SMC/ERET）、波10（JIT-02b）。
- 风险：真机对照设备缺失导致性能下界无法定标；命中率受翻译覆盖面制约。

### D4 设备模型
- 当前状态：PL011 UART0@0x0900_0000（IRQ33）、SP804@0x0A00_0000（IRQ36/37）、GICv2@0x0800_0000/0x0801_0000；DRAM 默认 64MB；MMIO 注册表 8 槽线性匹配（devices §0）。
- 真机级目标：Android 启动所需设备树/驱动全部可探测；网络、显示、存储有后端；PSCI/RTC/SMP 满足 GKI。
- 缺口：①SP804 与 QEMU virt `VIRT_MMIO` 硬冲突（android-boot §5.2 R4）；②virtio-mmio/net/blk 全无；③framebuffer/HWC/Gralloc 全无；④PSCI/RTC/fw_cfg/GPIO/platform-bus 无 stub（DEV-06）；⑤DRAM 64MB 不足以跑 Android；⑥GIC 多 CPU 路由未做。
- 证据：devices §0 现状基线表（machine.c 行号级）；android-boot §5.2 R4 硬冲突；PLAN-NEXT DEV-01..07 任务表。
- 优先级：P0＝DEV-01/02/03、L4A-01；P1＝DEV-04/05；P2＝DEV-06。
- 依赖：mkdtb.py 扩展；与 ISA 解耦。
- 建议波次：波9（M9 主体）。
- 风险：用户态 NIC 后端（UDP 隧道 + TCP 中继 ~700–900 行 C）工作量；GKI 对 SMP/PSCI 的硬需求程度【未核验】。

### D5 内核与引导
- 当前状态：Image magic `ARM\x64`、PHYS_BASE=0x4000_0000、DTB+x0、EL2→EL1、`/chosen rng-seed`、apb_pclk、arch timer；Debian 6.1.0-50-arm64 可引导并跑至 busybox `/init` 末尾验收行（HANDOFF 波4b；MILESTONES M6，tag `milestone-l4-userland`@e499bfd）。ACK android14-6.1 未获取。
- 真机级目标：ACK android14-6.1 + GSI 引导到 Android 用户态；boot image v3/v4、vendor_boot/init_boot、bootconfig 协议闭环（KB-01/02）。
- 缺口：①ACK 内核/boot 协议完全未开工；②L4a 仍有 4 次 applet SIGSEGV 未定性（非未实现指令类）；③`pc=0x467958` 负值合法性未定（TD-08 遗留）；④r50 abort 链虽闭环但长尾可能随用户态升级复发。
- 证据：HANDOFF 波4b ⑥「残余 4 次 applet 内 SIGSEGV 待下轮定性」；MILESTONES M6 tag `milestone-l4-userland`@e499bfd；PLAN-NEXT TD-08 剩余项。
- 优先级：P0＝L4a 收口、ACK/boot 协议；P1＝残余 SIGSEGV 定性。
- 依赖：D1 指令补齐、D4 设备（ACK 需要 virtio/DTB）。
- 建议波次：波8（L4a 收口）、波11（KB-01/02）。
- 风险：glibc/SIMD 长尾随内核/用户态升级再现；ACK gki_defconfig 未直读【未核验】。

### D6 Android 用户态
- 当前状态：未开工（README/MILESTONES M11 ⬜）。
- 真机级目标：GSI system.img 首启到 `adb shell`/`logcat`；装 APK 并启动；binder/ashmem/zygote/SurfaceFlinger 可用。
- 缺口：全栈——boot 协议、device/vendor、HAL 骨架、binderfs/ashmem(memfd)、Treble/VINTF、SELinux、动态分区/super（android-boot §5/§7）。
- 证据：README/MILESTONES M11 ⬜；android-boot §5.3 binderfs/ashmem 选型与 §7-B 必须新增设备清单；PLAN-NEXT KB-01..05。
- 优先级：P0＝KB-01/02/04/05；P1＝KB-03。
- 依赖：D4（virtio-net/adb、DTB、可能的 blk）、D5、D9。
- 建议波次：波11–波12。
- 风险：headless 下 SurfaceFlinger 行为【推断】；mainline binder Rust 化与 ashmem 移除要求选 ACK android14-6.1 分支（android-boot §2）。

### D7 root / Frida / 反检测
- 当前状态：未开工（M12 ⬜）。信号链已通（sigframe/sigreturn + fpsimd 恢复），可作 ptrace/Frida 前置（HANDOFF 波4b）。
- 真机级目标：L5-R1～R6（root 持久）、L5-F1～F8（Frida server + hook 数据同源）、L5-D1～D14（指纹对齐，D12 只记真值）（root-frida §6）。
- 缺口：Magisk 四件套/MagiskBoot/Zygisk/DenyList/resetprop 全缺；frida-server android-arm64 未部署；指纹面（MIDR_EL1/ID_*、DTB compatible、Build 指纹、传感器 HAL、MAC）未对齐；ptrace 语义深度未验证。
- 证据：root-frida §5「可伪造 vs 难伪造 vs 硬边界」、§6 L5 checklist（A/B/C 三组）、§9 诚实边界；MILESTONES M12 ⬜。
- 优先级：P1＝L5-01/02（root）；P1＝L5-03（Frida）；P2＝L5-04（指纹）。
- 依赖：D6（Android 运行）、ISA-06、D9（adb forward/TCP）。
- 建议波次：波13–波14。
- 风险：Play Integrity MEETS_DEVICE/STRONG 与 Widevine L1 为硬边界不可伪造（root-frida §5）；反检测是持续对抗，无终点。

### D8 图形 / 显示
- 当前状态：无 framebuffer/显示设备；计划 fb 寄存器窗 0x0A00_5000 + 扫描区 0x6F00_0000（devices §1.3/§4）；SwiftShader/lavapipe 软件渲染路线已调研（graphics-perf §1/§3）。
- 真机级目标：`dumpsys SurfaceFlinger` 出现主显示；宿主窗口/scrcpy 出画；≥30fps 且 jank<20%；冷启动 ≤120s。
- 缺口：dummy HWC（client-only）、Gralloc 退化、simple-framebuffer/simpledrm 适配、GPU 管线（SwiftShader 构建）全缺；DMA-BUF/同步语义未做。
- 证据：graphics-perf §1/§3 SwiftShader/lavapipe 支持情况、§4 D0–D5 路线、§7 性能指标定义表、§10 风险 Top；devices §4 fb 寄存器定义。
- 优先级：P1（DEV-05）；不阻塞 headless Android 首启。
- 依赖：D4（fb 寄存器与 reserved-memory）、D6（SurfaceFlinger）。
- 建议波次：波12–波13。
- 风险：guest 内 SwiftShader 构建/加载为最大不确定项（graphics-perf §10）；DIY fb 约 2~6 人周。

### D9 adb / 网络
- 当前状态（波10）：virtio-net transport + 宿主用户态 NIC/NAT 后端已实现并真核实测（ARP/ICMP/UDP/TCP；UDP 25B 往返、TCP 取回 132B HTTP 全文，`build/w10-boot-net.log`）；adb 通道未实现。
- 真机级目标：`adb connect 127.0.0.1:5555` + `adb shell getprop ro.build.version.sdk` 有返回（L4A-04）；guest `ip addr`/`ping` 通宿主（ping applet 受模拟器 FP/SIMD 缺口影响，需补指令或用裸 syscall 验证）。
- 缺口：adbd 集成（需 guest Bionic；入站 TCP 中继/端口映射状态机已实现但默认关）；DNS/外部出网 ICMP/分片。
- 证据：devices §2.6 波10 实现状态与真核实测；`tools/net-demo.sh`（一键复现）、`tests/test_virtio.c`；PLAN-NEXT L4A-04。
- 优先级：P1（M9，随 DEV-02）。
- 依赖：DEV-01/02/03；D6（Android adbd）。
- 建议波次：波9。
- 风险：本环境无 root/CAP_NET_RAW/TUN，只能用户态 NIC；TCP 中继正确性与吞吐待实测。

### D10 测试与度量
- 当前状态：`make check`/`make diff`(51/51)/`make enc`(53/53)/`make boottest`/`make audit` 全绿；新增 `tools/stress.py`（4/4 PASS）、`boot_run.py`/`boot_diff.py`、`simd_oracle`（Unicorn 920/1340）、`enc_conformance`（clang 编码对拍）（HANDOFF 波6/7c/7d）。
- 真机级目标：任何波次一键复现；真机对照基准入库；差分覆盖 Android/ART 语料；CI 防回退。
- 缺口：①TD-03 SIMD refmodel 差分未完全收口（部分靠 Unicorn oracle）；②opt/l35-perf 分叉决策未定（TD-04）；③无 CI；④真机 benchmark 环境缺（L5-05）；⑤kernel-db 6.41GB 未受控、构建产物时间戳纪律弱。
- 证据：HANDOFF 波7c/7d 回归清单；`tools/stress.py`、`tools/boot_diff.py`、`simd_oracle*` 日志；perf-branch-decision.md 分叉结论。
- 优先级：P0＝TD-03/04/06；P1＝TD-07 与真机基准。
- 依赖：无（可与所有波次并行）。
- 建议波次：波8 起穿插（工程轨）。
- 风险：真机采购/借用周期不可控；资产下载带宽。

### D11 工程 / 版本
- 当前状态：146 commits；公开仓库 https://github.com/zyj999-abc/arm-emu ；HEAD 与文档状态段存在口径冲突（README 写 `2aa7b12`+波5/6，实际已到波7d）【事实】。
- 真机级目标：干净 checkout + `fetch-assets.sh` 即可 `make check && make boottest`；文档/tag/里程碑一致；分支收敛。
- 缺口：①kernel-db 6.41GB 占 98.8%，最小外部资产=build/Image 33MB（assets-governance）；②opt/l35-perf ahead 2/behind 82 未合并/归档；③README/PLAN-NEXT/HANDOFF/MILESTONES 四处漂移（audit §1.1、TD-06）；④无 CI；⑤Tag 体系滞后（M7/M8 无 tag）。
- 证据：assets-governance.md（kernel-db 6.41GB、build/Image 33MB 最小依赖、fetch-assets.sh/assets.lock 设计）；audit §1.1 文档漂移 3 处；git log -40 与 tag 列表。
- 优先级：P1＝TD-06/07、TD-04；P2＝CI。
- 依赖：无。
- 建议波次：波8（文档口径 + 资产脚本）穿插。
- 风险：公开仓库敏感信息核查；清理 kernel-db 后取证链（dbgsym 符号重排）需保留可复现路径。

## 2. 阻塞链分析

关键路径（自底向上）：

```
L4a 稳定（残余 SIGSEGV / ISA 长尾）
   └─> ISA P0 批（crypto/LSE/SMC）+ MMU 页粒度失效
        └─> 设备模型 M9（SP804 迁址 / virtio-net / DTB / DRAM 1GiB）
             └─> ACK android14-6.1 + boot v3/v4 + binder/GSI
                  ├─> Android 用户态（zygote / APK / SurfaceFlinger）
                  │    ├─> 图形 D1–D3（fb / HWC / Gralloc / SwiftShader）
                  │    └─> root/Frida（L5 Phase1–3）→ 指纹对齐（Phase4）
                  └─> adb over TCP（依赖 virtio-net 后端）
```

当前最该先解决的 3–5 项（按解除阻塞数量排序）：

1. **ISA P0 缺口（crypto/LSE/SMC + FP/NEON 回退清单）**——同时阻塞 L4a 收口、ART/JIT、内核启动路径，是最多下游节点的公共前置。证据：jit.md §3.7、PLAN-NEXT ISA-03/04/05、HANDOFF 波4b 长尾。
2. **L4a 残余 4 次 applet SIGSEGV 定性**——决定「真实用户态可信度」基线是否成立；若属模拟器缺陷会污染后续所有 Android 调试。证据：HANDOFF 波4b ⑥。
3. **设备模型 M9（SP804 迁址 + virtio-net + DTB + DRAM 1GiB）**——SP804@0x0A00_0000 与 VIRT_MMIO 硬冲突，不迁就无法上 virtio，adb/网络/存储全被锁死。证据：devices §0/§1、android-boot §5.2 R4。
4. **SMC 页粒度失效 + ERET bank 修复**——JIT 在真实负载（内核/ART 自改代码）可用的前提；当前全局 flush 在维护风暴下 ≈0.03×。证据：HANDOFF §5、jit.md §7。
5. **文档口径与资产治理（TD-04/06/07）**——不解除技术阻塞，但决定「公开仓库可复现」与协作效率，成本低、可立即并行。

### 阻塞解除条件（量化）

1. ISA P0：ISA-03/04/05 全部「clang 编码对拍 + Unicorn oracle + 双向单测」三绿；在 busybox/glibc 路径采样中不再出现未实现编码停点（`undef=0` 覆盖更大预算）。
2. L4a 残余 SIGSEGV：用 `diag_r48`/`diag_r50h` 抓到 elr/far/esr 并归因到具体指令或访存语义；连续 3 次有界 boot 无 panic、完整 `/init` 序列复现。
3. M9：SP804 迁至 `0x0A00_4000` 后 `timer_irq` 差分不回退；virtio-net DT 节点被内核探测；guest `ip addr`/`ping` 通宿主。
4. JIT SMC/ERET：页粒度失效上线后 4096 次维护风暴场景恢复到 ≥0.5×（不再 0.03×）；EL0→EL1h 双向单测通过。
5. 工程轨：四处文档口径一致；`fetch-assets.sh` + `assets.lock` 可从零拉取最小资产并跑通 `make audit`；opt/l35-perf 给出合并/归档结论。

## 3. 推荐执行顺序（波8 起）

| 波次 | 目标 | 涉及任务 ID | 验收判据 | 工作量级 | 可并行 |
|---|---|---|---|---|---|
| 波8 · L4a 收口 + ISA P0 批 | 消除残余 SIGSEGV；补齐 crypto/LSE/SMC 与 FP/NEON 回退清单 | L4A-03、ISA-01/02/03/04/05、TD-08 遗留 | 连续 3 次有界 boot 完整 `/init` 序列无 panic、undef=0；新增指令 clang 编码对拍 + Unicorn oracle + 双向单测全绿 | 2–3 迭代 | 与工程轨（TD-04/06/07）并行 |
| 波9 · 设备模型 M9 主体 | SP804 迁 0x0A00_4000；virtio-net + UDP/TCP 后端；DTB 扩展；DRAM 1GiB | DEV-01/02/03、L4A-01 | `fdt_check.py` 正反校验；guest `ip addr`/`ping` 通宿主；端口映射到 guest 5555；timer_irq 差分与 boottest 不回退 | 2–3 迭代 | 与波10 部分并行（不同模块） |
| 波10 · JIT-02b | 页粒度 SMC；ERET 按 SPSR.M 选 bank；FP/NEON 翻译子集扩展；命中率统计 | JIT-02b、ISA-03 | 4096 次维护风暴不再 ≈0.03×；长跑 cycles 恒等；真实 boot hits ≥50% 且端到端 ≥1.0×；差分 51/51 | 1–2 迭代 | 依赖波8 ISA；与波9 并行 |
| 波11 · ACK 内核 + boot 协议 + binder | 获取/引导 ACK android14-6.1；boot image v3/v4、bootconfig；binder/ashmem 接口 | KB-01/02/04、DEV-06（stub） | 串口 `Linux version 6.1.xx-android14-x`；`/dev/binder|hwbinder|vndbinder` 存在；servicemanager/zygote 可见 | 2–3 迭代 | 与波9/10 收尾并行 |
| 波12 · GSI 首启 + 存储 | device/vendor + HAL 骨架；GSI system.img；virtio-blk/ext4 | KB-03/05、DEV-04 | android-boot §7-C 六条验收全过；`/vendor` 挂载、manifest 校验 | 2–3 迭代 | 依赖波11；图形可并行 |
| 波13 · 图形 D1–D3 + root/Frida Phase1/2 | fb + HWC/Gralloc/SwiftShader 出画；Magisk 类 root 持久 | DEV-05、L5-01/02 | `dumpsys SurfaceFlinger` 主显示；宿主 scrcpy 出画；L5-R1～R6 全绿、冷启动 3/3 持久 | 3–4 迭代（SwiftShader 风险高） | 与波12 存储部分并行 |
| 波14 · Frida Phase3/4 + 指纹对齐 + 真机基准 | Zygisk + frida-server + DenyList；指纹对齐；PAC/BTI/MTE | L5-03/04/05、ISA-06 | L5-F1～F8 全绿、hook vs 真机失配=0（N=20）；L5-D1～D14（D12 记真值）；双端 benchmark 入库 | 2–4 迭代 | 收尾波 |

排序理由：

- 波8 是「可信度收口」：在投入 Android 前，先证明真实 glibc 用户态在模拟器上无隐藏缺陷，否则后续所有问题都难归因。
- 波9 与波10 分属设备与执行引擎两条线，代码耦合低，可并行；但两者都依赖波8 的 ISA/MMU 前提，故排在波8 之后。
- 波11/12 是 Android 主链，强依赖 M9 的 virtio/DTB 与 L4a 的可信度，不提前启动。
- 波13/14 的图形与 root/Frida 属于「达标增强」，在 Android 可跑后收益最大；其中 SwiftShader 风险高，建议先在 host 侧做最小可行性验证再全面铺开。

注：波8 与波9/10 存在资源竞争（同一解释器/设备代码），建议同一迭代内串行收尾、跨迭代并行。

## 4. 量化验收总表（真机级 checklist）

| # | 类别 | 判据（命令） | 阈值 | 覆盖域 |
|---|---|---|---|---|
| A1 | 功能一致性 | `make check` / `make diff` / `ARMEMU_JIT=1 python3 tools/difftest.py` | RC=0；差分 ≥51/51；fpvec ≥842/842；enc 53/53 | D1/D3 |
| A2 | 功能一致性 | `python3 tools/simd_oracle_check.py`（Unicorn 金标准） | 增量语料全绿；差异可定位到指令 | D1 |
| A3 | 引导 | `make boottest` / `make audit` | RC=0，BOOTTEST PASS + PARSE-ONLY PASS | D5 |
| A4 | L4a 用户态 | `tools/init-l4.sh` + 有界 boot ×3 | 3/3 完整 `/init` 序列、无 panic、undef=0 | D5/D1 |
| A5 | 性能下限 | `python3 tools/bench.py --rounds 7`（jit） | 紧整数 ≥300M insn/s 且 7 轮波动 <15%；访存不低于基线 | D3 |
| A6 | 性能下限 | `tools/boot_run.py --jit {0,1}` + `boot_diff.py` | 真实 boot 端到端 ≥1.0×；hits ≥50%；归一化串口 sha256 一致 | D3/D5 |
| A7 | 稳定性 | `python3 tools/stress.py` | 4/4 PASS；关/开 cycles 恒等；RSS ≤2.5GiB | D3/D2 |
| A8 | 设备/网络 | `mkdtb.py` + `fdt_check.py`；guest `ip addr`/`ping` | DTB 正反校验通过；ping 通宿主；端口映射到 guest 5555 | D4/D9 |
| A9 | adb | `adb connect 127.0.0.1:5555 && adb shell getprop ro.build.version.sdk` | 连接成功且有返回 | D9/D6 |
| A10 | Android | android-boot §7-C 六条验收 + `adb shell input` 冒烟 | 六条全过；冷启动 ≤120s（建议初值） | D6/D8 |
| A11 | 图形 | `dumpsys SurfaceFlinger`；scrcpy 抓帧 | 主显示存在；≥30fps 且 jank<20%（建议初值） | D8 |
| A12 | root | L5-R1～R6（root-frida §6-A） | 分组全绿；冷启动 3/3 持久 | D7 |
| A13 | Frida | L5-F1～F8；`frida -U -f <pkg>` hook 数据 vs 真机 | 分组全绿；失配=0（N=20） | D7 |
| A14 | 反检测 | L5-D1～D14（D12 只记真值） | 达标率 100%（硬边界项除外） | D7 |
| A15 | 性能对标 | L5-05 真机 benchmark 双端 | 同 benchmark 入库，真机比值可复现 | D10 |
| A16 | ISA 语义 | 新增指令用例（clang 编码对拍 + Unicorn(QEMU) oracle + 双向单测） | 三绿；随机语料 ≥1000 条无差异 | D1 |
| A17 | MMU 语义 | 页表遍历/fault 注入用例（权限、WnR、FSC、TTBR 域） | 与 ARM ARM 参考一致；内核代管无 kill-init | D2/D5 |
| A18 | 设备模型 | DTB `fdt_check.py` 正反校验 + timer/UART/GIC 差分 | 全绿且 boottest 不回退 | D4 |
| A19 | 工程一致性 | README/PLAN-NEXT/HANDOFF/MILESTONES 口径核对 + tag 对齐 | 四处一致；状态段与 git HEAD 同步 | D11 |
| A20 | 资产可复现 | 干净 checkout + `fetch-assets.sh` 后 `make check && make boottest` | RC=0；项目目录不再依赖 6GB 本地资产 | D11 |

说明：冷启动/帧率阈值为 graphics-perf §7 建议初值【推断】，需在真机基准到位后回填修正。

## 5. 标注汇总与最大不确定性

**【事实】**（一手证据，正文已引用）：HEAD/提交历史与 tag；`make check/diff/enc/boottest/audit` 结果；bench 与真实 boot 数字；设备地址映射与 DRAM 64MB；波4b 缺陷链（CMEQ 别名、regoff S 位、LDTR/STTR TTBR0、FSC 0x2F→0x0F）；残余 4 次 applet SIGSEGV；kernel-db 6.41GB；文档口径漂移；opt/l35-perf 分叉状态。

**【推断】**（本文分析）：波次划分与依赖排序；冷启动/帧率阈值的合理性；AArch32 是否为 32 位 APK 前置；L4a 残余 SIGSEGV 属访存/SIMD 类而非指令缺口；图形可在 headless Android 之后推进。

**【未核验】**（需实现期或外部条件确认）：
1. ACK `android14-6.1` gki_defconfig 对 GICv2/单核/virtio 的兼容程度（KB-01）；
2. guest 内 SwiftShader 的构建与加载可行性——**最大不确定项**（DEV-05）；
3. TCR_EL1/TCR_EL2、PAN/PAC、AArch32 EL0 的真实需求面；
4. mainline binder Rust 化对 ACK 6.1 分支的实际影响；
5. 真机对照设备（树莓派 4/5 或旧 Pixel）的可用性与性能下界定标；
6. 无 root/CAP_NET_RAW 环境下用户态 NIC 后端的吞吐上限；
7. SELinux enforcing + VINTF 版本匹配的组合复杂度。

## 附录：主要证据索引

| 主题 | 一手来源 |
|---|---|
| HEAD/提交/tag/分支分叉 | `git log --oneline -40`、`git tag`、perf-branch-decision.md |
| 回归结果 | HANDOFF 波6/7a/7b/7c/7d 条目；`build/wave7d-check-final2.log`、`build/wave7d-boottest-final2.log`、`build/wave7d-stress-final2.log` |
| JIT 性能与真实 boot | jit.md §1/§6.4/§6.6；`build/bench-wave6-*.log`、`build/wave7c-long.*`、`build/wave7d-boot-*-final.*` |
| 缺陷链（CMEQ/SHRN/regoff/LDTR/FSC） | HANDOFF 波4b/r45–r50 条目；MILESTONES M4/M6；audit §6 |
| 设备地址映射 | devices §0/§1；android-boot §5.2 R4 |
| Android 选型/boot 协议 | android-boot §2/§5/§7-B/§7-C |
| root/Frida 验收面 | root-frida §5/§6/§9 |
| 图形路线与阈值 | graphics-perf §3/§4/§7/§10 |
| 资产与工程 | assets-governance.md；audit §1.1；PLAN-NEXT TD-01..08 |

**结论**：当前处于「L4a 未收敛 + JIT 微基准达标但真实负载覆盖不足」阶段。最关键的解锁动作是波8（ISA P0 + L4a 收口）与波9（设备模型 M9）；Android/root/Frida 属下游，其可达性由这两波决定。
