# TCG-STUDY.md — QEMU TCG 翻译架构拆解（A 线 · opt/l35-perf）

> 目的：吃透 QEMU TCG（Tiny Code Generator）的翻译架构，为 arm-emu 的低耗翻译层
> （见 JIT-DESIGN.md）提供机制依据。每项按 **机制 / 代价 / 对本项目的可借鉴点** 三段展开。
>
> 本文基于 QEMU 8.x `tcg/`、`accel/tcg/` 与 `target/arm/tcg/` 的公开源码结构整理。

---

## 0. 总体流水线

```
Guest 指令流
  → 前端解码（decodetree 生成的匹配表 / switch-dispatch）
  → TCG IR（平台无关的宏操作，tgt_ops）
  → TCG 优化 pass（常量折叠、死代码消除、寄存器分配）
  → host 后端代码发射（x86_64/ppc64/arm64 ...）
  → TB（Translation Block）入缓存 code_gen_buffer
  → 执行（直接块链链接 / 回到 CPU 循环）
```

核心思想：**把"每条 guest 指令的解码+分发开销"一次性摊销为"每 TB 一次的发射开销"**，
执行时只跑 host 原生代码。这是解释器 → JIT 的本质收益来源。

---

## 1. 前端解码：decodetree

**机制**：QEMU 用 Python（`scripts/decodetree.py`）从 `.decode` 规则文件生成 C 匹配函数：
按位域分组（掩码/模式对）生成二叉判定树，叶子构造并输出 TCG IR。
A64 每条指令一次 `translate()` 调用，内含 `DisasContext`（PC、TB flags、单步标记等）。

**代价**：解码只发生一次/每（TB, 状态）；生成的树比手写 switch 分支预测更友好，
但生成的代码体积大，冷路径有函数调用链开销。

**可借鉴点**：arm-emu 的 `step()` 是 1584 行的单体 switch，已等价于"手写 decodetree"。
翻译层不需要生成判定树——**复用 `step()` 内已有的解码分支**，把"执行"换成"发射"即可。
规则文件化的收益（可维护性）对本项目是二阶问题，不采纳。

## 2. TCG IR 与宏操作

**机制**：前端把每条 guest 指令翻译成一串 TCG IR（`tcg_op`）：`mov_i64`、`add_i64`、
`brcond_i64`、`qemu_ld/st` 等约 30 类操作，寄存器是虚拟的（TEMP/LOCAL TEMP），
`tcg_gen_*` API 负责构造。IR 与 guest/host 均解耦。

**代价**：两层间接（IR → host）带来发射期与优化期的 CPU 开销；每个 TB 平均放大
3–5 倍指令数。对启动即跑数亿指令的内核引导，这层**首次翻译成本不可忽略**
（QEMU 用 TB 缓存 + 图快照启动摊销）。

**可借鉴点**：完整 IR 对我们是**过度设计**。A 线采用"一步直达 host"：
解码即发射 x86_64 机器码（宏操作内联进发射函数），省掉 IR 构造、优化 pass、
寄存器分配器三块代码与时间。牺牲的是可移植后端——由"可选后端"条目（JIT-DESIGN §7）兜底。

## 3. 基本块划分与 TB

**机制**：TB 以"控制流终点"为界：遇到分支/条件分支/间接跳/返回、或到达
`max_insns`（默认 512，可配 `max-events`/TB 大小）即封块。TB 还按
**TB flags**（如 EL、FPCR 使能、字节序）分变体——同一 PC 不同 flags 是不同 TB。

**代价**：块越小，出块（exit）越频繁，回到 CPU 循环的分发开销越多；
块越大，翻译失效（自修改代码/页换出）越贵。

**可借鉴点**：内核热点（`memset/memcpy/循环计数`）TB 平均 5–20 条指令。
取"分支封块 + 上限 64 条"折中；TB 变体只需按 EL 与 MMU 开关分——arm-emu 的
step() 内联处理了全部系统寄存器语义，flags 集合极小。

## 4. 懒标志位（lazy flags / deferred flags）

**机制**：x86 目标里 QEMU 用 cc_op（最近算术操作类型）+ cc_src/cc_dst/cc_x，
把 NZCV 的重算推迟到真正被读（条件分支/adc）那一刻；ARM 目标则因 NZCV
可直接由结果位构造，多数 ALU 指令**即时**写 N/Z，C/V 单独记录。
总之：**标志不是每条指令都物化为一个通用值，而是"计算出来但存成最廉价形状"**。

**代价**：不懒 → 每 ALU 指令多 2–4 条 host 指令；懒 → 条件读点要多一次
"按 cc_op 重算"的分发。QEMU 实测可省 5–15% 总指令数。

**可借鉴点**：arm-emu `set_flags()` 每次算术都完整物化 nzcv（4 位打包）。
翻译层改进为：**N/Z 直接由 host 算术的 sign/zero flag 推导（x86 SF/ZF 与 AArch64
语义在 ADDS/SUBS/SUBS-比较上完全一致），C/V 用懒缓存**（一次进位记录 +
读点重算）。这在热点循环（cmp+branch）里把每对指令的标志开销压到近零。

## 5. TB 缓存与块链接（direct/indirect jump）

**机制**：
- **代码缓存** `code_gen_buffer`：一块大的可执行 mmap，TB 顺序追加；满了按 LRU/全清。
- **查找**：`tb_jmp_cache`（每 CPU 一张小哈希，键 = PC⊕flags，O(1) 命中）
  + 完整 `lru_map` 兜底。
- **直接块链接**：TB A 末尾跳 TB B 时，把 A 尾部的"退出桩"**回写**为
  `jmp B->host_ptr`（运行时改写自己的代码段，配 `tb_target_set_jmp_reset_offset`
  回退桩以便失效恢复）。链接后控制流不再回 CPU 主循环。
- **间接跳**（寄存器跳转/返回）：QEMU 8.x 加入 indirect branch predictor：
  在块尾内联一张小 direct-map（PC→目标 TB），命中即链，未中才出块查询。

**代价**：块链接是 QEMU 大吞吐的**第一大来源**（省掉每 TB 一次
`prologue→loop→lookup` 的往返）；回写代码段需要 `__builtin___clear_cache`
与失效同步，是正确性热点。

**可借鉴点**：直接链接的机制（退出桩 + 回写）可在数百行内复刻，
是原型加速比的**主要贡献者**（见 PERF-BASELINE.md：链接开/关对比）。
间接跳预测器二期再加。

## 6. 异常精确性（precise exceptions）

**机制**：QEMU 保证异常点之前所有可见副作用已完成、之后一概未发生。
手段：访存类指令默认在 IR 序里即时生效（`qemu_ld/st` 有未提交语义时用
slow-path 回退）；**长指令（向量、多字节）用 `DISAS_*` 结束语义把 PC 回拨**；
能写内存的每条指令标记 `CF_LAST_IO`/synchronize-from-tb，出异常时
CPU 状态回放精确 PC（`cpu_loop_exit_restore`）。

**代价**：精确性限制了激进乱序发射；QEMU 的折中是"块内仍顺序提交，
只在块边界做批量提交"（寄存器直接写 host 机寄存器，内存即时写）。

**可借鉴点**：arm-emu 解释器本身就是逐条精确的（`step()` 内 mem_read 即时生效、
异常经 `take_exception` 注入）。翻译层保持同样纪律：**store 即时提交、
每条指令记 precise-PC 恢复点、只在块尾批量写回 guest PC**。取指/访存失败
路径退化为"读恢复点→回到解释器"，两端语义天然一致——这也是差分对拍能全绿的结构性保证。

## 7. 自修改代码（SMC）检测

**机制**：三层防线：
1. **写保护页**（默认）：客户机代码页标 `PAGE_WRITE_ORG`，写时 `SIGSEGV`
   → `page_unprotect` → 扫描受影响 TB → **invalidate**（把 TB 首指令改成立即退出桩）→ 重写；
2. `CF_NOT_IN_TB`/`CF_S1NO`（uniprocessor TCG 配置下用 tb invalidate 检查点）；
3. `tb_invalidate_phys_range` 精确到字节区间，只杀重叠 TB。

**代价**：内核引导的 `__create_page_tables` 会改写自己附近的代码，SMC 检测
误杀/漏杀都是正确性问题；保护页方案把成本压到"真正发生写"的时刻。

**可借鉴点**：arm-emu 平坦内存无保护页可用。方案：**写路径插入失效检查**——
`mem_write` 成功后，若地址落在"已翻译 TB 覆盖的物理区间"，则按区间失效
（原型用简单区间表；主线可复用 MMU walk 的叶子页为粒度）。内核引导期 SMC 极少
（仅头部解压/补丁），每次失效成本可接受。

## 8. 上下文切换开销（CPU 循环回边）

**机制**：每次出块（异常、中断、未链接分支、TLB 填充 slow path）都要：
host 被调用者保存寄存器恢复 → guest 状态归位 → `tb_find` 查缓存 → 进新 TB prologue
（`tcg_qemu_tb_exec` 再次装载 host ABI 约定寄存器）。QEMU 用
"entry prologue 极小化 + env 指针常驻被调用者保存寄存器"把单次往返压到 ~10–20 条 host 指令。

**代价**：无链接的 1-instruction TB 场景里，往返开销可超过执行本身——
这就是块链接如此重要的反面注脚。

**可借鉴点**：guest 寄存器文件**常驻 host 被调用者保存寄存器**（x86_64 的
rbx/r12–r15 恰好 4+1 个，够 X0–X4 热寄存器；其余留栈上）；
TB 之间共享同一 prologue 约定，链接后往返成本为零。

## 9. 其它值得记录的工程点

| 主题 | QEMU 做法 | 借鉴 |
|---|---|---|
| 取指快路径 | TLB 命中→直接 guest_ptr 读指令流，跳过 MMU walk | 原型对"上次翻译页"缓存 PTE 结果，取指 walk O(1) |
| `tb_jmp_cache` | 每 CPU 64 项直接映射 | 原型同款（成本几十字节） |
| 优化 pass | 常量传播/DCE 在 IR 层做 | 直达后端时由发射器就地做窥孔（如 imm0 特判） |
| `-d in_asm/exec` | 翻译/执行 trace | 原型内置 `TCG_TRACE`，差分对拍靠它 |
| mips/ppc 多后端 | IR 层隔离 host 差异 | 可选后端接口（JIT-DESIGN §7） |

---

## 10. 小结：TCG 给本项目的三条主轴

1. **摊销**：解码一次、执行多次——翻译+缓存消灭 step() 的每指令分发。
2. **链接**：块间直接跳转，消灭 CPU 循环回边——这是吞吐的第一来源。
3. **精确性纪律**：store 即时、PC 恢复点、块尾提交——保证与解释器差分一致。

机制细节的落地设计见 `docs/JIT-DESIGN.md`，量化收益见 `docs/PERF-BASELINE.md`。
