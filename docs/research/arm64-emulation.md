# ARM64 解释内核扩展到 Android 用户态：性能与架构可行性调研

> 调研日期：2026-12-13。对象：arm-emu（自研 ARM64 解释内核 `core/arm64.c`，C ABI 共享库 `libarmemu.so`；当前状态：真实 Debian arm64 内核引导 + busybox init，处于 L3→L4 交界）。
> 全文区分三类标注：【实测】本地复现测量；【事实】官方文档/源码/论文；【推断】基于事实的外推估算。访问日期均为 2026-12-13，另注者除外。

---

## 0. 结论先行

1. **纯解释执行当前约 48–67M insn/s**（紧整数循环 -O1 63–67M、-O2 单次 92M；含 2 次访存/迭代的混合循环 48–52M）【实测】。这一量级足够完成 Linux/Android 的 **headless 启动与 adb 验收**，但不足以支撑可交互 UI：16ms 帧预算在 60M insn/s 下只有约 1×10⁶ 条指令，而真实 Android 一帧的布局/绘制/Binder 开销远高于此【推断】。
2. **推荐路线：继续自研内核，分阶段叠加「线程化解释 → 块级 TCG JIT → SSA IR + 寄存器分配 → 设备/图形透传」**；用 QEMU 作为行为对拍与性能参照，不把 QEMU 换作后端。理由见第 7-Q5 取舍表。
3. 从解释器走向 JIT 的**第一个非 CPU 硬约束是自修改代码（SMC）**：Android ART 自身就是 JIT，会在客户机内存里生成 ARM64 代码；同时客户机内核/运行时执行 `IC IALLU / IC IVAU` 类指令维护指令缓存。TCG 必须支持按页写保护失效或显式 cache 维护语义，否则 ART 必崩【事实：QEMU 与 Unicorn 均以不同机制处理 SMC，见 §2、§3】。

---

## 1. arm-emu 现状实测基线（复核文档中 “~10–50M insn/s” 的说法）

**方法**：临时构造两个最小裸机循环（仅用现有指令子集，经 `tools/asm.py` 汇编，semihosting `SYS_EXIT` 结束），用 `emu64_run(e, entry, max_insns)` 计时；`emu64_cycles()` 每执行一条指令自增一次（`core/arm64.c`），故 cycles 即精确指令数。容器负载有波动，每个配置取多次。

| 基准 | 迭代结构 | 指令总数 | 耗时 | 吞吐 |
|---|---|---|---|---|
| 紧整数循环 | 5 条/迭代：ADD×3、SUBS、B.NE | 249,812,167 | -O1 3.74–3.94s（3 次） | **63–67M insn/s** |
| 同上 | 同上 | 同上 | -O2 2.71s（1 次） | ~92M insn/s（未重复，疑受负载影响偏乐观）【实测】 |
| 访存混合循环 | 7 条/迭代：LDR、ADD、STR、ADD×2、SUBS、B.NE（2 次访存） | 349,737,030 | -O1 7.26s / -O2 6.80s | **48–52M insn/s**【实测】 |

- 项目文档 `docs/PLAN.md` 的 “~10–50M insn/s、内核启动 <5 亿条指令分钟级” 偏保守；按实测，Linux 级负载（<5×10⁸ insns）约 8–10s 可完成【推断】。
- **结论：解释器真实可用区间取 50–70M insn/s（保守值 45M）作为后续所有里程碑的基线。**
- 现有指令面（源码检索 `core/arm64.c`）：已含 LSE 原子族（CAS/CASP/LDXP/STXP）、LDXR/STXR、DC ZVA、DSB/DMB/ISB、位域族、EXTR、部分 AdvSIMD（CMEQ/CMGT/TBL/TBX/SSHL/USHL、SIMD LDP/STP、FMOV）；**未见** CRC32、AES/SHA 加密扩展、SVE、BTI/MTE 的实现。FP 标量与 NEON 算术覆盖面仍不完整【实测：grep 关键字计数】。

---

## 2. QEMU TCG：架构、IR、代码生成与可借鉴点【事实】

来源：QEMU 官方文档 `docs/devel/tcg.rst`、`docs/devel/tcg-ops.rst`、`docs/user/main.rst`、`docs/system/introduction.rst`（master，2026-12-13 访问）；Fabrice Bellard, *QEMU, a fast and portable dynamic translator*, USENIX 2005（经 EuroSys'26 论文参考文献核对出处）。

- **两级动态翻译**：guest 指令 → TCG ops（强类型 IR：i32/i64/i128/ptr/reg/v64/v128/v256，操作数分 fixed global（`tcg_env`）、global、const、TB temp、EBB temp）→ 宿主机机器码；按 Translation Block（TB）缓存到 code cache。
- **CPU 状态折叠**：把 TB 内不变的状态（特权级、段基址、MMU 上下文等）记录进 TB 并在翻译时特化，是性能根基。
- **Direct block chaining**：`goto_tb + exit_tb`（jump slot 回填）与 `lookup_and_goto_ptr`，直接分支跳转目标 TB，避免回主循环；仅允许直接分支且不跨页。
- **SMC 与失效**：user 模式将宿主页写保护，写操作触发 SIGSEGV 后失效该页全部翻译块并解除写保护；system 模式走 softmmu。失效用每页 TB 链表高效完成，另有链表撤销 chaining。
- **软件 MMU**：每次访存翻译 + TLB；所有 cache 物理索引；MMIO 回调 C 代码。
- **异常**：`longjmp` 语义；宿主 SIGSEGV/SIGBUS 映射 host PC → guest PC；非常驻状态（条件码等）按目标指令保存供异常回溯。
- **寄存器分配与优化**：liveness 消除死代码/死搬运，条件码优化是 x86 guest 的关键收益（`tcg-ops.rst` 明确列出）。
- **linux-user vs system**：linux-user 只翻译单个程序的指令 + 系统调用（通用 syscall 翻译、信号转发、每线程一个 host 线程）；system 模式模拟整机 CPU/MMU/外设。**arm-emu 属 system 模式；qemu-user 无法承载 Android 的多进程/Zygote/Binder 体系**，只能作为局部对照工具。
- **可借鉴清单（给 arm-emu）**：① TB 级特化与 key 设计（pc+EL+DAIF+MMU 上下文）；② goto_tb 式 jump-slot 链接；③ 页级写保护 + 信号处理的 SMC 失效；④ 非常驻状态（NZCV、EL、SP 多 EL）按指令保存以支持异常/调试；⑤ `-perfmap`/`-jitdump` 式 guest↔host 映射用于性能剖析；⑥ 「解释器兜底 + JIT 加速热块」的双模结构（TCG 对未覆盖指令可回退 helper）。

---

## 3. 对照实现（FEX-Emu / box64 / Unicorn2 / DynamoRIO）【事实】

- **FEX-Emu**（GitHub `FEX-Emu/FEX` main，2026-12-11 仍活跃；README/FEXCore/Readme/docs/SourceOutline 均 2026-12-13 访问）：
  - 前端 `Frontend.cpp` 多块解码 → `OpcodeDispatcher` 生成 **SSA 形式、松散建模 AArch64 的 IR** → 优化 pass（冗余标志消除、寄存器分配、`no-pf`/`local-flags` 优化）→ **Splatter 后端**（拼接可配置宏生成宿主代码，而非传统 isel）→ `LookupCache` 块数据库。
  - 工程目标自述：**比原生慢 25%–50%**（目标值，非承诺实测）；最低 ARMv8.0-a + FEAT_FP + FEAT_CRC32；只做用户态；OpenGL/Vulkan 经 thunklibs 转发；实验性 code cache；可按应用关闭内存模型模拟。
  - 方向提示：FEX 是 **x86 guest → ARM host**，与 arm-emu（ARM guest → x86 host）互为逆问题；IR/优化/chaining 思想可迁移，代码生成方向需重写。
- **box64/box86**（GitHub `ptitSeb/box64` README，2026-12-13 访问）：ARM64/RISC-V/LoongArch 上跑 x86_64 Linux 程序；**DynaRec 比纯解释快 5–10 倍**（项目自述）；DynaCache 持久化 JIT 产物（默认压缩，上限 2GB）；原生库桥接；EuroSys'26 论文 *Practical and Efficient x86-64 Emulation on RISC-V*（DOI 10.1145/3767295.3803574，2026-04-26 出版，Crossref 元数据）给出 RV64 目标的体系化方法。
- **Unicorn2**（GitHub FAQ，2026-12-13 访问）：QEMU 5.0.1 的 fork，纯 CPU 模拟 API；继承 QEMU TB chaining，**修改代码后必须 `uc_ctl_remove_cache` + 回写 PC 才生效**；支持 PAC 但默认关闭。定位是指令级模拟库，不含设备/系统调用体系。
- **DynamoRIO**（官网首页，版本 11.92.20797，2026-12-11）：runtime code manipulation 框架，fragment cache + 自有 IR/编解码库，支持 IA-32/AMD64/ARM/AArch64，面向 instrumentation 而非跨 ISA 翻译。可借鉴其编码/解码库与 trace/fragment 组织方式；架构上与本项目互补而非竞品。

---

## 4. Windows on ARM 仿真层与 Rosetta 2【事实】

- **微软 Prism（XTA 后继）**：Microsoft Learn《How emulation works on Arm》（页面更新 2025-11-07）说明：Windows 11 24H2 起用 **Prism**；工作方式为 **JIT 编译 x86/x64 指令块为 Arm64**，并有**按模块缓存的翻译块服务**，其他 App 首次启动可复用；仅用户态（不支持驱动）；针对 Snapdragon 优化，部分特性需 Snapdragon X 硬件。DirectX 团队博客（Build 2024）确认 Prism 与 Auto SR 等共同提升 Arm 游戏体验，但未公布量化百分比。Qualcomm OnQ（2025-11）提到后续提供 **AVX2 仿真**与可下载 GPU 驱动。
- **Apple Rosetta 2**（Apple Developer 文档，©2026，2026-13 访问）：**AOT 翻译**——启动时翻译整个可执行文件再运行；翻译作用于**整个进程**（含动态加载模块，不允许 arm64 与 x86_64 混跑）；翻译所有 x86_64 指令**含 AVX/AVX2**，**不支持 AVX512**；不翻译内核扩展与虚拟化 x86_64 的 VM 应用；支持含 JIT 编译器的 App。
- **借鉴点**：磁盘级/按模块的翻译缓存服务（降低二次启动开销）、按应用可调的兼容性/性能权衡（Prism 仿真设置、FEX per-app 配置）、严格 user-mode 边界、把「翻译」做成系统级服务而非嵌入单次执行。

---

## 5. Android 上 x86 模拟 ARM 的商业方案【事实/推断混合，公开资料有限】

- **BlueStacks**：公开技术名词为 **Layercake**——让 ARM Android 应用运行在 x86 PC/平板并调用 PC GPU（第三方介绍，官方未公开实现）；官方中文站更新说明确认存在 **Hyper-V 兼容**构建（Nougat 32 位引擎可在启用 Hyper-V 时使用），并提供离线包。其形态是 **x86 Android 系统镜像 + 私有翻译层 + GPU 集成**。
- **Nox/LDPlayer（雷电）**：公开介绍（百科等第三方）称覆盖 Arm & X86 架构、多 Android 内核版本；**实现细节未公开**。业内通用做法（Waydroid/Redroid/WSA-Next 文档与脚本可证）是：x86_64 Android 系统 + `ro.dalvik.vm.native.bridge=libhoudini.so / libndk_translation.so` + `build.prop` 声明 `arm64-v8a` ABI，由 **Intel Houdini**（x86↔ARM 双向，闭源）或 **Google libndk_translation** 在 native bridge 层翻译 .so；ART 对 Java/Kotlin 层透明，仅原生库走翻译。
- **对 arm-emu 的含义**：商用方案把难点外包给「成熟 x86 Android 镜像 + 闭源 ARM→x86 翻译层」，**没有公开的自研全系统 ARM 模拟器 + Android 整机案例**；arm-emu 走的是更底层、更难但可控的路。另注意这些方案的方向同样是 **ARM guest → x86 host**，与 arm-emu 相同，其翻译层性能即「Android 应用在 x86 原生 CPU 上的可用度」的上界参考【推断】。

---

## 6. 学术/开源：TCG 优化与交叉翻译【事实】

- **TB chaining / direct block linking**：QEMU 官方 `tcg.rst`（2026-12-13）详述 `goto_tb/exit_tb` 与 `lookup_and_goto_ptr` 两机制及其适用条件（直接分支、不跨页）；这是「块级 JIT 最值得先抄」的一项。
- **寄存器分配与代码优化**：`tcg-ops.rst` 明确 liveness 分析 + 死代码/死搬运消除 + 条件码优化；TCG 变量生命周期（TB/EBB/global）决定了 spill 策略。
- **SIMD 代码生成**：*Improving SIMD code generation in QEMU*, DATE 2015（经 EuroSys'26 参考文献）；对 arm-emu 补齐 NEON 有直接参考价值。
- **跨 ISA 内存序**：*CrossMapping: Harmonizing Memory Consistency in Cross-ISA Binary Translation*, USENIX ATC 2024（经 EuroSys'26 参考文献）；ARM 弱内存模型 + x86 TSO 宿主的组合使屏障/原子语义成为正确性重点。
- **RISC-V/ARM 交叉翻译**：box64 的 EuroSys'26 RV64 移植论文；Loongson LAT（x86→LoongArch，EuroSys'26 参考文献）；华为 ExaGear DBT；QEMU 的 `tcg/<host>` 多后端结构（x86_64/aarch64/riscv64/s390x…）本身就是「同一 IR、不同 host 代码生成」的参考实现。
- **历史基线**：Bellard USENIX 2005 确立了「TB + 两级翻译 + chaining」范式，至今仍有效。

---

## 7. 关键问题回答

### Q1. 纯解释执行的 Android/ART 负载是什么量级？会不会卡到不可用？

- 实测基线 48–67M insn/s【实测】；真实 Android 混合负载按 40–60M insn/s 估。
- **headless 验收可行**：Debian/glibc 用户态、kernel boot <5×10⁸ insns，秒级到十几秒【推断，基于 PLAN.md 的指令量估计 + 本次实测】。
- **Android 整机启动慢但可能完成**：Android（内核 + init + zygote + system_server + launcher）指令量数量级约 10⁹–10¹⁰ insns【推断】，即数十秒到数分钟级；交互帧率不可用（见 §0 帧预算估算）。
- **结论**：纯解释器**不会“卡死”，但会“卡到不可交互”**；定位应是「功能验收/调试平台」，不是「装 App 日常使用」。要可用性必须上 JIT。

### Q2. 引入 TCG JIT 的最小可行架构与 `libarmemu.so` 集成点

**最小可行架构（建议 v1）**——「解释器录制 + 模板发射 + 块链接」：
1. **热块识别**：在 `emu64_run` 的分发处维护 per-PC 执行计数（可用现有 `max_insns` 时间片粒度），超过阈值且是直线代码块 → 进入录制。
2. **录制/翻译**：逐条调用现有解码器（复用 `core/arm64.c` 的字段提取逻辑，必要时抽成 `decode()` 纯函数），生成**模板式 x86_64 宿主指令**（v1 不做 IR/regalloc，直接一条 guest 指令 → 若干宿主指令；x86_64 host 用 DynASM/AsmJit/sljit 或自研 mini-emitter）。
3. **状态映射**：`e->x[]` 常驻宿主寄存器（31 → x86_64 16 个物理寄存器放不下，采用「少量常驻 + 内存 spill」，或用 SSE 寄存器辅助）；`fregs` 类似。NZCV/EL/DAIF 作为 TB 特化常量或 spill。
4. **链接**：跳转指令生成 jump-slot，回填目标块入口（QEMU `goto_tb` 模式）。
5. **回退**：未覆盖指令/异常/系统寄存器访问 → epilogue 同步全部 guest 状态回 `emu64` 结构，交还解释器；异常用现有 `last_err` 通道 + longjmp。
6. **SMC**：对生成过 JIT 代码的 guest 页写保护（宿主 mprotect + SIGSEGV 处理），或捕获 `IC IALLU/IALLUIS/IVAU` 时失效对应块（后者更贴 Android）。

**与现有 C ABI 内核的集成点**（均为新增可选入口，不破坏既有 `libarmemu.so` 导出）：
- 主循环：`emu64_run()` 顶部插入 `jit_lookup(pc, el, daif, flags)`；返回 NULL 则解释执行。
- 访存：JIT 内联 fast path 用 `emu64_mem()` 基址 + 已映射性检查；MMIO 地址走 `emu64_add_mmio()` 注册表回调。
- 自修改代码观测：现有 `emu64_set_mem_hook()` 可扩展为「代码页写入」失效通知。
- 设备/时钟：`emu64_set_step_hook()` 的逐指令 hook 在 JIT 路径改为块级推进（每 N 条指令或块出口调用），保持定时器/GIC 语义一致。
- 验证：沿用「三实现差分」纪律——同一二进制分别在 解释器 / JIT / Python refmodel 执行并比对终态与内存哈希（现有 `tools/difftest.py` 扩展出 JIT 模式）。

### Q3. 指令覆盖率门槛（Android 用户态 / ART / 编译器运行时）

前提事实：Android NDK 的 `arm64-v8a` 明确为 **Armv8.0 baseline**（developer.android.com NDK ABIs，2026-12-13）；ART/AOT 与 bionic 主体按此基线编译，但系统库/内核会按 CPU 特性启用扩展。优先级排序：

| 优先级 | 指令族 | 理由 |
|---|---|---|
| P0 | 基础整数/分支/访存全形式、**标量 FP 全套**（FMOV/FCVT/FSUB/FADD/FMUL/FDIV/FSQRT/比较/条件选择）、**NEON 主干**（LD1/ST1、DUP、ZIP/EXT/REV、ADD/SUB/MUL、FADD/FMUL、FCVT、移位/比较常用族）、LDP/STP（含 SIMD） | 解释器已部分具备；缺口直接阻断 bionic/ART/Skia/libjpeg 等热路径 |
| P0.5 | **SMC 相关**：`IC IALLU/IALLUIS/IVAU`、`DC CVAU`、TLBI 基本语义；屏障/原子语义精确化 | ART 是 JIT，会自改代码；不实现则 Android 必崩 |
| P1 | **加密扩展**（AES/SHA1/SHA2/SHA512/SM3/SM4）、**CRC32** | BoringSSL/OpenSSL、部分媒体/压缩库在 Android arm64 上用 crypto 扩展；内核/部分库用 CRC32（按需检测特性） |
| P1 | **LSE 原子族补全**（已大部分实现）、位操作/CRC 位运算、`MRS/MSR` 特性寄存器报告与 Android 特性集对齐 | 多线程/ART 监视器、内核 futex/atomic 路径 |
| P2 | **PAC/BTI**（可先按 NOP/透明处理）、**MTE**（stub/忽略）、**FEAT 依赖的系统寄存器读值** | 新版 Android 二进制带 `.note.gnu.property`/BTI；不实现可能 loads 失败或行为偏差 |
| P3 | **SVE/SVE2/SME** | Android 用户态基线不需要（NDK arm64-v8a = Armv8.0）；仅服务器/AI 场景需要，**不建议为本项目投入** |

注：Android 用户态对 SVE 无硬性需求【事实：NDK 基线】；把它列 P3 是为了避免把资源投在难而无用的指令上。

### Q4. 分阶段路线与量化指标

| 阶段 | 内容 | 里程碑（量化） | 工作量【推断】 |
|---|---|---|---|
| M0 现状 | 纯解释 | 实测 48–67M insn/s；Linux/glibc 用户态 headless 跑通（已有 r50 证据） | 已完成 |
| M1 线程化解释 | computed-goto 分发 + 解码结果缓存 + 间接分支预测表；保持差分测试全绿 | 整数基准 ≥100M insn/s，访存基准 ≥65M insn/s（≥1.8×） | 3–6 人周 |
| M2 块级 TCG JIT v1 | 热块录制 + 模板发射 + jump-slot 直链 + SMC 页失效；解释器兜底 | 整数基准 ≥300M insn/s（5–6× 解释器）；Android headless 启动到 `adb shell`、`pm install` 成功；翻译块命中率 ≥80% | 2–3 人月 |
| M3 IR + 寄存器分配 | SSA IR + liveness + 线性扫描分配 + 条件码/标志内联 | 整数基准 ≥600M insn/s；中轻度 APK 可交互（简单列表/页面可用）；系统启动 ≤2 min | 3–5 人月 |
| M4 设备与图形 | virtio-gpu/fbdev 或宿主 OpenGL/ES 透传（thunk）、Binder/ashmem 伪设备、输入注入 | 真实桌面显示、动画帧率、APK 安装运行全流程 | 与 M2/M3 并行，取决于宿主条件 |

（锚点依据：box64 自述 Dynarec 相对解释器 5–10×；FEX 自述目标为原生 −25%–50%。arm-emu v1 目标取该区间下沿。）

### Q5. 取舍表：纯自研 vs QEMU linux-user 后端 vs 自研+TinyJIT

| 维度 | 继续纯解释（现状） | 改用 QEMU linux-user 做后端 | 自研 + 轻量 JIT 代码生成（TinyJIT/DynASM/AsmJit 类） | （备选）引入 QEMU system-TCG 源码 |
|---|---|---|---|---|
| 工作量 | 低（已投入） | 看似低，实则会卡在系统集成 | 中高（M1–M3） | 高（裁剪/适配/授权与架构耦合） |
| 性能上限 | 50–70M insn/s | 高（成熟 TCG） | 预期 300–600M+ insn/s，逼近同类项目 | 高 |
| 可控性 | 完全 | 差：受 QEMU 版本/上游支配 | 好：内核/验证体系自有 | 差：架构被 QEMU 绑架 |
| 符合项目原创目标 | 符合 | **不符合**（直接用成品核心，且违背「指令级内核自研」） | **符合**（借代码生成库≠借仿真内核） | 部分不符 |
| 对 Android 目标的适配 | 仅 headless 验收 | **不适配**：qemu-user 只翻名单程序 syscall，无法承载 Zygote/SystemServer/Binder 多进程与设备模型（官方文档明确其单程序+host 内核定位） | 适配：可在自有 machine/ABI 上增量扩展 | 适配但等于换内核 |
| KVM 备注 | x86 宿主无法跨架构加速（KVM 需同构 CPU 虚拟化扩展）；仅在 ARM64 宿主才有意义 | — | 同上 | 同上 |

**明确建议**：走「自研 + 轻量 JIT 代码生成」主线。TinyJIT 这类库（如 GitHub `srijan-paul/tinyjit`：Zig 写的 ARM64 教学 JIT；`dkvilo/tinyjit`：面向 Mac Silicon ABI 的轻量 ARM64 JIT，2026-12-13 检索）多为 **ARM64 目标**，而 arm-emu 宿主是 x86_64，因此实际应选 **x86_64 宿主发射器**（DynASM/sljit/AsmJit 或自研 mini-emitter），TinyJIT 更适合作为「最小 JIT 架构」的教学参照。同时**保留 QEMU 作差分/性能 oracle**，不并入内核。

---

## 8. 主要来源（访问日期 2026-12-13，另注者除外）

1. QEMU 官方文档：`docs/devel/tcg.rst`、`docs/devel/tcg-ops.rst`、`docs/user/main.rst`、`docs/system/introduction.rst`（gitlab.com/qemu-project/qemu master）。
2. Fabrice Bellard. *QEMU, a fast and portable dynamic translator*. USENIX 2005（出处经 Crossref/EuroSys'26 元数据核对）。
3. FEX-Emu：`Readme.md`、`FEXCore/Readme.md`、`docs/SourceOutline.md`（GitHub main）；fex-emu.com。
4. box64：`README.md`（GitHub main）；Tan et al., *Practical and Efficient x86-64 Emulation on RISC-V*, EuroSys'26，DOI 10.1145/3767295.3803574（2026-04-26）。
5. Unicorn2：`docs/FAQ.md`（GitHub master；自述基于 QEMU 5.0.1）。
6. DynamoRIO 官网（版本 11.92.20797，2026-12-11）。
7. Microsoft Learn《How emulation works on Arm》（更新 2025-11-07）；Microsoft DirectX 博客《A Step Forward for Gaming on Arm Devices》(2024)；Qualcomm OnQ 博客 (2025-11)。
8. Apple Developer《About the Rosetta translation environment》（©2026）。
9. BlueStacks 官方中文站更新说明（Hyper-V 兼容构建、Layercake 为公开第三方描述）；Waydroid/Redroid 文档与脚本（Houdini / libndk_translation native bridge 配置）。
10. Android NDK 官方文档《ABIs》（arm64-v8a = Armv8.0 only）。
11. 学术线索（经 EuroSys'26 参考文献核对）：DATE 2015 QEMU SIMD codegen；USENIX ATC 2024 CrossMapping；Loongson LAT、华为 ExaGear。
12. 本地实测：`tools/asm.py` + `emu64_run` 微基准（整数循环 249,812,167 insns；访存循环 349,737,030 insns），2026-12-13。
