# PERF-BASELINE.md — 解释器 vs 翻译层 加速比基线（A 线 · opt/l35-perf）

> 环境：x86_64 Linux 容器（无 KVM/root），`cc -O2`， CLOCK_MONOTONIC 墙钟计时。
> 方法：同一 guest 程序分别以解释器（`mini_run`）与翻译层（`tcg_run`，直链全速）执行，
> 动态指令数取自解释器精确计数（两者语义经差分对拍一致，见 `opt/tcg_proto/difftest.c`），
> inst/s = 动态指令数 / 墙钟时间。预热一次后再计时（首译成本单列）。

## 结果（单次典型运行，三次程序）

| 程序 | 动态指令数 | 解释器 (M inst/s) | 翻译层 (M inst/s) | 加速比 | TB 数 / 直链补丁 |
|---|---|---|---|---|---|
| bench_sum（循环求和，热点循环） | 5012 | 127.0 | 1207.7 | **9.51x** | 3 / 3 |
| dt_fib（递归 fib，bl/ret+访存） | 1682 | 130.3 | 295.7 | **2.27x** | 6 / 4 |
| dt_mem（ldr/str 搬运+校验） | 4687 | 181.8 | 794.4 | **4.37x** | 6 / 7 |

## 差分对拍（验收项）

```
$ ./difftest dt_sum.bin dt_fib.bin dt_mem.bin
dt_sum.bin: 逐条对拍 508 条指令 全绿 (翻译 11 次, 直链 0 处)
dt_sum.bin: 终态对拍 全绿 (直链模式下 TB=4)
dt_fib.bin: 逐条对拍 1682 条指令 全绿 (翻译 23 次, 直链 0 处)
dt_fib.bin: 终态对拍 全绿 (直链模式下 TB=6)
dt_mem.bin: 逐条对拍 4687 条指令 全绿 (翻译 28 次, 直链 0 处)
dt_mem.bin: 终态对拍 全绿 (直链模式下 TB=6)
DIFFTEST ALL GREEN
```

逐条对拍在**禁直链 + 单指令 TB** 模式下逐步比对 X0–X30/PC/NZCV；
终态对拍在**直链全速**模式下比对全部寄存器与整块内存（memcmp）。

## 结果解读

1. **循环型热点（bench_sum 9.5x）**：TB 内指令全部直达 host 机器码，
   解码/分发/每次访存页表遍历等解释器固定开销被完全摊销，收益最大。
2. **递归+访存型（dt_fib 2.3x）**：每条 ldr/str 都调用 C helper（含访存失效检查），
   b.cond 走 `tcg_cond` helper 重算懒 V——helper 调用边界吃掉相当部分收益。
   主线接入时可将热访存内联为 host 寻址+TLB 快表（QEMU softmmu 路线），预期显著提升。
3. **访存密集（dt_mem 4.4x）**：介于两者之间。

## 与主模拟器的关系（仅供主线评估）

- 原型为**独立最小闭环**（`opt/tcg_proto/`，自包含平坦内存模型），未接入 `core/arm64.c`；
  接入点设计见 `docs/JIT-DESIGN.md` §10。
- 原型数字代表"纯翻译层收益"的下限估计：主 core 的解释器每指令还有 MMU walk、
  MMIO 扫描、step_hook 等更重的固定开销，翻译层同样可消除，收益比例应当不低于此处。
- 加速比对指令子集（T0）与程序形态敏感，作为量级参考，非普适承诺。

## 复现

```
cd opt/tcg_proto && make test && make
./difftest dt_sum.bin dt_fib.bin dt_mem.bin   # 差分对拍全绿
./bench bench_sum.bin                          # 加速比
./bench dt_fib.bin
./bench dt_mem.bin
```

> 注：容器内时间片抖动较大，inst/s 单次波动约 ±20%；加速比量级（循环型 ~10x、
> 访存型 ~4x、递归 ~2x）在多次运行中稳定。
