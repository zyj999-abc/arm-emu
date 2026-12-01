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
- 2026-12-01 · A 账号（第 5 轮）· **页表遍历落地 + 卡点收敛到内核建表写入错位**（commit 见 git log L3.2-B）：① 用 dbg 包（linux-image-*-dbg_6.1.176-1_arm64.deb，tuna 可下）里的带符号 System.map/vmlinux 确认 PA 0x3AC0C = `__create_pgd_mapping_locked+0x13c`，其 `ldr x25,[x6]` 的基址是编译期常量（fixmap 窗口，VMEMMAP_START 下方），访问对象=内核自建页表的下一级表项；② 已实现 `mmu_walk()`：SCTLR_EL1.M=1 时按 TTBR1/0 真实遍历 4K/4 级客户机页表（块/页描述符均支持），失败回落旧恒等规则，回归全绿；③ 新增 tools/diag_fault.c（故障现场探针：倾倒 sctlr/ttbr/tcr/寄存器 + 手动逐级遍历 + TTBR 写入 hook），clang 手动编译：`clang -g -O1 -I core -I tools -o build/diag_fault tools/diag_fault.c core/arm64.c core/machine.c core/boot.c`；④ **装载基址修复**：内核页表的 __pa 全链按真机惯例 PHYS_OFFSET=0x40000000 计算，原模拟器把 Image 平铺在 PA 0 导致 TTBR1 等整体偏差。已改：boot.c 装载到 0x40000000（ARMEMU_PHYS_BASE）、mkdtb.py memory 节点改 memory@40000000、legacy 直通公式 PA=VA-0xFFFF800008000000+0x40000000、CLI boot 默认 mem=1GB+64MB。修复后实测 TTBR1 两次写入（reserved_pg_dir/init_idmap、init_pg_dir）符号全部对位正确；⑤ Image 内的 zstd/xz 帧是许可证文本诱饵，非压缩负载——**Image 本体未压缩**，文件偏移=PA，无需解压，直接可反汇编。
- 2026-12-02 · A 账号（r6/r7 补记）· **MMU 开启后已进入内核高地址 VA，当前卡点=内核 BUG() 自检陷阱 `brk #0x800`（VA 0xffff80000803b124，PA≈0x403b124）**。r6/r7 修复（commit `2085227`）：① ADD/SUB 立即数 sh 位改取 bit22；② mmu_walk 二级块描述符 block_bits 按本级位宽（PUD 30/PMD 21）；③ mmu_walk 表基址/PA 掩码收紧 bits47:0（bits51:48 属性位不计入 PA）；④ UBFM LSL 别名移位量=w-immr；⑤ CSEL/CSINC/CSINV/CSNEG 匹配掩码改锁 bits30-21（0x7FE00000）——旧掩码把 Rn 字段（bits9-8）当固定 00 位，致 `csel x2,xzr,x0,lt`（0x40cf011c）未实现。实测越过 0x40cf011c，MMU 开启走 mmu_walk 全路径。工具：新增 tools/diag_ctpt.c；diag_fault.c 增环形指令缓冲/TTBR 观测。回归全绿（单元 failures=0 / 差分 9/9 / 编码 53/53）。证据：build/boot-r7.log、build/diag-r7.log。下轮：用 dbg 包 System.map 定位 brk 所在函数与调用链，diag_fault 环形缓冲比对进入陷阱前指令路径，逐条修复。
- 2026-12-02 · A 账号（r8）· **BUG() 陷阱根因闭环：CSEL 无条件选 Rn（commit `f00253c`）+ 指令补齐批次（commit `1a831b1`）**。定位链：dbg 包（tuna 下载 linux-image-6.1.0-50-arm64-dbg_6.1.176-1，普通 image 包的 System.map 只是占位）带符号 vmlinux → addr2line 判定 brk 落点=alloc_init_pud（mmu.c:329 `BUG_ON(pud_val(old_pud)!=0 && pud_val(old_pud)!=*pudp)`）→ diag_fault 监视链收敛到 `pgd_addr_end` 的 `csel x28,x28,x21,lo`：CSEL 实现无条件取 Rn、完全忽略 taken。内核 fixmap_remap_fdt（virt=0xFFFFFFFBFFDC0000,size=2MB,alloc=NULL）本应一轮退出，却因 cond=false 仍选 boundary 越入空 pgd 504 → p4d_none + BUG_ON(!pgtable_alloc) → brk #0x800。修复：`res = (taken ? rn : rm) & mask`；新增单测 csel taken=false 应选 Rm（此前差分/单测只覆盖 taken=true 全绿，教训：**条件选择类必须双向用例**）。注意：PTE 高位 0xe8<<48 是 6.1.176 内核自身的软件位（movk x2,#0xe8,lsl#48），非杂散值。随后按同法补齐：HVC（hyp-stub 契约，调用即返回）→ 解锁 finalise_el2；UMULL/SMULL → 解锁 sched_clock；BLR → 解锁 sched_clock blr x0；LDRSW → 解锁 cgroup_css；ID_AA64MMFR2_EL1(0xD5380740) → 解锁 kaslr_requires_kpti。每步 make check 全绿。**新卡点（下轮起点）**：已再前进一步——补齐 ADD/SUB 扩展寄存器形式（bit21=1，option/imm3；原被误当 imm12 立即数，致 vsprintf `pointer` 计算跳表 `add x6,x5,w6,sxth #2` 野跳转）后，最新现场（diag-r8n.log 重跑版）：err=3 数据访存故障，pc=0x40c8ead4（PA 区，MMU 关或 idmap），fault_addr=0xfdfdfdfe3f7b7df0（形似内核毒值/未初始化模式）。下轮：addr2line 定位 pc 符号 + 盯该访存的来源指针链。**已定位（r9 续）**：pc 符号=__pi_strlen（strlen.S:194 `ldp x2,x3,[x1]`），调用链=do_settimeofday64（timekeeping.c:1347，hctosys 设系统时间）→ clock_was_set（0xffff800008163c94）→ … → strlen(x0=0xfdfdfdfe3f7b7dfc 毒值)；调用点执行于 PA 形式 pc（cpu_replace_ttbr1 的 idmap 段，正常）。即内核已推进到**时间子系统 hctosys 阶段**（距横幅极近）；毒值指针疑为更早某次写坏的数据（0xfdfdfdfe3f7b7df0 形似未初始化/污染模式），下轮：① 在 clock_was_set 内部各 bl 前后 dump x0，定位 strlen 的直接调用者；② 排查 hctosys 读到的 RTC/时钟数据是否被模拟器某语义缺口写坏。**追加观测（diag-r9e.log）**：故障时 sctlrM=1、ttbr1=0x41652000（reserved_pg_dir，cpu_replace_ttbr1 idmap 段正常切换）；紧邻的 fdt_path_offset 调用参数 fdt=0x4236e000/path=0x417d8000 语义颠倒（path 疑被换成 fdt 地址）——do_settimeofday64 不可能调 fdt 解析，**指向 cpu_replace_ttbr1 前后某次分支/返回语义仍有缺口**，下轮从 clock_was_set 内部（0xffff800008163c94）逐 bl 跟踪 x0/x6 演变即可收敛。**决定性结论（diag-r9f.log）**：clock_was_set 的 VA 形式钩子（0xffff800008163ce4 等）全程未命中——即该函数以 **PA 形式 pc** 执行（PA=0x41663c94+，与 lr=0x4166715c 一致）。PA 形式执行非 idmap 代码时 adrp/adr 等 PC 相对寻址全部算错，正是毒值指针的来源。下轮首要任务：定位**执行流何时从 VA 形式 pc 滑入 PA 形式**（疑 cpu_replace_ttbr1 的 idmap 段返回 VA 的分支，或其前后的 bl/ret 缺口），方法：探针监测「pc 高位从 0xffff8000 变为 0x0000004x 的首次时刻」并 dump 前后 8 条指令与 lr。**检测器现状（diag-r9g.log）**：相邻指令比较版检测器未命中（尾部整段均 PA 形式：`bl 0x97d89e16`@0x41667158 → strlen@0x40c8e9b0，lr 链 0x4166715c→0x416671fc→0x416684cc），说明滑移非相邻指令间发生——可能经 take_exception/eret 或更早的例外窗口切换，下轮改用全局标志「曾见 VA 后首个 PA 即停」并 dump 例外进出（vbar_el1/elr_el1）。已确认无碍线索：idmap 段本身正常（ttbr1 切 reserved_pg_dir 是预期行为）。**决定性进展（diag-r9g/h 日志）**：全局标志版检测器仍未命中且 VA 形式钩子（p4d-ck/setpte/map-call）全程静默——即当前构建下**内核引导尾部整段以 PA 形式 pc 执行，从未切换回 VA**。对照 r8f（LDRSW/mmfr2 修复前）曾达 VA cgroup_css：回归窗口锁定在 mmfr2 修复后暴露的 `__primary_switch` KPTI 分支路径（kaslr_requires_kpti 返回值改变 head.S 的 VA 切换序列）。下轮：反汇编 head.S `__primary_switch`（PA 0x4166xxxx 段）MMU-on 后的 br-to-VA 序列，核对 x4/x23 的 VA 计算与 RELA 填充值；探针在 msr sctlr_el1（二次置 M=1）后 dump br 目标寄存器。**根因画像（r9 定量）**：尾部执行的 PA=0x4166715c 与内核自身页表映射的 PA=0x4016715c 相差 **+0x1500000**——Image 内嵌内核文本存在两份（引导入口 image offset 0x1668d90 落在第二份内），MMU 后 VA 线性映射指向第一份（PA 0x40xxxxxx）而 pc 在第二份（PA 0x4166xxxx）执行，双拷贝混用令相对寻址/绝对地址互相矛盾（毒值指针与 fdt 参数颠倒皆源于此）。下轮候选方案：① boot.c 装载/入場基址改为与内核页表假设一致（_text=PA 0x40000000 对应的第一份），或 ② 对齐双份拷贝（去重）；改后复跑 boot 验证 VA 执行恢复。旧线索存档：野跳转现场 x7 含 ASCII "ERROR"、x19 指向 rodata 字符串——内核曾进入报错/打印路径。补充现场线索（diag-r8o.log）：x5=0xffff800008cb2a3c（合法内核文本地址）与野 pc 仅高 16 位不同（0xffff8000→0x00026400，疑似 ADRP 类高位计算或加载污染）；x7=0x726f7272450a3201 含 ASCII "ERROR" 字符串、x19 指向 rodata 字符串（0xffff800009cb3bb7，奇地址）——野跳转发生在内核报错/打印路径附近。**重大线索**：x5 落在 vsprintf 的 `pointer`（%p 打印，vsprintf.c:2397）内——内核已进入 WARN/BUG 报错打印流程，推进深度远超预期；且 boot CLI 的 out 为空，**UART/earlycon 输出可能未被捕获**——下轮优先核实 earlycon 打印是否丢失（若丢失，内核报错信息一直未被看到，可据此直接读出真实卡点）。已核实：mkdtb.py 默认 bootargs 已含 `console=ttyAMA0 earlycon=pl011,mmio,0x09000000`，UART 捕获链路完好（machine.c uart_wr 写 DR 即回调 out_cb）——**out 为空说明野跳转发生在内核任何 UART DR 写入之前**，报错文本是在 sprintf 缓冲阶段被野跳转打断的，符合 vsprintf pointer 现场特征。证据：build/boot-r8b.log~boot-r8f.log、build/diag-r8b~r8m.log。
- 2026-12-02 · A 账号（r9）· **野跳转根因闭环：ADD/SUB 扩展寄存器形式未实现（commit `7f4a104`）**。定位链：diag_fault 环形缓冲锁定野跳转前一条 pc=0xffff800008cb2a38 → 带符号 vmlinux capstone 反汇编=vsprintf `pointer()`（%p 处理）跳表分发 `br x6`：`adrp x6` + `ldrh w6,[x6,w5,uxtw#1]` + `adr x5,0x8cb2a3c` + **`add x6,x5,w6,sxth#2`（0x8B26A8A6）** → 探针实证 add 前后 x6 从 0xb9 变 0x2640008cb2a3c=0x5+(0x2E4<<32)，即旧实现把 bit21=1 的扩展寄存器形式当移位寄存器，option<<3|imm3(=42) 被误作移位量（0xb9<<42）。修复：ADD/SUB 寄存器块按 bit21 分流，实现 option(UXTB/UXTH/UXTW/UXTX/SXTB/SXTH/SXTW/SXTX)+imm3；双向单测（sxth 正向 +0x2e4 / 负向 -2<<2 符号扩展 / sub 扩展）。回归 make check 全绿（单元 failures=0 / 差分 9/9 / 编码 53/53）。**新卡点（下轮起点）**：err=3 访存故障，pc=PA 0x40c8ead4（VA 0xffff800008c8ead4 = `strlen`+0x124），故障指令 `ldp x2,x3,[x1]`，x0=x1=0xfdfdfdfe3f7b7df0/dfc（0xdf 填充模式=未初始化/被污染内存），x30=PA 0x4166715c（Image 偏移 0x1667158，stub/引导段代码，`mov x0,<常量串>` 后 bl 调入 strlen 链）；此时 ttbr1=0x41652000（非 r8 的 0x4200b000）。下轮建议：① 用探针盯 Image 偏移 0x1667158 调用点的 x0 来源（谁把字符串指针换成 0xdfdf 垃圾）——查该函数的调用链与缓冲区初始化；② 核对 stub 段 memcpy/str 类指令语义；③ 结合 System.map 解析 x30 链回溯。证据：build/diag-r9b.log、build/boot-r8*.log。
- 2026-12-01 · A 账号 · 当前卡点（下轮起点）：版本横幅仍未达。新收敛的根因：**内核 head.S 自建 init_pg_dir 的表内容损坏**——实测 init_pg_dir root[256]=0x4200B003（正常 TABLE 项，指向 root 自身应为 PUD 表）且 root[0]=0x4200B00300（=同一描述符 <<8 的错位写入，落在低 0x800 处），fixmap 窗口 PTE 因此为 0 → `__create_pgd_mapping_locked` 遍历失败。下轮建议：① 用 diag_fault 的 step-hook 盯 head.S `__create_page_tables` 的 `__create_table_entry` 写表循环（`str x16,[x4,x5]` 类寄存器偏移 STR），逐条比对写入地址/值——疑点集中在「寄存器偏移访存的 scale/extend 处理」或某条 STR 被多写一次（值 <<8、地址 -0x800 恰为字节错位形态）；② 修复后以 mmu_walk 全路径直通（legacy 回退应不再命中）复跑 boot 至横幅；③ 每改一处 make check + diag_fault 快速回归。证据：build/boot-walk.log（最新实测）、本轮 run 日志。

## 6. 下一步（本轮 B 账号任务）
**L3.2-B：引导真实内核跑到 `Linux version 6.1.0-50-arm64` 横幅。**
要点：
1. 引导层处理 vmlinuz 的 MZ/EFI-stub 复合结构（跟随 code1 分支），必要时改用已解压出的裸内核本体；
2. 缺什么指令/寄存器按 PLAN 的清单补，逐项加入单元+差分用例；
3. 每个里程碑：实现 + `make check` 回归 + git 提交 + 更新本文件第 5 节与 README 状态表；
4. 遇真实卡点先定位 PC 与反汇编，形成"定位→修复→回归"闭环，禁止跳过或伪造。

## 7. 纪律（沿用）
三实现互为基准（C 被测 / Python refmodel / clang 编码对拍）；「理论上能跑」不算完成，必须有本机可复现实测；所有改动落在本目录内；环境受限项写明替代验证。
