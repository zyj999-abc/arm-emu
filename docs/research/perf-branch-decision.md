# opt/l35-perf 分支分叉分析与处置建议（只读分析）

> 分析日期：2026-12-13。分析对象：`arm-emu`，`master` HEAD=`2aa7b12`（⑩t，2026-12-06），分支 `opt/l35-perf` HEAD=`e589b05`。
> 性质：**只读分析**。未执行 checkout/merge/rebase/delete/commit/clean，未改动任何受版本控制文件；本报告是本轮唯一写入物。
> 输入：`git log/show/diff/merge-tree/patch-id` 实跑 + `docs/research/arm64-emulation.md` §0/§1/§7-Q4 + `docs/PLAN-NEXT.md` §4.5/§6.5 + `docs/research/audit.md` §2.2/§8.2-6。

---

## 1. 结论摘要

**建议：选择性合并 + 归档。** 即把 `79c21b1` 的新增素材（3 份设计/基线文档 + `opt/tcg_proto/` 原型）摘取入库，**放弃** `e589b05`（该提交是主线已有变更的重复），随后给分支打归档 tag、不再维护。

- **不选「整体 merge」**：`git merge-tree` 实测在 README.md、docs/HANDOFF.md、docs/MILESTONES.md 三处冲突，且冲突源 `e589b05` 与主线 `2ee8cde` 是**同一变更的两份副本**（作者时间戳同为 2026-12-04 11:42:20 +0800，提交信息逐字相同），合并只会引入无价值冲突。
- **不选「直接归档了事」**：`79c21b1` 的 JIT 设计文档与可运行原型正是 PLAN-NEXT M10（JIT 原型）与 §4.5 第二阶段的直接输入，归档不取等于把 M10 的前期成果丢掉。
- **不选「保留观察」**：分叉已 behind 82（fork point `e7878ae`，2026-12-03 00:06），TD-04 是 PLAN-NEXT 明列的 P0 技术债，继续挂账只会让分支再腐烂一轮。

---

## 2. 分叉事实（实跑数据）

| 项 | 结果 |
|---|---|
| `git log --oneline master..opt/l35-perf` | 2 条：`e589b05`（docs 清理）、`79c21b1`（A 线 TCG 研究+原型） |
| `git log --oneline opt/l35-perf..master \| wc -l` | **82** |
| `git merge-base master opt/l35-perf` | `e7878ae43a270d62e6672214a09a44732e5b380c`（`fix(L3): r28 FAR_EL1/ESR_EL1 …`，2026-12-03 00:06） |
| `git rev-parse` | master=`2aa7b1275127a0042fa31c42b3f1ba03fe8062a9`；分支=`e589b05ac6bbf4955bc2bbc9b667201141cffd61` |
| `git diff --stat master...opt/l35-perf` | 17 文件、+1489/−53；其中 **14 个新增文件**（3 文档 + 10 原型文件 + 无目录项）、3 个修改文件（README/HANDOFF/MILESTONES）、`.gitignore` +2 |
| `git merge-tree --write-tree master opt/l35-perf` | exit=1：README.md、docs/HANDOFF.md、docs/MILESTONES.md **CONFLICT (content)**；其余全部自动合并 |
| 关联 worktree | `arm-emu-opt/`（项目根的兄弟 worktree），检出 `opt/l35-perf`，干净（仅未跟踪 `tools/kernel-db`） |

分支提交链：`e7878ae` → `79c21b1`（原型，父=merge-base）→ `e589b05`（docs 清理）。

---

## 3. 分支内容清点与评估

### 3.1 `79c21b1` — A 线 TCG 翻译架构研究与低耗翻译层原型（2026-12-03 01:40）

新增 14 文件、1452 行，**与 master 无路径重叠**（全为 A 状态），可整体摘取：

| 素材 | 内容 | 评估 |
|---|---|---|
| `docs/TCG-STUDY.md`（166 行） | QEMU TCG 十节拆解（decodetree/IR/TB/懒标志/块链接/精确异常/SMC/上下文切换），每项「机制/代价/可借鉴点」 | **高价值**：与 arm64-emulation §2 互补，把「可借鉴清单」落到机制层；明确主张「完整 IR 对本项目是过度设计」，与 §7-Q5「自研+轻量发射」结论一致 |
| `docs/JIT-DESIGN.md`（172 行） | 低耗翻译层设计：T0/T1 指令分层、TB 缓存+jmp_cache、双模切换、懒 C/V、两出口链接、C vs Rust 选型论证、`core/arm64.c` 最小侵入接入点（新增 `core/tcg.c/.h` + `emu64_run` 双模分发 + `mem_write` 失效钩子） | **高价值**：§4.5 第二阶段（热块录制+模板发射+jump-slot 直链+解释器兜底）的现成设计；接入点方案与 arm64-emulation §7-Q2 的集成点建议（`jit_lookup`、访存 fast path、mem_hook、step_hook 块级化）方向一致 |
| `docs/PERF-BASELINE.md`（60 行） | 原型加速比：bench_sum 9.51x / dt_fib 2.27x / dt_mem 4.37x，含 difftest 全绿记录与复现命令 | **中等价值，须改写标注**：见 §3.3 限制 |
| `opt/tcg_proto/`（10 文件 ~940 行） | 自包含闭环：`tcg_core.c`（迷你解释器+共享 helpers）、`tcg_jit.c`（x86_64 手写字节流发射、TB 缓存、直接块链接、懒 C/V）、`difftest.c`（逐条+终态对拍）、`bench.c`、3 个 asm 程序、独立 Makefile | **高价值原型**：证明「解码即发射+直链」数百行即可跑通并显著超解释器；但**尚未接入 core**、**SMC 失效未实现** |

原型代码质量核查（实读源码）：

- 结构清晰、职责隔离（emit/API/helpers 分层），`difftest` 具备逐条 X0–X30/PC/NZCV 与整块内存 memcmp 双模式，工程纪律好。
- **限制 1（关键）**：对拍双方是「原型自带迷你解释器 vs 原型 JIT」，**不是** `core/arm64.c` vs JIT。全绿只证明内部自洽，不证明与主内核语义一致（迷你解释器自身有简化，如 imm 进位在 64 位域计算、无 MMU/MMIO/异常注入路径）。
- **限制 2（关键）**：JIT-DESIGN §3/§5 与 TCG-STUDY §7 承诺的 SMC 区间失效（`tb_invalidate_range`/`tb_phys_ranges`/epoch）**在代码中不存在**（全仓 grep 无 invalidate/phys_range/epoch/mprotect/SIGSEGV）。原型内存平坦、无自改代码场景，也未覆盖。
- **限制 3**：PC 以 32 位写入上下文（`mov [rbx+pc], imm32`）、内存固定 1MB、无 64 位地址与 MMIO 慢路径——接入主线时必须重写状态映射，不能直接搬。
- **限制 4（卫生）**：`tcg_jit.c` 存在 1 个 U+FFFD 替换字符（第 99 行注释乱码字节）；无 CI 接线（独立 Makefile，不进 `make check`）。

### 3.2 `e589b05` — 文档合规清理（2026-12-04 11:42）

改动 README.md、docs/HANDOFF.md（小节重排 1–6）、docs/MILESTONES.md 的合规表述，共 +37/−53。

**判定：冗余，建议不取。** 证据：

1. 主线存在**同一变更**：`master` 上 `2ee8cde`（同名提交信息、同一作者时间戳 2026-12-04 11:42:20 +0800，README/HANDOFF/MILESTONES 三文件同构改动）。
2. 主线当前状态已满足该清理目标：`docs/HANDOFF.md` 已无内部开发环境相关表述命中，章节为 1–6；`docs/MILESTONES.md` 第 3 行已是「公开，可直接搜索」；README 远程仓库行已被后续提交移除。
3. `git merge-tree` 在该三文件上的冲突，全部由这份重复变更的不同 base 引起，属纯噪音。

---

## 4. 与主线 JIT 三阶段建议的对照

arm64-emulation §7-Q4 / PLAN-NEXT §4.5 的三阶段：①线程化解释（≥100M/≥65M insn/s）→ ②块级 TCG v1（≥300M、命中率 ≥80%、SMC 页失效+解释器兜底）→ ③SSA IR+寄存器分配（≥600M）。

| 阶段 | 分支素材覆盖度 | 说明 |
|---|---|---|
| ① 线程化解释 | **未覆盖** | 分支直接从块级 TCG 起步；computed-goto 分发/解码缓存仍需按 PLAN-NEXT JIT-01 另做 |
| ② 块级 TCG v1 | **设计完整、原型部分覆盖** | 热块（静态分层而非在线计数）、模板发射、jump-slot 直链、解释器兜底均已实现；**SMC 页失效仅停留在设计**，未实现——这是 ART 前置 P0.5 / ISA-03 的硬缺口 |
| ③ SSA IR | 明确不做（设计文档论证「完整 IR 对本项目过度设计」） | 与 §4.5 第三阶段不冲突，属触发条件未到 |

其他一致性：语言选型结论（C，复用 `emu64`/`step()`/`mem_*`）与 §7-Q5「自研+轻量发射器」一致；「QEMU 仅作机制依据与 oracle、不并入内核」与 §2/§7-Q5 一致；原型明确声明「不引入 LLVM/DynASM」，符合「低耗」约束。

**是否值得并入主线：值得（限 3.1 素材）。** 理由：为 M10 提供经过实跑验证的设计基线与可运行参照，缩短 JIT-02 的启动路径；且新增文件零冲突、零侵入（不改 core/不改主 Makefile），风险极低。

---

## 5. 处置建议与推荐步骤（**仅建议，未执行**）

**决定：选择性合并 `79c21b1` 素材 → 主线提交 → 分支打 tag 归档。**

推荐步骤（在 master 上执行；执行前须知：当前工作区有未提交的 `tools/diag_r50f.c`、`tools/t_r50d.c` 修改与未跟踪的 `docs/PLAN-NEXT.md`、`docs/research/`，须先确认归属，勿被卷入提交）：

1. `git switch master`，确认 `git status` 干净或先处理上述未提交项。
2. 摘取新增素材（二选一）：
   - `git cherry-pick -n 79c21b1`（其父即 merge-base `e7878ae`，预期无冲突；`.gitignore` 两行 master 自 fork 后未改动，直接落入）；或
   - `git restore --source=79c21b1 -- docs/JIT-DESIGN.md docs/TCG-STUDY.md docs/PERF-BASELINE.md opt/tcg_proto .gitignore`（更精确，只取 14 个新文件+2 行 ignore）。
3. **不摘 `e589b05`**；在提交信息中注明「来自 opt/l35-perf 79c21b1」。
4. 入库前修订（同批或紧随一个 docs 提交）：
   - `docs/PERF-BASELINE.md` 更名/改题为**原型加速比基线**，避免与解释器基线混淆（见 §6）；
   - 在 PERF 文档顶部加「限制声明」：对拍为原型内部自洽（非 core 对拍）、无 SMC/MMU/MMIO、数字不代表 M2 验收；
   - 核对 `docs/JIT-DESIGN.md` §10 引用的 `core/arm64.c:1564` 行号与 master 现状；
   - 清理 `tcg_jit.c` 的 U+FFFD 乱码字节；`make -C opt/tcg_proto test` 现场复跑一次留痕。
5. 归档：`git tag archive/opt-l35-perf e589b05`（建议附注 tag：含「分支已合并素材至 master，停止维护」），分支本身可保留至 M10 结束再删；同步更新 `docs/PLAN-NEXT.md` TD-04 与 `docs/research/audit.md` §2.2/§8.2-6 状态为「已决策：选择性合并+归档」。
6. M10 开工前补齐原型缺口（不设障碍但需登记）：SMC 失效实现、PC/地址 64 位化、MMIO 与异常慢路径、接入 `tests/` 差分（core vs JIT）、CI 接线。

---

## 6. PERF 实测基线入库建议

现状：48–67M insn/s 基线只存在于 `docs/research/arm64-emulation.md` §1（未跟踪的工作区报告），**生成用裸机循环源码未持久化**（当时为临时构造，仓库中查无 `.asm`/工具）；分支上的 `docs/PERF-BASELINE.md` 则是另一回事（原型 9.5x/2.3x/4.4x），名字易撞车。

建议落地方案：

1. **新建 `docs/perf-baseline.md`**（master），内容结构：
   - 口径与环境：x86_64 容器、无 KVM/root、`cc -O1/-O2`、CLOCK_MONOTONIC 墙钟；`emu64_run(e, entry, max_insns)`，`emu64_cycles()` 即精确指令数。
   - 微基准表（引 arm64-emulation §1 原始数据）：紧整数循环 249,812,167 insns，-O1 3.74–3.94s（3 次）→ 63–67M insn/s；-O2 单次 2.71s → ~92M（标注「未重复，疑偏乐观」）；访存混合 349,737,030 insns，-O1 7.26s / -O2 6.80s → 48–52M insn/s；**保守取值 45–70M insn/s**。
   - boot 墙钟基线：~6M insn/s（audit §4.3，有界 CLI boot，预算耗尽 rc=1 err=0），与微基准分列，不得混用。
   - 复现命令清单：`tools/asm.py` 生成两个循环程序 → `emu64_run` 计时 → inst/s 计算；写明迭代结构（5 条/迭代 ADD×3+SUBS+B.NE；7 条/迭代含 2 次访存）。
   - 防误用声明：原型加速比（9.5x 等）不可作为 M2 ≥300M insn/s 的验收证据，验收须 core 接入后实测。
2. **持久化基准资产**：把两个循环的 `.asm` 源与计时工具入库（建议 `tools/bench/interp_int.asm`、`interp_mem.asm` + `tools/bench/bench_interp.c`），并在主 Makefile 增加 `make perf`（或并入 `make audit`）入口，保证「任何人干净 checkout 可复现」。
3. **命名去冲突**：分支 `docs/PERF-BASELINE.md` 建议改名 `docs/perf-tcg-proto.md`（或移入 `opt/tcg_proto/PERF-PROTO.md`），标题写明「原型加速比，非主线基线」。
4. 在 `docs/PLAN-NEXT.md` R6/§4.5 与 audit 性能指标处引用 `docs/perf-baseline.md` 作为唯一基线来源，消除「PLAN.md ~10–50M」旧口径。

---

## 7. 风险登记

| # | 风险 | 等级 | 缓解 |
|---|---|---|---|
| R1 | 整体 merge 引入 3 处文档冲突，且冲突源是与主线重复的 `e589b05` | 中 | 改为 cherry-pick `79c21b1` 新增文件，弃 `e589b05` |
| R2 | 原型 9.5x/1200M 级数字被误读为 M2 验收达标 | 中高 | 文档强制标注限制；验收一律以 core 接入后实测为准 |
| R3 | SMC 失效只有设计没有实现，ART 前置 P0.5 未满足 | 高 | M10 任务卡显式列出 ISA-03 与失效实现，不与「原型已存在」混谈 |
| R4 | 原型对拍是内部自洽（迷你解释器 vs 原型 JIT），未对 `core/arm64.c` | 中高 | 接入时新增 core↔JIT 差分（PLAN-NEXT JIT-02 验收项） |
| R5 | 分支若长期不决策将持续腐烂（已 behind 82） | 中 | 本轮决策 + tag 归档，TD-04 销账 |
| R6 | master 工作区现有未提交改动（diag_r50f/t_r50d）与未跟踪 PLAN-NEXT/research | 低 | 合并步骤第 1 步先确认归属，禁止带入 |
| R7 | 原型代码卫生（1 处 U+FFFD、无 CI、独立 Makefile） | 低 | 入库批内清理 + 后续接线 |

---

## 8. 证据索引

- 分叉/差异：本报告 §2 表格所列命令与输出（2026-12-13 实跑）。
- 冲突检测：`git merge-tree --write-tree master opt/l35-perf` → CONFLICT README.md、docs/HANDOFF.md、docs/MILESTONES.md。
- 重复提交：master `2ee8cde` 与分支 `e589b05` 同信息同作者时间（2026-12-04 11:42:20 +0800）。
- 原型源码：`79c21b1:opt/tcg_proto/{tcg_proto.h,tcg_core.c,tcg_jit.c,difftest.c,bench.c,Makefile}` 逐文件通读；SMC 缺口经全目录 grep（invalidate/phys_range/epoch/mprotect/SIGSEGV 零命中）确认。
- 基线口径：`docs/research/arm64-emulation.md` §0-1、§7-Q1/Q4；`docs/PLAN-NEXT.md` §4.5、§6.5（JIT-01/02/03、ISA-03）、§7-R6；`docs/research/audit.md` §2.2、§4.3、§8.2-6。
