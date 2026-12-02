# JIT-DESIGN.md — arm-emu 低耗翻译层设计（A 线 · opt/l35-perf）

> 目标：给出一个**低翻译消耗、可独立演进、最小侵入接入主线**的翻译层设计。
> 原型实现于 `opt/tcg_proto/`（与主 core 隔离，主线可择优合入）。
> QEMU 机制依据见 TCG-STUDY.md，对应关系在各节标注（§n）。

---

## 1. 设计约束与总原则

| 约束 | 推论 |
|---|---|
| 主线 `core/arm64.c` 逐条精确、语义已验证 | 翻译层**不重定义语义**，只复述解码；分歧即对拍失败 |
| 环境无 root/KVM，宿主 x86_64 | 后端首发 x86_64 用户态自映射代码（mmap PROT_EXEC） |
| 内核引导为主负载，SMC 罕见 | 失效走"写路径区间检查"（§5），不做保护页信号处理 |
| 与解释器双模共存 | 共用 `struct emu64` 状态与 `mem_read/mem_write`，翻译层只是 `step()` 的替代 |

总原则：**翻译层是缓存，不是模拟器**。所有访存、MMIO、异常注入仍走
解释器既有函数——语义一处定义，两处（解释/翻译）消费。

## 2. 热路径识别（hot path）

不做在线 profiling（过度设计）。按引导负载静态画像分层：

- **T0 热类**（首批翻译）：movz/movk、add/sub/ands/cmp（imm+reg+shift）、
  b/b.cond、cbz/cbnz、ldr/str(uimm)、ldp/stp、bl/ret、adrp、msr/mrs(表)、nop。
  覆盖内核引导 >95% 动态计数（r26/r27 diag_hist 的启发）。
- **T1 温类**：madd、csel、sxtw、tbz/tbnz、extr 等——二期补发射器。
- **兜底**：解码器不认识的编码 → 标记 `TB_IMPL`，**落到解释器 `step()`**，
  保持整段语义封闭（详见 §4 双模态）。

热点验证：`tools/diag_hist24/26.c` 已有按 PC/操作码的直方图，翻译收益评估直接复用。

## 3. TB、缓存与索引

- **TB 结构**：`{ guest_pc, tb_flags, n_insn, n_host_bytes, host_ptr,
  next_link[2]（两出口）, epoch }`，host 代码连续存放于
  `mmap(PROT_READ|PROT_WRITE|PROT_EXEC)` 的 code buffer（复刻 QEMU code_gen_buffer，§5/TCG）。
- **查找**：每 emu64 挂一张 **512 项直接映射 jmp_cache**（键 = pc ^ flags，
  冲突/未中走二叉表 `tb_table`，开源地址哈希插入）。O(1) 命中，成本 ~4KB/CPU。
- **TB 变体**：tb_flags = {EL, MMU 开关, DAIF 摘要}。MMU 开关发生（SCTLR 写）时
  **全量 flush**（引导期只发生 1–2 次，成本可忽略）。
- **失效（SMC）**：`mem_write` 成功后查询 `tb_phys_ranges`（已翻译物理页区间表，
  按 MMU walk 叶子页粒度登记）；区间命中 → `tb_invalidate_range(pa,pa+len)`：
  受影响 TB 的 host 首指令改写为"立即退出桩"并 `__builtin___clear_cache`
  （对应 TCG-STUDY §7 的写保护思路，换成显式钩子，无信号处理）。

## 4. 与解释器的双模态切换

执行入口（新增 `tcg_run(emu64*, entry, max_insns)`，与 `emu64_run` 并列）：

```
每时间片：
  tb = tb_find(pc)                 # jmp_cache → 未中则 translate()
  host 跳入 tb->host_ptr
  ─ TB 内：host 原生代码顺序执行，寄存器常驻 callee-saved（§8）
  ─ 出口：
     ① 链接命中（direct link）→ 直接进下一 TB，不出执行循环
     ② 未链接分支/返回 → 回 CPU 循环，查缓存续跑
     ③ 慢路径（MMIO/缺页/非法指令/异常）→ 恢复恢复点，切回解释器 step() 处理
```

- **切回解释器的触发**：TB 内标记的 unsupported op、访存返回 -2/-1
  （数据中止注入/越界）、`step_hook` 到期、中断 pending。
  解释器处理完当条指令后，下一时间片重新从翻译缓存取——**切换粒度 = 一条指令**，
  状态在 `struct emu64` 上天然连续。
- **可关断**：`tcg_enabled` 开关 + 空跑 fuzzer，保证可一键回落纯解释器（验收对拍用）。

## 5. 精确异常的保持

1. **store 即时提交**：发射的 store 直接调 `mem_write`（有 MMIO/缺页分支），
   不做块内暂存——异常点之前所有可见副作用已完成（TCG-STUDY §6 同纪律）。
2. **PC 恢复点**：TB 内每条 guest 指令入口在 host 栈帧维护
   `next_guest_pc` 槽位；慢路径以 `slot` 为唯一真源回写 `e->pc`。
3. **标志**：懒 C/V 缓存（cc_op 单字节 + 操作数槽），条件读点重算；
   切回解释器前物化为 `e->nzcv`（解释器接口不变）。
4. **计数器**：`cycles` 按块尾批量 +`n_insn`；`cntvct/cntpct` 在块尾同步（保 r12 语义）。

## 6. 懒标志位落地（AArch64 → x86_64）

AArch64 的 N/Z 与 x86 SF/ZF 在 `ADDS/SUBS/SUBS(比较)/ANDS` 语义一致，
发射时免费获得；C/V 无法直接映射：

- 加/减：记 `cc_op = ADD/SUB`、存两操作数；读点用 `setcc+sbb` 或
  `add 0,reg` 惯用法重算进位/溢出；
- `ands`：C=0、V=0（AArch64 语义），直接物化，无需懒缓存；
- 物化点：b.cond、csel、mrs(NZCV)、切回解释器。

热点循环（`cmp+branch`）中每对指令的标志处理从"每指令 4–6 条 host 指令"
降为"分支点 2 条"。

## 7. 块链接与执行骨架

- 两出口模型：fallthrough 出口 + 分支 taken 出口，各挂 `link` 槽。
  出口桩初始为"返回 dispatch"，链接时回写为 `jmp <next TB host>` + clear_cache；
  TB 失效时恢复桩（epoch 比对，TCG-STUDY §5 同法）。
- 寄存器驻留：x0–x4 → rbx/r12–r15（callee-saved）；x5–x30 与栈槽 LRU 二选一，
  原型阶段全走栈槽（先正确后快，实测已显著超解释器，见 PERF-BASELINE）。
- prologue/epilogue 共享：所有 TB 沿用同一调用约定，链接后零往返（TCG-STUDY §8）。

## 8. 可选后端

| 后端 | 状态 | 说明 |
|---|---|---|
| x86_64 直达发射 | 原型已实现 | 解码即发射，无 IR/寄存器分配器 |
| AArch64 host | 预留 | 发射函数按 `#ifdef __aarch64__` 分派；IR-free 设计下后端即函数集，接口已隔离在 `emit_*` 层 |
| 解释器回退 | 已实现 | 兜底语义完整性 |

不引入 LLVM/汇编宏库：引入依赖与构建复杂度违背"低耗"目标。

## 9. 语言选型论证：C vs Rust

| 维度 | C（本案选择） | Rust |
|---|---|---|
| **编码发射** | 手写字节流发射（emit_u32/jcc 偏移）极简直接；QEMU 累积 20 年 C 发射器可参考 | 发射同样可行，但 `unsafe` 代码块占满热点路径，安全红利在发射层近乎为零 |
| **内存安全** | 风险点集中在 code buffer 越界与 TB 表——原型用容量断言 + 单测覆盖；范围可控 | 大幅缓解，但需与 C 状态结构（emu64）大量 FFI 边界 |
| **与现有 C ABI/工具链** | 零成本：直接 `#include "arm64_internal.h"`，复用 `mem_read/step/take_exception`；纯 Makefile | `cbindgen` 生成头 + `--release` 工具链；容器内需引入 cargo 工具链与构建集成 |
| **FFI/cgo 成本** | 无（同进程同语言） | TB 执行路径每时间片跨 FFI 1–2 次；`repr(C)` 结构对齐需维护；Go 上层未来经 cgo 调 C 已是既定路径，Rust 中间层再加一层桥 |
| **演进/维护** | 与主 core 同语言，diff 可读，主线合入阻力最小 | 长期安全性更好，但对本"数百行原型→主线渐进合入"路径，重写成本 > 收益 |

**结论：C**。理由按权重：(1) 与 `core/` 同语言直接共享 `emu64`/`step()`/`mem_*`，
差分对拍与双模切换天然无缝；(2) 发射层本就是 unsafe 语义，Rust 安全模型无红利；
(3) 主线合入路径最短（同 Makefile、同 ABI、无新工具链）。
若未来翻译层规模超过 ~5k 行并长期独立演进，可重估 Rust（仅对 TB 表/缓存管理等
纯数据结构部分）。

## 10. 主线接入点设计（`core/arm64.c` 执行循环）

最小侵入方案——**新增两个文件 + 一处指针**：

1. 新增 `core/tcg.c/.h`：翻译层全部实现（TB 缓存、发射器、tcg_run）。
   只依赖 `arm64_internal.h`，不修改 `step()`。
2. `struct emu64` 追加（在 `arm64_internal.h`，~10 行）：
   `void *tcg;                 /* tcg_ctx，NULL=未启用 */`
   `int    tcg_enabled;`
3. 接入点只有一处——`emu64_run` 的循环体（arm64.c:1564）改为双模分发：

```c
for (uint64_t i = 0; i < max_insns; ) {
    if (e->halted) return 0;
    if (e->tcg_enabled && e->tcg) {
        int r = tcg_exec(e, &i);          /* 内部推进 i 与 e->pc，
                                             慢路径内可回调 step() */
    } else {
        if (step(e) != 0) { /* ...原有 abort_injected 逻辑不动... */ }
        i++; e->cycles++;
    }
    /* cntvct 同步、step_hook、中断采样：原样保留（块尾由 tcg_exec 批量触发） */
}
```

4. `mem_write` 尾部加一行失效钩子：`tcg_notify_write(e, addr, bytes);`（NULL 即返回）。
5. 对外 ABI 不变：`emu64_run` 签名/返回值不动；新增
   `void emu64_enable_tcg(emu64 *e, int enable);`
   上层（Go 设备模型）零改动即可受益。

迁移风险控制：tcg_exec 慢路径复用 `step()`，故**任何未翻译指令的行为
与主线逐位一致**；差分对拍（tests/tcg_difftest.c）进 CI。

---

## 11. 原型范围（opt/tcg_proto/）

- `tcg_proto.c/.h`：自包含（复制精简的 emu64 状态），不触碰主 core；
  指令子集见 §2 T0；含 TB 缓存、jmp_cache、直接块链接、懒 C/V、SMC 区间失效。
- `main_bench.c`：加载 `tools/programs/*.bin` 风格的热点程序（fib/memcpy/循环混合），
  解释器 vs 翻译层跑同指令数，输出 inst/s 与加速比。
- `difftest.c`：逐指令差分——同一输入，解释器与翻译层各跑全程，
  每条指令后比对 X0–X30/PC/NZCV，全绿退出。
- `Makefile`：独立构建，不进主 Makefile。

验收对应：difftest 全绿 + 基准数据可复现（PERF-BASELINE.md）。
