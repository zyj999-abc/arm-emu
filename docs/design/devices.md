# M9 设备模型改造设计（devices）

> 版本：v1.4（2026-12-21，波35：fb 扫描区端到端验收 PASS + SF 图形栈解耦/取证）。范围：SP804 迁址、DRAM 扩容、virtio-mmio transport（net+blk）、DTB fstab 注入、DIY framebuffer + dummy HWC/Gralloc/SwiftShader 集成点。
> 实现状态见 §0.1（实测地址映射）与各节「实现状态」标注；未实现项一律写「占位未实现」。
> 定位：v1 仅设计；**v1.1 起 D0（DEV-01/03/05）已实施并实测收口**；**v1.2 起 virtio-net transport + 宿主后端（D1 网络环）已实施并实测收口**，接口草案中为签名级、已落地的标注实现状态。
> 标注：**【事实】**＝本地代码/调研一手；**【推断】**＝本设计分析；**【未核验】**＝需在实现期实测核对。
> 来源：`docs/PLAN-NEXT.md` §4.4/§5/§6.3；`docs/research/android-boot.md` §4/§5.1-5.3/§7-B；`docs/research/graphics-perf.md` §1-§3/§4/§6；`docs/research/android-containers.md` §3.4；`core/machine.{h,c}`、`core/boot.c`、`core/arm64.h`、`core/arm64_internal.h`、`tools/mkdtb.py`、`cli/main.go`。

---

## 0. 现状基线（改动前）【事实】

| 项 | 值 | 出处 |
|---|---|---|
| PL011 UART0 | `0x0900_0000` + 0x1000，IRQ SPI1=33 | machine.c:362、machine.h:28 |
| SP804 t0/t1 | `0x0A00_0000` / `+0x100`，t0 IRQ SPI4=36、t1 IRQ=37 | machine.c:368-371、mkdtb.py:112-118 |
| GICv2 | GICD `0x0800_0000`、GICC `0x0801_0000` | machine.c:373-376 |
| DRAM | `0x4000_0000` 起，默认 **64MB** | arm64.h:87-90、Makefile BOOT_MEM_MB=64、mkdtb.py:171 |
| MMIO 注册表 | `ARMEMU_MAX_MMIO = 8`，顺序线性匹配，先命中先返回 | arm64_internal.h:11、arm64.c:2415 |
| 后备内存 | CLI 默认 `1GiB + 64MB`（= `PHYS_BASE` + 1GiB + Image/DTB 余量） | cli/main.go bootCmd |
| 中断注入 | GIC pending 电平保持 + `emu64_raise_irq` 上升沿 | machine.c:167-190 |

**硬冲突**：SP804@`0x0A00_0000` 与 QEMU virt `VIRT_MMIO` 首槽完全重叠（每槽 0x200，IRQ SPI16 起），上 virtio 前必须迁走（android-boot §5.2 R4）。

### 0.1 波9 D0 实现后实测地址映射（2026-12-16，事实）

| 区域 | 基址 | 尺寸 | IRQ / 说明 | 实现状态 |
|---|---|---|---|---|
| GICD | `0x0800_0000` | `0x1000` | — | ✅ 已实现（未回退） |
| GICC | `0x0801_0000` | `0x1000` | — | ✅ 已实现（未回退） |
| PL011 UART0 | `0x0900_0000` | `0x1000` | SPI1 → 全局 33 | ✅ 已实现（未回退） |
| VIRT_MMIO slot0 | `0x0A00_0000` | `0x200` | SPI16 → 全局 48 | ✅ **virtio-net transport + 宿主 NIC 后端已实现（波10 §2.6）** |
| VIRT_MMIO slot1 | `0x0A00_0200` | `0x200` | SPI17 → 全局 49 | ✅ **virtio-blk transport + 宿主 raw image 后端已实现（波17 §2.7）** |
| VIRT_MMIO slot2 | `0x0A00_0400` | `0x200` | SPI18 → 全局 50 | ⚠️ 仅 DTB 声明占位，未注册 MMIO（console 仍未实现） |
| SP804 t0/t1 | `0x0A00_4000` / `+0x100` | `0x100`×2 | SPI4/SPI5 → 全局 36/37 | ✅ 已实现（DEV-01 迁址完成） |
| framebuffer 寄存器窗 | `0x0A00_5000` | `0x40` | 无 IRQ 接线（预留 SPI20=52） | ✅ 骨架已实现（只读字段+PANESTART+VSYNC W1C） |
| framebuffer 扫描区 | `0x5F00_0000` | `0x708000`（双缓冲） | DRAM 内 guest 物理内存，`no-map` reserved-memory 排除出 System RAM | ✅ simpledrm 已注册 `/dev/fb0`（见下） |
| CMA reserved-memory | `0x6000_0000` | `0x1000_0000` | shared-dma-pool/reusable | ✅ DTB 声明，真实内核已建池（见下） |
| dma-buf heap | `0x7000_0000` | `0x1000_0000` | shared-dma-pool/reusable | ✅ DTB 声明，真实内核已建池（见下） |
| DRAM | `0x4000_0000` | `0x4000_0000`（1GiB） | 后备 `0x8400_0000` | ✅ 守卫/memguard/DTB/CLI 契约一致；后备 mmap(NORESERVE) 惰性分配 |

实证（本轮）：`armemu_machine_map_ok()` 六段 MMIO 两两不重叠（`tests/test_core.c::test_sp804_fb_m9`）；`tools/fdt_check.py` 正向 20 节点 + 反向 3 例全 PASS。真实 `build/Image` 引导串口：`Reserved memory: created CMA memory pool at 0x0000000060000000, size 256 MiB`、`... 0x70000000 ...`、`NUMA: Faking a node at [mem 0x0000000040000000-0x000000007fffffff]`、`Memory: 97312K/1048576K available`、`simple-framebuffer 5f000000.simple-framebuffer: fb0: simplefb registered!`（1280x720x32）（日志 `build/w9-boot-off.log`）。后备惰性证据：2112MiB `emu64_new` 后 RSS 不变，触碰 32MiB 后 RSS≈43MB（`build/_w9_lazy_rss.log`）。扫描区由原设计 `0x6F00_0000` 下移 `0x5F00_0000`：原值落入 CMA `0x6000_0000..0x6FFF_FFFF`，early_init 报 `OVERLAP DETECTED`；且须 `no-map` 排除出 `/memory`，否则 simplefb `request_mem_region` 撞 System RAM（`-ENOMEM cannot reserve video memory`）。

---

## 1. 地址映射总图

### 1.1 目标布局【推断，数值为本设计指定】

```
0x0800_0000  GICD        (0x1000)                    [保留]
0x0801_0000  GICC        (0x1000)                    [保留]
0x0900_0000  PL011 UART0 (0x1000)  IRQ 33             [保留]
0x0A00_0000  VIRT_MMIO slot0  virtio-net    (0x200)  IRQ 48 (SPI 32)
0x0A00_0200  VIRT_MMIO slot1  virtio-blk    (0x200)  IRQ 49 (SPI 33)
0x0A00_0400  VIRT_MMIO slot2  virtio-console(0x200)  IRQ 50 (SPI 34)
0x0A00_0600  VIRT_MMIO slot3  (预留, dma-buf/vsock)(0x200) IRQ 51 (SPI 35)
                                                              … 最多 32 槽至 0x0A00_3FFF
0x0A00_4000  SP804 t0     (0x100)       IRQ 36         [自 0x0A00_0000 迁入]
0x0A00_4100  SP804 t1     (0x100)       IRQ 37         [自 0x0A00_0100 迁入]
0x0A00_5000  framebuffer 寄存器窗 (0x20)          [新增，见 §4]
0x0C00_0000  platform-bus (simple-bus, DEV-06)       [预留，P2]
0x1000_0000  PCIe MMIO   (DEV-06 预留)              [预留]
0x4000_0000  DRAM 1GiB   (framebuffer 扫描区在 DRAM 内，见 §4)
```

**为何选 `0x0A00_4000`**：virtio-mmio 规范允许 32 个 transport 槽（QEMU virt `a15irqmap[VIRT_MMIO]` 从 SPI16 连续分配），32 槽占满至 `0x0A00_3FFF`；把 SP804 放到 `0x0A00_4000` 可保证即使 32 槽全用也不冲突，且与 QEMU virt 无 SP804 的惯例不冲突（QEMU 用 arch timer）。同步改动：`machine.c:354` 默认 `timer_base=0x0A004000`、`mkdtb.py:112-118` timer 节点 reg（IRQ 仍 36/37）、`tests/boot_test.S` 不使用 SP804（仅 UART），引用旧地址 `0x0A000000` 的 `tools/diag_*` 探针需 grep 更新。

**virtio IRQ = SPI16+n**：与 QEMU virt 一致，n=槽号。net=槽0→SPI16→IRQ 32+16=**48**；blk=槽1→**49**；console=槽2→**50**。（GIC 全局 IRQ 号 = 16 + SPI 号，本项目的 `ARMEMU_IRQ_*` 常量即全局号。）

### 1.2 DRAM 扩容

> **实现状态（波9）**：✅ 已按 1GiB 落地。`ARMEMU_DRAM_MB` 默认 1024、`Makefile BOOT_MEM_MB ?= 1024`、`mkdtb.py --mem-mb` 默认 1024、CLI/boot_run 后备 `PHYS_BASE + 1GiB + 64MiB = 0x8400_0000`；`boot.c` RAM 守卫改用多节点最大顶 `armemu_dtb_ram_top()`。

- 目标 **1GiB**：`ARMEMU_DRAM_MB` 默认 64→**1024**，`Makefile BOOT_MEM_MB ?= 1024`，`mkdtb.py --mem-mb 1024`，CLI `--mem` 默认 `1GiB + 64MiB`（后备留 Image/DTB/initrd 余量，`boot.c` RAM 守卫要求 `ram_base+ram_size <= memsz`，即 `0x4000_0000+1GiB = 0x8000_0000 <= memsz`，故后备至少 `0x8000_0000 + 64MiB`）。
- 三者同步点（PLAN-NEXT L4A-01）：`arm64.h:87-90`、`Makefile:14/24`、`mkdtb.py:171`、`cli/main.go` 默认 memsize。
- 宿主预算：7.6GiB 宿主下 1GiB guest RAM + framebuffer 双缓冲（§4.3 约 16MiB）+ JIT/TB 缓存，RSS 目标 ≤ 2.5GiB【推断，graphics-perf §7】。

### 1.3 framebuffer 内存区

不单独占 MMIO 地址空间：扫描区是 **DRAM 内一段 guest 物理内存**，由 DT 属性告知 guest 基址（§4.3）。

- 扫描区基址 ~~`0x6F00_0000`~~ **实现改为 `0x5F00_0000`**（见 §4.2 实测修正：原值与 CMA 重叠）。dma-buf heap 占 `0x7000_0000..0x7FFF_FFFF`（256MiB），CMA 占 `0x6000_0000..0x6FFF_FFFF`（256MiB）。扫描区放 CMA 之下：`0x5F00_0000` 起，双缓冲各 `0x384000`，共 `0x708000`，终 `0x5F70_8000`。
- MMIO 仅暴露寄存器窗口 **`0x0A00_5000`**（SP804 t0@`0x0A00_4000`、t1@`0x0A00_4100`，fb 在 +0x1000，无重叠）。

---

## 2. virtio-mmio transport 设计

> **实现状态**：slot0=✅ net（波10）；slot1=✅ blk（波17）；slot2=⚠️ console 仍仅 DTB 声明占位，未注册 MMIO（guest 报 `Wrong magic value`）。DTB 节点均为 `compatible=virtio,mmio`、reg `0x200`、hwirq=SPI16+n、`dma-coherent`。

### 2.1 设备发现（DT 节点）

Linux `virtio_mmio` 驱动按 `compatible = "virtio,mmio"` 匹配任意节点，读 `reg`/`interrupts`。建议每个槽一个节点【事实：virtio 规范 §4.2.1 / Linux drivers/virtio/virtio_mmio.c】：

```dts
virtio_net: virtio@0a000000 {
    compatible = "virtio,mmio";
    reg = <0x0a000000 0x200>;
    interrupts = <0 32 4>;      /* GIC_SPI=0, SPI=32, level-high=4 */
    dma-coherent;
};
```

`dma-coherent` 告知内核跳过 cache 维护指令（M9 阶段不做真实 cache 一致性，android-boot §7-B 也建议加）。**不要**用 DT 描述 binder/ashmem（android-boot §5.3）。

### 2.2 寄存器级语义（transport 实现要点）

virtio-mmio **modern 模式（version 2）** 寄存器布局（MagicValue=0x74726976、DeviceID、VendorID）：

| 偏移 | 寄存器 | 处理 |
|---|---|---|
| 0x000 | MagicValue / DeviceID / VendorID / DeviceFeatures（bit0-31 分两次读） | net: DeviceID=1, VendorID=0x554D4551（QEMU）；DeviceFeatures[0]=`VIRTIO_NET_F_MAC(bit5)|VIRTIO_NET_F_STATUS(bit16)`、[1]=`VIRTIO_F_VERSION_1(bit32)` |
| 0x014 | DeviceFeaturesSel | 选择 feature 高位 |
| 0x020 | DriverFeatures（+Sel） | 写 guest 认可位；`status` 置 FEATURES_OK 前必须等于 device 支持子集 |
| 0x030 | QueueSel | 选队列（net: 0=RX,1=TX；console 多队列） |
| 0x038/0x040 | QueueNumMax/QueueNum | 写 QueueNum=256（必须 ≤ Max 且 2 的幂） |
| 0x050 | QueueReady | 写 1 使能；复位写 0 |
| 0x060/0x064 | QueueDescLow/High 等 6 个地址寄存器（desc/avail/used） | guest 填 GPA，设备端读 `e->mem+gpa`；**偏移以 `include/uapi/linux/virtio_mmio.h` 为准：Desc=0x080/0x084、Avail=0x090/0x094、Used=0x0A0/0x0A4**（波10 实测纠偏：旧稿误作 Avail 0x088、Used 0x090，致真核 TX 完全不生效） |
| 0x070 | QueueNotify | guest 写队列号触发 kick |
| 0x080/0x084 | InterruptStatus/ACK | 读 ISR 清中断；ACK 写位 |
| 0x0F0 | Status | ACKNOWLEDGE(1)→DRIVER(2)→FEATURES_OK(8)→DRIVER_OK(4)→复位 |

> 注：表内 0x060/0x064/0x070/0x080/0x084/0x0F0 六行为旧稿寄存器名与偏移未同步的残留（把 Queue* 行当作 0x060 段）；**实际以 `core/virtio.h` 常量与上文 Desc/Avail/Used 纠正值为准**：QueueSel=0x030、NumMax=0x034、Num=0x038、Ready=0x044、Notify=0x050、ISR=0x060、ACK=0x064、Status=0x070、ConfigGeneration=0x0FC、Config=0x100。

**与现有机制集成**：新增 `core/virtio.c`，通过 `emu64_add_mmio(e, 0x0a000000, 0x0a000200, ...)` 注册每槽；在 `machine_step`（machine.c:325）里轮询 kick 并推进队列（或 step hook 链式调用）。队列处理为**同步推进**：kick 时把 TX avail ring 的描述符链解析成包，交给 net 后端；RX 方向由后端线程有包时写 used ring + `gic_set_pending(&m->gic, 48)`。

**Feature 位最小集**【事实：`include/uapi/linux/virtio_net.h` + 波10 真核反汇编校正】：`VIRTIO_NET_F_MAC`=**bit5**（旧稿误写 bit0；bit0 是 CSUM，误发会导致校验和语义错误）、`VIRTIO_NET_F_STATUS`=bit16、另加 `VIRTIO_F_VERSION_1`=bit32（Linux `virtio_features_ok()` 强制要求）。不 advertise CSUM/GSO/MRG_RXBUF/CTRL_VQ/INDIRECT。DeviceFeatures[0]=0x10020。

### 2.3 virtio-net 用户态后端选型对比

| 方案 | 原理 | 优点 | 代价 | 结论 |
|---|---|---|---|---|
| A. 自研 SLIRP 类 | 自写 UDP/TCP 状态机，ARP/IP/ICMP/UDP 翻译 | 无外部依赖、可控 | 工作量大（TCP 状态机） | **M9 不做** |
| B. 宿主 raw socket / AF_PACKET | guest 以太网帧直接上宿主链路层 | 性能最好、支持广播 | 需 root/CAP_NET_RAW，本环境无 root | 排除 |
| C. **TUN/TAP** | 宿主 `/dev/net/tun` 建 tap，帧读写 | 标准、无 root（若 tun 设备可开） | 容器常无 `/dev/net/tun` | **次选** |
| D. **UDP 隧道（推荐）** | guest 帧→宿主 UDP socket，双向；宿主做「虚拟 NIC + NAT」 | 纯用户态、无需特权、易端口映射 | 需在宿主做 ARP 代理 + IP 转发逻辑（约 400-600 行 C） | **M9 首选** |

**推荐 D**，理由：① 本环境无 root（PLAN-NEXT §1），raw/tap 不可用；② adb over TCP 需要的正是「宿主端口→guest 5555」，UDP 隧道天然支持端口映射；③ 实现可裁剪：M9 只做 **IPv4 + ARP 应答 + ICMP echo + UDP 入站端口转发 + 出站 UDP**，TCP 出站后置（adb 主要走 TCP，故需 TCP——见下修正）。

**修正**：adb over TCP 是 TCP 连接，纯 UDP 隧道不够。**M9 折中方案**：后端同时实现 **UDP 隧道 + 轻量 TCP 中继**——出站 TCP 由宿主代发（宿主 socket connect 目标，双向字节泵回 guest），入站 TCP（宿主 5555→guest 5555）由宿主 listen + accept 后转字节流。约 700-900 行 C，无第三方库。等价于「用户态 SLIRP 的最小子集」。

### 2.4 guest→宿主端口映射（adb 5555）

- guest 侧：`setprop service.adb.tcp.port 5555 && stop adbd && start adbd`，adbd 监听 5555。
- 宿主后端：listen `127.0.0.1:5555`，accept 后建立一条 TCP 中继流；guest 收到 SYN 时由宿主 `connect()` 到 guest 虚拟 IP（如 `10.0.2.15`，见 §2.5）。
- 验收：`adb connect 127.0.0.1:5555` → `adb shell getprop ro.build.version.sdk`（PLAN-NEXT §3 L4a+）。
- 备选（更早可用）：串口 shell 内直接跑命令，不经网络（PLAN-NEXT L4a 降级判据）。

### 2.5 网络参数约定【推断】

| 项 | 值 |
|---|---|
| guest IP | `10.0.2.15`（SLIRP 惯例，便于 adb/scrcpy 记忆） |
| 宿主网关 | `10.0.2.2` |
| DNS | `10.0.2.3` |
| guest MAC | `52:54:00:12:34:56`（写入 virtio-net config 空间） |
| MTU | 1500 |

### 2.6 波10 实现状态与真核实测（v1.2）

> **已实现**：net 槽 `0x0A00_0000` virtio-mmio modern(v2) transport + 宿主用户态 NIC/NAT 后端；未用 blk/console 槽保持占位。

**代码**
- `core/virtio.{h,c}`：transport。MMIO 最小组按 `include/uapi/linux/virtio_mmio.h`：Magic/Version/DeviceID/VendorID、DeviceFeatures(Sel)/DriverFeatures(Sel)、QueueSel/NumMax(256)/Num/Ready、Desc=0x080/84、**Avail=0x090/94、Used=0x0A0/A4**、Notify、ISR(读清)/ACK、Status、ConfigGeneration、Config（MAC[6]+status u16 LE=1）。队列 0=RX/1=TX，描述符链拼接，used ring 回写（TX len=0、RX len=写入字节数），ISR bit0 拉高 GIC48、读 ISR/ACK 撤销（电平语义）。复位（Status 写 0）清协商/队列/待注入帧。
- **Feature**：`VIRTIO_NET_F_MAC`(bit5)|`VIRTIO_NET_F_STATUS`(bit16)|`VIRTIO_F_VERSION_1`(bit32)。`FEATURES_OK` 校验 driver ⊆ device，失败清 FEATURES_OK 置 FAILED。
- **净荷前缀 = 12B**：VERSION_1 下 Linux 用 `struct virtio_net_hdr_v1`（含 num_buffers）；反汇编 `virtio_net.ko::virtnet_probe` 证实由 features 选择 12/10，本设备固定 12。
- `core/virtio_net.c`：后端（进程内线程模型，非独立进程；对宿主仅用普通 `AF_INET/SOCK_DGRAM|SOCK_STREAM` socket，无 root/TAP/raw）。功能：ARP 代理（答 gw/guest IP）、ICMP echo 代答（仅 gw_ip）、UDP NAT（会话表 32 条，回程改 dst IP/port）、TCP 中继（出站 + 入站 listen；guest 侧最小 TCP 状态机，自分配 ISN，双向字节泵；会话 16 条）。**约定：发往 gw_ip `10.0.2.2` 的流量重定向到宿主 loopback `127.0.0.1`**（无 root 下访问宿主服务的等价手段）；非 gw 目标按原 IP 出宿主机路由。`listen_port` 默认 0（关闭）；`target_port` 默认 5555。
- `machine.{h,c}`：默认创建并注册 net 槽；step hook 每 1M 步 poll 后端 socket + 投递待注入帧；dbg 暴露 `net.*`/`netbe.*` 计数；`armemu_machine_map_ok()` 纳入 net 槽。

**单元测试**：`tests/test_virtio.c`（接入 `make check`）：寄存器识别/config MAC/link、协商正反用例、非法 QueueNum、TX 帧→后端计数/used ring/IRQ48、RX 投递/载荷解析/used 长度、未用槽占位、后端 ARP/ICMP/UDP 本地环回/TCP 出站环回（SYN|ACK、数据往返、ack 序号）。

**真核实测**（Debian 6.1.0-50 + 自带 `virtio_mmio/net_failover/virtio_net.ko`，复现脚本 `tools/net-demo.sh`）：
- 命令：`sh tools/net-demo.sh`（构建 initramfs → 起宿主 HTTP:8080 / UDP echo:9999 → `boot_run.py --jit 0 --max 1250000000`）。
- 串口：`UDP: recv n=25`（宿主 `build/w10-udp.log`：`RX b'w10-udp-ping'`）；`TCP: connect 10.0.2.2:8080 OK`、`TCP: recv n=132`（宿主 `build/w10-http.log`：`127.0.0.1 /`，132B 响应全文含 `HELLO-FROM-HOST w10`）；`W10-NET: done`。日志 `build/w10-boot-net.log`。
- 注：guest busybox `sleep/ping/wget` applet 命中模拟器既有 FP/SIMD 覆盖缺口（`movi d15,#0`、`fcsel`）而 SIGILL；故真实内核数据面用自研裸 syscall 程序 `tools/init-net.S` 验证，ICMP 双向由单测覆盖。

**波10 顺带修复的既有缺陷**
- `machine.c` GICC 优先级过滤方向写反（`priority < pmr` 跳过）→ 真核设 pmr=0xF0、SPI 默认 priority=0xA0 时**所有 SPI 中断被误屏蔽**，virtio RX 投递后 guest 永不读 ISR。改为「priority > pmr 才屏蔽」。
- `tools/programs/timer_irq.asm` 仍用 SP804 旧基址 `0x0A00_0000`（M9 已迁 `0x0A00_4000`），落在 net MMIO 上致差分失败；已修正（差分恢复 51/51）。
- `tools/difftest.py` shim 源码列表补 `core/virtio*.c`（machine.c 引用后 shim 才能链接）。

**未实现/边界（如实）**
- 入站 TCP（宿主端口→guest）状态机已实现但默认关（`listen_port`），adb over TCP 尚未在真核 guest 验证：需 guest adbd（Bionic）+ 串口配置 IP，当前 guest rootfs 为 Debian busybox，无 adbd。
- 不支持：ICMP 出网（ping 外网）、IP 分片重组、广播/组播、DNS/DHCP 代理、外部网络 NAT 伪装源 IP（宿主 socket 用容器源地址，回程靠 socket 五元组而非 IP 改写）。
- TYPER 维持旧值：实测将 ITLinesNumber 改为真实线数会触发一个与本波无关的内核早期崩溃（PID1 SIGSEGV，待后续定位）；PMR 修复后真核 SPI 中断已可正常投递。

### 2.7 波17 virtio-blk 实现状态与真核实测（v1.3）

> **已实现**：slot1 `0x0A00_0200` virtio-mmio modern(v2) 单请求队列；REQ_READ(0)/WRITE(1)/FLUSH(4)，GET_ID/未知类型返回 UNSUPP(2)。后端为宿主 raw image（`pread/pwrite` 定位读写，fd 由 CLI `--disk`/`armemu_machine_blk_attach` 绑定；未绑定时 capacity=0、请求 IOERR）。console 槽仍未实现。

**代码**
- `core/virtio.{h,c}`：transport 泛化为 `dev_id`+`num_queues`+`config_len`；net 保持 RX/TX 双队列，blk 使用 queue0。新增 `virtio_mmio_blk_new()`/`virtio_mmio_blk_set_backend()` 与 `blk_process_avail/blk_submit`（描述符链展开上限 256、单请求数据上限 8MiB）。blk Feature=`SEG_MAX(bit2)|BLK_SIZE(bit6)|FLUSH(bit9)|VERSION_1(bit32)`；config 32B：capacity u64 LE（512B 扇区）、size_max/seg_max=128、blk_size=512。**config 读按访问宽度小端拼装**（`virtio_mmio vm_get_config` 用 readl 读 blk_size，只回首字节会读到 0 → 内核 `invalid block size: 0x0` 探针失败，波17 实测修复）。
- `machine.{h,c}`：默认创建 blk transport（IRQ SPI17=49），`armemu_machine_map_ok()` 纳入 slot1；dbg `blk.*`（capacity/blk_reads/writes/flush/errors/bytes）。
- `cli/main.go`：`boot`/`androidboot` 新增 `--disk <raw image>`；打开失败直接报错退出。

**单元测试**：`tests/test_virtio.c::test_virtio_blk_read_write`（25 项）：寄存器识别/Feature、capacity/blk_size（含 4B 小端读回归）、IN 单描述符、IN 跨 2 描述符拼接、OUT 落盘与回读三重一致、FLUSH status=OK、未知类型 UNSUPP、IRQ49 回调 pending、错误计数。

**真核实测**
- Android ACK 6.1 GSI：`virtio_blk virtio1: [vda] 4023080 512-byte logical blocks (2.06 GB/1.92 GiB)`（= GSI system.img 精确容量），随后 `EXT4-fs (vda): mounted filesystem without journal.`；日志 `build/w17-android-full.log`。
- Debian 6.1.0-50：`insmod virtio_mmio.ko rc=0`、`[vda] 16384 512-byte logical blocks (8.39 MB/8.00 MiB)`（= 测试镜像 8MiB）；读写一致性见 L4B-STATUS §14。
- 注：Debian 官方 `virtio_blk.ko` 带 `__versions` CRC 与签名 trailer，本机 `build/Image` 报 `Unknown symbol memmove`/`Key was rejected by service`；验证用 initramfs 工具剥离这两个段后加载（不改设备模型；详见 `tools/mk_debian_blk_initrd.py` 注释）。

**并发/缓存一致性**：后端仅用 `pread/pwrite`（位置 I/O，同一 fd 多线程安全）；每次请求与宿主页缓存直同步，guest DMA 先拷贝到临时 buffer 再落盘/回灌，无额外用户态 cache。

**未实现/边界（如实）**
- 未 advertise DISCARD/WRITE_ZEROES/SIZE_MAX；未处理 GET_ID(8) 之外的扩展请求（返回 UNSUPP）。
- 未做 cache flush 指令语义（guest 侧 dma-coherent，DT 声明一致）；设备不主动下刷，FLUSH 走 `fdatasync`。
- 无快照/增量镜像、无 io_uring/AIO 后端、无多队列。
- console 槽（SPI18）仍占位。

---

## 3. DTB 生成器扩展（tools/mkdtb.py）

> **实现状态（波9）**：✅ 已实现。新增 `--sp804-base`、`--cma-size`、`--dma-buf-heap`、`--mem-node`、`--disable-virtio`、`--disable-fb`；默认输出 reserved-memory（CMA+dma-buf）、virtio×3、framebuffer、SP804@0x0A00_4000、memory 1GiB。保留手写逐字节 FDT，不依赖 dtc；生成期断言地址冲突。`fdt_check.py` 正向/反向校验已接入 `make check`。
> **波17 扩展**：`--fstab-entry NAME,DEV,MNT,TYPE,MNTFLAGS,FSFLAGS`（可重复）生成 `/firmware/android/fstab`（compatible=`android,fstab`），属性 `dev/type/mnt_point/mnt_flags/fsmgr_flags|fs_mgr_flags`，供 Android init FirstStageMount 从 DT 读取 required partitions；Android 验证命令：`python3 tools/mkdtb.py -o build/android/board-blk.dtb --mem-mb 1024 --fstab-entry system,/dev/block/vda,/system,ext4,ro,first_stage_mount`。

保持现有逐字节手写 FDT 风格（不引入 dtc）。新增参数与节点：

```
mkdtb.py [-o out.dtb] [--mem-mb 1024]
         [--bootconfig 'key=value\n...']          # Android bootconfig
         [--cma-size 0x10000000]                   # reserved-memory CMA（256MiB）
         [--dma-buf-heap 0x70000000,0x10000000]    # dma-buf heap 预留（256MiB）
         [--enable-virtio] [--enable-fb]
         [--sp804-base 0x0A004000]
```

### 3.1 新增节点示例

**reserved-memory（CMA + dma-buf）**：
```dts
reserved-memory {
    #address-cells = <2>; #size-cells = <2>;
    ranges;
    cma_pool: cma@60000000 { compatible = "shared-dma-pool"; reusable;
                              reg = <0 0x60000000 0 0x10000000>; linux,cma-default; };
    dmabuf_heap: dma-buf-heap@70000000 { compatible = "shared-dma-pool"; reusable;
                              reg = <0 0x70000000 0 0x10000000>; };
};
```
【事实：android-containers §3.4 `CONFIG_DMABUF_HEAPS=y`；CMA 供 GPU/gralloc 预留】【推断→实测纠正：CMA `0x6000_0000`(256MiB)、dma-buf `0x7000_0000`(256MiB)；原写「fb 扫描区 `0x6F00_0000` 紧接 CMA 之下」有误（该值在 CMA 区间内），波9 实测后扫描区定为 `0x5F00_0000` 并 no-map 预留，见 §4.2/§0.1】。

**bootconfig（Android 12+）**：作为 `/chosen` 属性或独立节点。Android 规范要求 bootconfig 附在 initramfs 末尾（`#BOOTCONFIG\n` magic），**不是** DT 节点；但 `linux,bootconfig` 亦可被 `CONFIG_BOOT_CONFIG` 接受为 DT 属性【事实：android-boot §2.3】。M9 采用**两者兼容**：`mkdtb.py --bootconfig` 生成 bootconfig blob 文件供打包进 vendor_boot ramdisk 尾部；同时在 `/chosen` 写 `androidboot.use_memfd=1` 兜底（cmdline 并存策略，android-boot §2.3 风险项）。

**多 memory 节点**：M9 仍为单段 1GiB；接口预留 `--mem-node name,base,size` 供后续 split（如 Cuttlefish 把 fb/CMA 排除出 `/memory` 改为 reserved-memory）。

**virtio 节点**：见 §2.1，`--enable-virtio` 时生成 slot0/1/2 三节点。

**fb 节点**：
```dts
framebuffer@0a005000 {            /* 自研寄存器窗（含扫描区声明） */
    compatible = "armemu,framebuffer";
    reg = <0x0a005000 0x40 0x5f000000 0x708000>;
    width = <1280>; height = <720>; format = "x8r8g8b8";
    status = "okay";             /* M9 不接线 IRQ */
};
simple-framebuffer@5f000000 {     /* simpledrm 接管 /dev/fb0 */
    compatible = "simple-framebuffer";
    reg = <0x5f000000 0x708000>;  /* 仅扫描区：simplefb 只取 reg[0] */
    width = <1280>; height = <720>; stride = <5120>; format = "x8r8g8b8";
    status = "okay";
};
reserved-memory {                 /* 扫描区 no-map 排除出 System RAM */
    framebuffer@5f000000 { no-map; reg = <0 0x5f000000 0 0x708000>; };
};
```
实测约束（6.1.0-50）：simplefb 强制要求 `stride`，format 名须为 `x8r8g8b8`（`XR24` 报 Invalid format value）；`reg[0]` 会被当作显存基址，故扫描区必须单独节点。

### 3.2 校验

扩展 `tools/fdt_check.py`：正向遍历含新节点；断言 `reserved-memory` 存在、virtio `reg` 长度=0x200、`dma-coherent` 存在；反向用例（缺 `#address-cells`、reg 越界）必须报错（延续 r13 双向单测纪律）。

---

## 4. DIY Framebuffer 设计

### 4.1 MMIO 寄存器定义（`0x0A00_5000`，32 字节）

| 偏移 | 名称 | 宽度 | 语义 |
|---|---|---|---|
| 0x00 | FB_MAGIC | u32 | 只读 `0x4642_4D45`("FBME") |
| 0x04 | FB_VERSION | u32 | 只读 = 1 |
| 0x08 | FB_STATUS | u32 | bit0=ready；bit1=vblank_pending；写 1 清 vblank |
| 0x0C | FB_WIDTH | u32 | 当前宽度（只读回显） |
| 0x10 | FB_HEIGHT | u32 | 同上 |
| 0x14 | FB_FORMAT | u32 | 只读 = 2(XRGB8888) |
| 0x18 | FB_PANESTART | u64 | guest 写扫描区 GPA（双缓冲切换） |
| 0x20 | FB_VSYNC | u32 | 写 1 请求一次 vblank 注入（M9 初为空操作） |

**分辨率固定 1280×720 XRGB8888**（每像素 4B，单缓冲 3,686,400B ≈ 3.5MiB）。M9 不做动态改分辨率（D2 再做）。

> **实现状态（波9）**：✅ 寄存器骨架已实现于 `core/machine.c`（fb_rd/fb_wr，MMIO 窗 `0x0A00_5000` 大小 `0x40`，覆盖上表偏移并留余量）。只读字段（MAGIC/VERSION/WIDTH/HEIGHT/FORMAT）写忽略；PANESTART 可读写回显；FB_VSYNC 写 1 递增计数并置 STATUS bit1，STATUS 写 bit1 为 W1C。DTB 侧两个节点：`framebuffer@0a005000`（compatible=`armemu,framebuffer`，reg=寄存器窗+扫描区）与 `simple-framebuffer@5f000000`（reg=扫描区，供 simpledrm 自动接管）；另有 `reserved-memory/framebuffer@5f000000`（no-map）把扫描区从 System RAM 排除。实测真核 `simpledrm` 成功注册 `fb0`。**占位未实现**：IRQ 注入、vblank 定时、双缓冲切换时序、动态分辨率、宿主 fb dump 子命令（guest 侧显示链路已可用但无内容合成验证）。

> **实现状态（波35）**：✅ 扫描区端到端内容验收已闭环。新增
> `tools/programs/fb_scanout.asm`（裸机写满 `0x5F00_0000` 扫描区 + 写
> `FB_PANESTART`/`FB_VSYNC` + 读回 `FB_MAGIC`/`FB_STATUS`）与
> `tools/android/fb_dump.py`（宿主经 `emu64_mem()` 读回并校验、输出 PPM），
> 已接入 `make android_check`。实测（`build/w35/reg_check.log`）：
> `regs_w5=0x46424d45`（FBME）、`regs_w6=0x3`（ready+vblank_pending）、
> 460800 槽图案 `bad=0 pattern=PASS`、PPM 2764800B。`tools/boot_android_run.py`
> 增 `--fb-out` 供 Android 长跑导出扫描区。**仍非** Android 合成出画：
> dummy HWC/Gralloc、SwiftShader 未实现；IRQ/vblank/双缓冲时序仍占位。
> SF 崩溃定性与解耦见 `docs/android/L4B-STATUS.md` §32。

### 4.2 扫描区内存布局

> **实现修正（波9 实测）**：扫描区实际基址取 **`0x5F00_0000`**（不是原设计 `0x6F00_0000`）。原因：`0x6F00_0000..0x6F70_8000` 落在 CMA `0x6000_0000..0x6FFF_FFFF` 内，`early_init_dt_reserve_memory` 报 `OVERLAP DETECTED`；且该区必须作为 `no-map` reserved-memory 从 `/memory` 排除，否则 simplefb `request_mem_region` 与 memblock System RAM 冲突。

```
0x5F00_0000  buffer0  1280*720*4 = 3,686,400 B = 0x384000
0x5F38_4000  buffer1  同尺寸 0x384000
0x5F70_8000  结束（< CMA 0x6000_0000，间隔 0x8F8000）
```
精确：`0x384000 × 2 = 0x708000`，起 `0x5F000000` → 终 `0x5F708000`。

guest 写 buffer 即写 guest RAM（`e->mem`），宿主随时可读——**零拷贝**。

### 4.3 guest 侧驱动期望

Linux fbdev：`compatible = "armemu,framebuffer"`，`reg` 含寄存器窗与扫描区；`width/height/format` 属性可选。更省事的做法是让 guest 用 **`simple-framebuffer`**（`compatible="simple-framebuffer"`，`reg=<扫描区>`），内核 `simpledrm`/`efifb` 类驱动自动接管 `/dev/fb0`。**推荐 `simple-framebuffer` 兼容串**：零自研 guest 驱动成本。Android 侧SurfaceFlinger 需要 HWC HAL 把 fbdev 当主显示——dummy HWC 直接返回 client composition，由 SurfaceFlinger 合成后写 `/dev/fb0`。

### 4.4 dummy HWC / Gralloc / SwiftShader 集成点

| 组件 | M9 集成点 |
|---|---|
| HWC HAL | 新建 vendor HAL `hwcomposer.armemu`，`prepare/set` 全部标记 `HWC2_COMPOSITION_CLIENT`，`validate` 返回 client-only；present 时读 fb 扫描区（或 SurfaceFlinger 已写好）并翻转 `FB_PANESTART` |
| Gralloc HAL | `gralloc.armemu`：`ALLOCATE` 走 `ashmem`/`memfd` + `mmap`，`LOCK` 返回 CPU 指针；格式退化 RGBA_8888；不实现 dma-buf fd（M9） |
| SwiftShader | guest 内 `/vendor/lib64/egl/libGLESv2_swiftshader.so` + `libEGL_swiftshader.so`，`ro.hardware.egl=swiftshader`；加载方式：随 vendor ramdisk 打包或从 GSI 外单独推入 `/vendor`【推断：需交叉编译或复用 AOSP 预编译，graphics-perf §10 风险 1】 |
| 宿主窗口 | arm-emu CLI 增 `fb` 子命令：读 `0x6F000000` 扫描区导出 PPM/PNG；后续可接 SDL/X11（D3 前用 scrcpy 替代） |

**关键不确定项**：SurfaceFlinger 对纯 fbdev 的容忍度（graphics-perf §10 风险 2）。备选：实现极简 DRM/KMS（`/dev/dri/card0` + `modetest` 可通过），成本高 1-2 周，**M9 先 fbdev，失败再切**。

> **波52 实测更新（2026-12-24）**：① GSI `system.img` 只有 EGL/GLES loader，无 `egl/` 目录、无任何 `libEGL_<impl>.so`（无 swiftshader/angle/emulation）；libEGL loader 搜索路径 `/system/lib64/egl`、`/vendor/lib64/egl`。② 本地 Google 模拟器 vendor（`build/android/emulator-vendor.img`）有 `_emulation/_angle`，但依赖 goldfish pipe/主机 GPU 通道，`core/` 未建模。③ 宿主仅 x86_64 SwiftShader/Mesa，架构不符。⇒ **SwiftShader 一行在 D1 前不可直接落地**；headless 阶段改用属性 `ro.zygote.disable_gl_preload=true` 跳过 zygote GL preload（AOSP ZygoteInit 原生开关，已实测生效），真正出画仍须补 arm64 软件 EGL/GLES 或自研最小 stub＋HWC/Gralloc。详见 L4B-STATUS §52。

> **波54 实测更新（2026-12-24）——比 (b) dummy HWC 更便宜的替代路径**：PMS 启动前唯一硬阻塞是
> system_server 等待 AIDL 服务 `SurfaceFlingerAIDL`（DMS 构造即查询显示），而 DMS 的
> `PHASE_WAIT_FOR_DEFAULT_DISPLAY` 在拿不到默认显示时会**抛 RuntimeException**。因此可在
> **用户态实现一个 headless `ISurfaceComposer` shim**：注册服务名 `SurfaceFlingerAIDL`
> （descriptor `android.ui.ISurfaceComposer`），至少应答
> `getPhysicalDisplayIds()=[0]`、`getPhysicalDisplayToken`、`getStaticDisplayInfo`、
> `getDynamicDisplayInfoFromId`、`getDesiredDisplayModeSpecs`（事务码
> 6/7/12/13/47；`getCompositionPreference`=34、`getOverlaySupport`=62 可先返回错误→Java 侧得 null）。
> 该路径**不需要**真实 SF/EGL/GLES/HWC/Gralloc，代价≈2–3 人日（raw binder 服务 + parcelable
> 逆向 + SELinux/启动时序）；仅在需要真实出画时再走 D1 的 HWC/Gralloc/SwiftShader。
> **限制**：仅注册而不应答显示枚举会把「干净阻塞」升级为 system_server 崩溃，属不可行；
> 本波未实施。详见 L4B-STATUS §54.2–§54.5。

---

## 5. 分阶段实现顺序

### D0 headless（先决）
- 内容：SP804 迁址 `0x0A00_4000`、DRAM 1GiB、DTB 扩展（reserved-memory/virtio 节点骨架）、MMIO 表扩容（`ARMEMU_MAX_MMIO` 8→16）。
- 验收：`make check && make boottest` RC=0；`mkdtb.py --mem-mb 1024` 生成的 DTB 过 `fdt_check.py`；L4a Debian 有界 boot 串口出现完整 init 序列。
- 依赖：M7（TD-01 引导基址契约）。
- 风险：迁址漏改测试探针；DRAM 扩容后 `test_boot.c` MEM_SIZE 与 CLI 不一致复现（boottest 历史红）。

### D1 出画
- 内容：virtio-net transport + UDP/TCP 中继后端 + DTB 节点；fb MMIO + simple-framebuffer + dummy HWC + Gralloc 退化 + SwiftShader。
- 验收：guest `ip addr` 见 `10.0.2.15`；`ping 10.0.2.2` 通；`adb connect 127.0.0.1:5555` 成功；`dumpsys SurfaceFlinger` 出现主显示；宿主 `armemu fb dump -o build/fb.ppm` 出画面。
- 依赖：D0、M8 shell 通道。
- 风险：**SwiftShader guest 构建/加载（最大不确定项）**；GKI fbdev 容忍度。

### D2 双缓冲 / VSync
- 内容：`FB_PANESTART` 双缓冲翻转、`FB_VSYNC` 定时注入（借 SP804 或 arch timer 中断）、分辨率/格式协商。
- 验收：`dumpsys SurfaceFlinger --latency` 稳定帧间隔；滚动无明显撕裂。
- 依赖：D1。
- 风险：VSync 与合成节奏耦合，可能引入 SurfaceFlinger 卡顿。

### D3 scrcpy
- 内容：guest 内 scrcpy server（MediaProjection）或宿主直读 fb；录屏留痕。
- 验收：`scrcpy --new-display=1280x720 --record=build/m9.mp4` 出画（graphics-perf §6）。
- 依赖：D1/D2 + adb。
- 风险：编码器占用 guest CPU，解释执行下可能不可用；降级为宿主 fb 截图序列。

---

## 6. 接口草案（签名级）

> 均为**新增**，不改动现有函数体；集成点已标注。

```c
/* ---- core/arm64.h：MMIO 容量与 IRQ 常量 ---- */
#define ARMEMU_MAX_MMIO 16                 /* 原 8，arm64_internal.h:11 */
enum { ARMEMU_IRQ_UART0 = 33, ARMEMU_IRQ_TIMER0 = 36,
       ARMEMU_IRQ_VIRTIO_NET = 48, ARMEMU_IRQ_VIRTIO_BLK = 49,
       ARMEMU_IRQ_VIRTIO_CONSOLE = 50, ARMEMU_IRQ_FB = 52 };

/* ---- core/virtio.h（新增）---- */
typedef struct virtio_mmio virtio_mmio;
struct virtio_mmio_cfg {
    uint64_t base;          /* 槽基址 0x0a000000+0x200*n */
    int      irq;           /* SPI16+n 全局号 */
    int      device_id;     /* 1=net 2=blk 5=console */
    void    *backend;       /* virtio_net_backend* */
};
virtio_mmio *virtio_mmio_new(emu64 *e, const struct virtio_mmio_cfg *cfg);
void         virtio_mmio_free(virtio_mmio *v);
int          virtio_mmio_kick(virtio_mmio *v, int queue);   /* QueueNotify */

/* net 后端（udp/tcp 中继）*/
typedef struct virtio_net_backend virtio_net_backend;
typedef void (*virtio_net_tx_fn)(const uint8_t *pkt, size_t len, void *user);
virtio_net_backend *virtio_net_backend_new(const char *bind_host, uint16_t host_port,
                                           void *user);
int  virtio_net_backend_poll(virtio_net_backend *b, virtio_net_tx_fn rx_cb);
void virtio_net_backend_send(virtio_net_backend *b, const uint8_t *pkt, size_t len);

/* ---- core/machine.h：cfg 扩字段（向后兼容，旧 cfg=NULL 用默认）---- */
typedef struct {
    uint64_t uart_base, timer_base, gicd_base, gicc_base;
    uint64_t fb_reg_base;        /* 默认 0x0A005000 */
    uint64_t fb_scan_base;       /* 默认 0x6F000000 */
    uint32_t fb_width, fb_height;
} armemu_machine_cfg;

/* ---- core/fbdev.h（新增）---- */
typedef struct armemu_fb armemu_fb;
armemu_fb *armemu_fb_new(emu64 *e, const armemu_machine_cfg *cfg);
void armemu_fb_free(armemu_fb *f);
int  armemu_fb_dump_ppm(armemu_fb *f, const char *path);   /* 宿主读扫描区 */
uint64_t armemu_fb_scan_addr(const armemu_fb *f);

/* 集成点：
 *  - armemu_machine_new() 内追加 emu64_add_mmio(fb_reg_base, +0x20,...)
 *  - machine_step() 内调用 virtio_mmio_kick 的 poll（或独立 step hook 链）
 *  - mkdtb.py 输出与 armemu_machine_cfg 默认值同源（共享常量清单）
 */
```

**与 boot.c 集成**：无直接改动；DRAM 扩容通过 `ARMEMU_DRAM_MB` 宏生效，`armemu_boot_setup` 的 RAM 守卫自动适配。

---

## 7. 风险与未核验项

| ID | 风险 | 等级 | 缓解 |
|---|---|---|---|
| DR1 | SwiftShader guest 构建/加载路径未知 | 高 | 先在 x86 容器 redroid 验证，再移植；M9 允许「宿主读 fb 出画」为最低验收 |
| DR2 | GKI/新版 Android 对纯 fbdev 容忍度下降 | 中高 | D1 备选极简 DRM/KMS |
| DR3 | virtio-mmio modern 模式 guest 侧队列时序复杂（SMC 无关但描述符 DMA 语义） | 中 | 先用 L4a Linux `virtio_net` 验证，再上 ACK |
| DR4 | MMIO 顺序匹配 + 8→16 表项，需确认无地址重叠（fb 0x0A005000 vs SP804 0x0A004000） | 中 | `make check` 增重叠断言 |
| DR5 | TCP 中继后端正确性（adb 协议长连接、分包） | 中 | 以 `adb shell echo ok` 往返为第一验收 |
| DR6 | 【未核验】virtio 规范 DeviceFeatures bit 布局、Linux virtio_mmio 对 `dma-coherent` 的实际要求 | — | 实现期对照 `drivers/virtio/virtio_mmio.c` 与 OASIS 1.3 §4.2 |

> 交付边界：本文档不含实现体；所有地址/IRQ/尺寸为**实现必须遵循的明确值**，变更需回写本表并同步 `mkdtb.py`/`machine.c` 默认值。
