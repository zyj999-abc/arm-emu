# arm-emu 交接文档（HANDOFF）

> 用途：**任何一次新的 agent 运行（无论哪个账号）先读本文件**，再按「6. 下一步」开工。
> 每轮结束后必须由当轮 agent **更新本文件的进度区（第 5 节）**，保持与实际代码/测试一致。
> 最近更新：2026-12-01（B 账号 AAAandshjaj 接棒前基线）

## 1. 总目标（用户原意，不可收窄）
在 x86_64 Linux 上运行一台**从 0 自研的 ARM64 模拟器**，复现真机从加电到 App 的全链路计算行为：
真实 Linux 内核可引导、Android arm64 可运行、可安装 APK、可 root、可用 Frida hook 拿到与真机同源的调试数据；并具备指令级 trace/快照等真机不具备的观测能力。
- 顶层设计见 `docs/ARCHITECTURE-PROPOSAL.md`（纲领：契约核优先 / 语义单源+代码生成 / 双模态执行 / 宿主委托 / 确定性一等公民）。
- 迭代计划见 `docs/PLAN.md`。现状与既有分层见 `README.md`、`docs/ARCHITECTURE.md`。

## 2. 账号轮换（本项目会有两个账号交替跑）
两个 AtomGit 账号的 CodingPlan 5h 窗口相互独立，错峰使用以最大化额度：

| 账号 | 身份 | 窗口重置时间 | 凭据档案 |
|---|---|---|---|
| A | zyj-1234 (Zhan Yang Jia, 13972852039) | **21:05** | `tools/atomcode/accounts/zyj-1234/` |
| B | AAAandshjaj (AtomGit Dev, 15689010721) | **21:01** | `tools/atomcode/accounts/AAAandshjaj/` |

**切换步骤（换号续跑前必做）**：
1. 备份当前 `~/.atomcode/auth.toml` 到对应档案目录（如有更新的 token）；
2. 用目标账号档案覆盖：`cp accounts/<acct>/auth.toml ~/.atomcode/auth.toml`（config.toml 一并同步）；
3. **检查并恢复偏好**：`default_provider/default_model = "AtomGit-glm5.3-flash"`，且 `[permissions] default_mode = "auto"`（`login` 会把默认模型重置回 qwen）；
4. 用 `atomcode status` 确认账号身份无误后再启动任务。

运行方式：`setsid ./bin/atomcode ... > ../run-<tag>.log 2>&1 < /dev/null &`（前台 ~2 分钟会被超时杀，必须 setsid 挂后台）。

## 3. 当前进度快照（截至 2026-12-01）
- L1 内核 + L2 设备模型：✅ 全绿。
- **L3.1 引导协议层**：✅ Image 头解析 / DTB 构造与 x0 传递 / EL2→EL1 降落 / UART；修复 B/BL 解码位(bit31)、ERET 跨 EL 缺陷；`make boottest` 通过。
- **L3.2-A**：✅ LDP/STP、ADR/ADRP、只读系统寄存器（MIDR/MPIDR/ID_AA64*/CTR）、CLI `boot` 子命令 + 指令级 trace。回归：编码对拍 53/53、差分 8/8、单元 failures=0。期间修复 LDP/STP offset imm 遗漏等多处真实缺陷。
- git 历史：`95091ec`(L3.1) → `6d1486e`(LDP/STP/ADR) → `76785bd`(系统寄存器) → `ad66773`(CLI boot/trace)。

## 4. 关键资产与工具
- 项目：`~/.meituan-catpaw/9059709907/desk_default_workspace/arm-emu/`（git 仓库，每轮请提交）
- 内核镜像：`build/Image`（Debian linux-image-6.1.0-50-arm64）；发现其为 **MZ EFI-stub 复合镜像**（非裸 Image），真实内核入口约在 0x1668D90(stext)，本体经 zstd 压缩（本机无 zstd，可用 Python lzma 处理其中的 xz 流兜底）
- 常用命令：`make check`（编码/差分/单元回归）、`./build/armemu boot build/Image`、`./build/armemu run <elf>`
- 交接记录：`docs/HANDOFF.md`（本文件）、运行日志 `workspace/开发/tools/atomcode/run-*.log`

## 5. 进度区（当轮 agent 结束时更新，格式：日期 账号 · 事项 · 证据）
- 2026-12-01 · zyj · L3.2-B 进行中：完成 MZ 头识别与内嵌内核提取方案设计，因 5h 窗口耗尽中断；卡点=引导层需按 code1 分支进入 stext。实测输出见 run-armemu-r2.log。
- 2026-12-01 · B 账号 · L3.2-B 推进：① 修正 MZ 判定（code0 低 16 位），boot 跟随 code1 进入 stext（0x1668D90）；② 补齐指令批次（C/refmodel 同步，clang 实测编码）：屏障/hint、UBFM/SBFM/BFM/EXTR（UBFX/SBFX）、逻辑立即数/TST/BIC、CSEL/CSINC/CSINV/CSNEG、CCMP/CCMN、LSLV/LSRV/ASRV/RORV、CLZ/REV/REV16/REV32/RBIT、TBZ/TBNZ、LDR(literal)、寄存器偏移与 imm9 LDR/STR；③ 修正访存基址语义（寄存器 31=SP，原被当作零寄存器，曾致 stub 在 0x16671E0 的 STP 越界）；④ 恒等映射直通（内核高地址 VA 0xFFFF8000_08xx_xxxx 按 PA=VA&0x7FFFFFFF），DTB 增加 earlycon bootargs；⑤ 系统寄存器扩到 ~40 个（CNTVOFF_EL2/DCZID_EL0/MDSCR_EL1/CPACR_EL1/GIC 组等）。回归：make check 全绿（单元 failures=0 / 差分 9/9（新增 l32b_insns.asm）/ 编码 53/53）。实测：解压内核已执行约 2.1 亿条指令，横幅未达。
- 2026-12-01 · B 账号 · 当前卡点（下轮起点）：内核解压完成后空转在 stub 拷贝循环 0xCF045C~0xCF0478（`ldp x12,x13,[x9],#0x18` / `str x14,[x12,x23]`），反复向 VA 0xFFFF800009E04568 写（已映射直通 PA 0x1E04568）。疑似循环退出条件（计数/边界寄存器）或更早的语义缺陷；建议下轮用 PC 直方图 + 寄存器快照比对真实内核解压算法（python lzma/zstd 参考实现）定位。证据：build/spin-hot.log、build/boot-l32b.log。
- 2026-12-01 · A 账号 · **空转卡点已消灭**（commit `6561811`）：0xCF045C 循环实为 head.S `__relocate_kernel` 的 ELF RELA 处理，实测 x9 净步进 +0x10 而非 +0x18——根因是 imm9 访存块把 00=unscaled（LDUR）当 post-index 写回基址且丢弃 unscaled 偏移，`ldur x14,[x9,#-8]` 每条把 x9 减 8 抵消了 LDP 的 +0x18，全表错位、永不退出。连带修复：①恒等映射改为 PA=VA-0xFFFF800008000000（原 VA&0x7FFFFFFF 偏 128MB，RELA 写入丢失致字面量 0xCF04F0 未被填充、`br x8` 跳 0 后从 stext 重启、整轮重跑）；②ADD/SUB 立即数 Rd=31 SP 语义（S=1 时仍为 XZR）；③取指先翻译 PC；④补 8/16 位寄存器偏移与无符号立即数访存、PRFM(NOP)、LDXR/LDAXR/STXR、SP_EL0/tpidr_el1/el0/tpidrro/contextidr/osdlr/oslar 等系统寄存器；⑤新增 tools/diag_reloc.c（可复用的重定位循环诊断器，用法见文件头）。诊断手法：capstone 反汇编 + 定制 step-hook 观测 x9 步进/RELA 条目真值/sp 变化链，全程实测闭环。回归 make check 全绿。
- 2026-12-01 · A 账号 · 当前卡点（下轮起点）：内核已推进至 `start_kernel` 内存初始化区（远超上一轮 2.1 亿步空转点），但**版本横幅未达**。故障点 PA≈0x3AC0C（VA 0xFFFF80000803AC0C）：`ldr x25,[x6]` 访存越界，x6 = x19 + 链接期常量 0xFFFFFBFFFDA33000 后溢出为 0xDFFFFBFFFDA33000；寄存器现场含 VMEMMAP 基址 0xFFFFFC0000000000 与 0xFFFFFBFFFDC00000 等值。判断：内核此时已启用自身页表并开始访问 vmemmap/线性映射等**非恒等映射 VA 区间**，`mmu_boot_translate` 的单一公式无法覆盖；DTB 加 `nokaslr` 无效（该常量为链接期值，非 KASLR 运行时产生）。下轮建议：①从 Image 内 kallsyms/符号表确认 PA 0x3Axxx 处函数名与调用链（caller x30=0x803ABAC）；②评估为 mmu_boot_translate 增加线性映射（PAGE_OFFSET+PA）与 vmemmap（可挂后备 slab）规则，或实现真正的客户机两级页表遍历（swapper_pg_dir 就在内存里）；③每改一处用 tools/diag_reloc.c + fault_addr 快速回归。证据：build/boot-fix.log（最新）、build/diag_reloc 输出见本轮 run 日志。

## 6. 下一步（本轮 B 账号任务）
**L3.2-B：引导真实内核跑到 `Linux version 6.1.0-50-arm64` 横幅。**
要点：
1. 引导层处理 vmlinuz 的 MZ/EFI-stub 复合结构（跟随 code1 分支），必要时改用已解压出的裸内核本体；
2. 缺什么指令/寄存器按 PLAN 的清单补，逐项加入单元+差分用例；
3. 每个里程碑：实现 + `make check` 回归 + git 提交 + 更新本文件第 5 节与 README 状态表；
4. 遇真实卡点先定位 PC 与反汇编，形成"定位→修复→回归"闭环，禁止跳过或伪造。

## 7. 纪律（沿用）
三实现互为基准（C 被测 / Python refmodel / clang 编码对拍）；「理论上能跑」不算完成，必须有本机可复现实测；所有改动落在本目录内；环境受限项写明替代验证。
