#!/usr/bin/env python3
"""mkdtb.py — 生成 arm-emu 默认机器的最小 FDT/DTB（逐字节按 Devicetree 规范手写，不依赖 dtc）

用法: mkdtb.py [-o out.dtb] [--mem-mb 1024] [--bootargs '...']
              [--sp804-base 0x0A004000]
              [--cma-size 0x10000000] [--dma-buf-heap 0x70000000,0x10000000]
              [--mem-node name,base,size]...   # 追加多 memory 节点（预留）
              [--disable-virtio] [--disable-fb]

波9 DEV-01/DEV-03/DEV-05：
  - SP804 迁址默认 0x0A00_4000（避开 QEMU virt VIRT_MMIO 首槽区
    0x0A00_0000..0x0A00_3FFF 与 SPI16+ IRQ）；
  - DRAM 默认 1GiB；
  - reserved-memory（CMA + dma-buf heap，均 shared-dma-pool/reusable）；
  - virtio-mmio slot0/1/2 = net/blk/console @0x0A00_0000/200/400，
    DTB interrupts hwirq = SPI16+n（16/17/18），对应 GIC 全局 IRQ 48/49/50；
    本波仅为 DT 声明占位，设备模型未实现；
  - framebuffer 寄存器窗 0x0A00_5000 + 扫描区 0x6F00_0000（骨架）。
"""
import argparse
import struct

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE, FDT_END_NODE, FDT_PROP, FDT_NOP, FDT_END = 1, 2, 3, 4, 9

# ---- 地址常量（与 core/machine.h、docs/design/devices.md §1 同源）----
PHYS_BASE      = 0x40000000
SP804_BASE     = 0x0A004000          # t0；t1 = +0x100
FB_REG_BASE    = 0x0A005000
FB_REG_SIZE    = 0x40               # 覆盖到 FB_VSYNC(0x20)+4 并留余量
FB_SCAN_BASE   = 0x5F000000
FB_WIDTH       = 1280
FB_HEIGHT      = 720
FB_SCAN_SIZE   = 0x708000           # 双缓冲 2 × 1280*720*4 = 0x708000
CMA_BASE       = 0x60000000
CMA_SIZE       = 0x10000000         # 256MiB
DMABUF_BASE    = 0x70000000
DMABUF_SIZE    = 0x10000000         # 256MiB
VIRTIO_BASE    = 0x0A000000
VIRTIO_SLOT_SZ = 0x200
VIRTIO_SPI_BASE = 16                # 槽 n → SPI 16+n → 全局 IRQ 32+16+n = 48+n

strings: dict = {}
strings_off: dict = {}

_strings_buf = bytearray()


def str_off(s: str) -> int:
    if s not in strings_off:
        strings_off[s] = len(_strings_buf)
        _strings_buf.extend(s.encode() + b"\0")
    return strings_off[s]


def pad4(buf: bytes) -> bytes:
    return buf + b"\0" * ((4 - len(buf) % 4) % 4)


def node_open(name: bytes) -> bytes:
    """FDT_BEGIN_NODE + 节点名，名字按规范补齐到 4 字节对齐。

    曾因根节点名 "\\0" 只写 1 字节且不补齐，导致后续 token 全部错位：
    内核 fdt_next_tag 按对齐读 token 全部失配 → DTB 遍历在根节点即返回
    FDT_END → memory 节点未注册 → memblock_phys_alloc 返回 0 → panic。"""
    return u32(FDT_BEGIN_NODE) + name + b"\0" * ((4 - len(name) % 4) % 4)


def node_close() -> bytes:
    return u32(FDT_END_NODE)


def prop(name: str, value: bytes) -> bytes:
    # FDT_PROP: tok + val_len + nameoff（指向串表），值按规范补齐到 4 字节对齐
    return (struct.pack(">II", FDT_PROP, len(value)) + u32(str_off(name))
            + value + b"\0" * ((4 - len(value) % 4) % 4))


def u32(v) -> bytes:
    return struct.pack(">I", v & 0xFFFFFFFF)


def cells2(addr: int, size: int) -> bytes:
    """root 上下文 #address-cells=2/#size-cells=2 的 reg 值（hi lo hi lo）。"""
    return u32(addr >> 32) + u32(addr) + u32(size >> 32) + u32(size)


def cells1(addr: int, size: int) -> bytes:
    """soc 上下文 #address-cells=1/#size-cells=1 的 reg 值。"""
    return u32(addr) + u32(size)


def gic_spi_irq(spi: int) -> bytes:
    """GIC v2 中断说明符：<GIC_SPI=0, hwirq=SPI 号, level-high=4>。
    注意 hwirq 字段是 SPI 号而非全局 IRQ 号（全局 = 32 + SPI）。"""
    return u32(0) + u32(spi) + u32(4)


def build(mem_size: int, bootargs: str, mem_base: int = PHYS_BASE,
          sp804_base: int = SP804_BASE,
          cma_base: int = CMA_BASE, cma_size: int = CMA_SIZE,
          dmabuf_base: int = DMABUF_BASE, dmabuf_size: int = DMABUF_SIZE,
          extra_mem=None, virtio: bool = True, fb: bool = True,
          fstab=None, virtio_blk2: bool = False, virtio_blk3: bool = False) -> bytes:
    extra_mem = list(extra_mem or [])
    fstab = list(fstab or [])
    # ---- 地址规划断言：冲突必须在生成期暴露，不得静默产出坏 DTB ----
    virtio_end = VIRTIO_BASE + 32 * VIRTIO_SLOT_SZ          # 0x0A00_4000
    assert not (VIRTIO_BASE <= sp804_base < virtio_end), \
        "SP804 基址落入 VIRT_MMIO 32 槽区 0x%X..0x%X" % (VIRTIO_BASE, virtio_end)
    assert not (sp804_base <= FB_REG_BASE < sp804_base + 0x1000), \
        "framebuffer 寄存器窗与 SP804 区间重叠"
    for nm, b, s in [("cma", cma_base, cma_size), ("dma-buf", dmabuf_base, dmabuf_size),
                     ("fb-scan", FB_SCAN_BASE, FB_SCAN_SIZE)]:
        assert b >= mem_base and b + s <= mem_base + mem_size, \
            "%s 0x%X+0x%X 超出 /memory [0x%X,0x%X)" % (
                nm, b, s, mem_base, mem_base + mem_size)
    for i, item in enumerate(extra_mem):
        nm, b, s = item
        assert b >= mem_base and b + s <= mem_base + mem_size, \
            "--mem-node[%d] %s 0x%X+0x%X 超出 /memory" % (i, nm, b, s)

    strings.clear(); strings_off.clear(); _strings_buf.clear()
    st = b""

    # 根节点
    st += node_open(b"\0")
    st += prop("compatible", b"armemu,virt\0")
    st += prop("#address-cells", u32(2))
    st += prop("#size-cells", u32(2))
    st += prop("interrupt-parent", u32(1))  # phandle 1 = /soc/intc

    def mem_node(name: str, base: int, size: int) -> bytes:
        b = node_open(("%s\0" % name).encode())
        b += prop("device_type", b"memory\0")
        b += prop("reg", cells2(base, size))
        b += node_close()
        return b

    # /memory@<base>（真机惯例：DRAM 从 0x40000000 起，内核装载基址依赖此约定）
    st += mem_node("memory@%x" % mem_base, mem_base, mem_size)
    # 多 memory 节点（预留接口：未来 split，如把 fb/CMA 排除出 /memory）
    for nm, b, s in extra_mem:
        label = nm if nm else "memory@%x" % b
        if "@" not in label:
            label = "memory@%x" % b
        st += mem_node(label, b, s)

    # /reserved-memory：CMA + dma-buf heap（shared-dma-pool/reusable 骨架）
    if cma_size or dmabuf_size:
        st += node_open(b"reserved-memory\0")
        st += prop("#address-cells", u32(2))
        st += prop("#size-cells", u32(2))
        st += prop("ranges", b"")
        if cma_size:
            st += node_open(b"cma@%x\0" % cma_base)
            st += prop("compatible", b"shared-dma-pool\0")
            st += prop("reusable", b"")
            st += prop("reg", cells2(cma_base, cma_size))
            st += prop("linux,cma-default", b"")
            st += node_close()
        if dmabuf_size:
            st += node_open(b"dma-buf-heap@%x\0" % dmabuf_base)
            st += prop("compatible", b"shared-dma-pool\0")
            st += prop("reusable", b"")
            st += prop("reg", cells2(dmabuf_base, dmabuf_size))
            st += node_close()
        # fb 扫描区必须从 /memory 中排除（no-map），否则 simplefb 的
        # request_mem_region 与 memblock 的 System RAM 资源冲突（实测 -ENOMEM
        # "cannot reserve video memory"）。扫描区仍是 DRAM，guest 物理直写不受影响。
        if fb:
            st += node_open(b"framebuffer@%x\0" % FB_SCAN_BASE)
            st += prop("no-map", b"")
            st += prop("reg", cells2(FB_SCAN_BASE, FB_SCAN_SIZE))
            st += node_close()
        st += node_close()

    # /cpus（r17：消除内核启动早期 "missing boot CPU MPIDR" 噪声——
    # 内核 smp_prepare_boot_cpu / cpuinfo 路径会读 DTB 的 cpu 节点拓扑）
    st += node_open(b"cpus\0")
    st += prop("#address-cells", u32(1))
    st += prop("#size-cells", u32(0))
    st += node_open(b"cpu@0\0")
    st += prop("device_type", b"cpu\0")
    st += prop("compatible", b"arm,cortex-a72\0")
    st += prop("reg", u32(0))          # MPIDR Aff0=0（单核，boot cpuid 0）
    st += prop("enable-method", b"spin-table\0")
    st += node_close()
    st += node_close()

    # /chosen
    st += node_open(b"chosen\0")
    st += prop("bootargs", bootargs.encode() + b"\0")
    # r50 ⑩：/chosen rng-seed——bootloader 熵种子，内核 6.1 配合
    # random.trust_cpu=on 立即初始化 crng（模拟器无其他熵源）
    st += prop("rng-seed", bytes((0xA5, 0x3C, 0x7E, 0x11, 0x9D, 0x42, 0x68, 0xB7)))
    st += prop("stdout-path", b"uart0\0")
    # initrd 占位（r26）：boot.c armemu_boot_setup_initrd 运行期原地回填实际地址。
    # 无 initrd 时保持 0/0，内核按无 initrd 处理（沿用旧 DTB 语义）
    st += prop("linux,initrd-start", b"\0" * 8)
    st += prop("linux,initrd-end", b"\0" * 8)
    st += node_close()

    # /soc
    st += node_open(b"soc\0")
    st += prop("compatible", b"simple-bus\0")
    st += prop("#address-cells", u32(1))
    st += prop("#size-cells", u32(1))
    st += prop("ranges", b"")

    # /soc/uart0（PL011）
    st += node_open(b"uart0\0")
    st += prop("compatible", b"arm,pl011\0arm,primecell\0")
    st += prop("reg", cells1(0x09000000, 0x1000))
    st += prop("interrupts", gic_spi_irq(1))  # GIC SPI 1（IRQ 33），level-high
    # r29：pl011 驱动 devm_clk_get(NULL) 需要 apb_pclk —— 无 clocks 属性时 probe
    # 静默 defer，ttyAMA0 永不注册 → /dev/console 打不开 → init write 无输出。
    st += prop("clocks", u32(2))           # phandle 2 = /soc/clock24m
    st += prop("clock-names", b"apb_pclk\0")
    # 波14：与 CNTFRQ_EL0（core/arm64.c = 54MHz）一致，避免 ns↔tick 换算失衡
    st += prop("clock-frequency", u32(54000000))
    st += prop("status", b"okay\0")
    st += node_close()

    # /soc/timer（SP804）——波9 DEV-01 迁址；IRQ 仍 SPI4/SPI5（36/37）
    st += node_open(("timer@%08x\0" % sp804_base).encode())
    st += prop("compatible", b"arm,sp804\0arm,primecell\0")
    st += prop("reg", cells1(sp804_base, 0x1000))
    st += prop("interrupts", gic_spi_irq(4))  # IRQ 36
    st += prop("clocks", u32(2))           # phandle 2 = /soc/clock24m（r20）
    st += prop("clock-names", b"apb_pclk\0")
    st += node_close()

    # /soc/clock24m（fixed-clock，SP804 的 clock provider）
    st += node_open(b"clock24m\0")
    st += prop("compatible", b"fixed-clock\0")
    st += prop("#clock-cells", u32(0))
    # 波14：频率必须等于模拟器 CNTFRQ_EL0（54MHz）：各计数器按「每步 +1」推进，
    # DT 若声明其他频率，内核 ns↔tick 换算会产生负 delta → 比较器永久过期/中断风暴。
    st += prop("clock-frequency", u32(54000000))
    st += prop("phandle", u32(2))
    st += node_close()

    # /timer（arm64 time_init 必需：architected timer；缺节点 → timer_probe
    # no matching timers → Kernel panic "Unable to initialise architected timer"，r20 卡点）
    # PPI 编码 3 元组 <type=1 PPI, hwirq=GIC PPI 号（-16 偏移）, flags>：
    # 13=sec-phys 14=phys 11=virt 10=hyp-ns；0xf08 = level-low + PPI 语义
    st += node_open(b"timer\0")
    st += prop("compatible", b"arm,armv8-timer\0")
    st += prop("interrupt-parent", u32(1))
    st += prop("interrupts", u32(1) + u32(13) + u32(0xF08)
               + u32(1) + u32(14) + u32(0xF08)
               + u32(1) + u32(11) + u32(0xF08)
               + u32(1) + u32(10) + u32(0xF08))
    st += node_close()

    # /soc/intc（GICv2）
    st += node_open(b"intc@08000000\0")
    st += prop("compatible", b"arm,gic-400\0arm,cortex-a15-gic\0")
    st += prop("reg", cells1(0x08000000, 0x1000) + cells1(0x08010000, 0x100))
    st += prop("interrupt-controller", b"")
    st += prop("#interrupt-cells", u32(3))
    st += prop("#address-cells", u32(0))
    st += prop("phandle", u32(1))          # r20：根节点 interrupt-parent=1 的引用目标
    st += node_close()

    # /soc/virtio-net|blk|console（波9 占位：仅 DT 声明，设备模型未实现）
    # reg 每槽 0x200；DT hwirq = SPI16+n → Linux 全局 IRQ 32+16+n = 48/49/50。
    if virtio:
        for idx, dev in enumerate((("virtio-net", 1), ("virtio-blk", 2),
                                   ("virtio-console", 5))):
            name, devid = dev
            st += node_open(("virtio-%s@%08x\0" % (name.split("-")[1], VIRTIO_BASE + idx * VIRTIO_SLOT_SZ)).encode())
            st += prop("compatible", b"virtio,mmio\0")
            st += prop("reg", cells1(VIRTIO_BASE + idx * VIRTIO_SLOT_SZ, VIRTIO_SLOT_SZ))
            st += prop("interrupts", gic_spi_irq(VIRTIO_SPI_BASE + idx))
            st += prop("dma-coherent", b"")
            st += prop("status", b"okay\0")
            st += node_close()
        # 波22：第二 virtio-blk（vendor 盘 vdb），槽3 @0x0A00_0600，
        # DT hwirq = SPI19 → Linux 全局 IRQ 51，与 core/machine.c ARMEMU_IRQ_VIRTIO_BLK2 一致。
        if virtio_blk2:
            idx = 3
            st += node_open(("virtio-blk@%08x\0" % (VIRTIO_BASE + idx * VIRTIO_SLOT_SZ)).encode())
            st += prop("compatible", b"virtio,mmio\0")
            st += prop("reg", cells1(VIRTIO_BASE + idx * VIRTIO_SLOT_SZ, VIRTIO_SLOT_SZ))
            st += prop("interrupts", gic_spi_irq(VIRTIO_SPI_BASE + idx))
            st += prop("dma-coherent", b"")
            st += prop("status", b"okay\0")
            st += node_close()
        # 波44：第三 virtio-blk（userdata 盘 vdc），槽4 @0x0A00_0800，
        # DT hwirq = SPI20 → Linux 全局 IRQ 52，与 core/machine.c
        # ARMEMU_IRQ_VIRTIO_BLK3 一致。仅当调用方显式要求时声明，既有 DTB
        # 无此节点故不会探到多余磁盘。
        if virtio_blk3:
            idx = 4
            st += node_open(("virtio-blk@%08x\0" % (VIRTIO_BASE + idx * VIRTIO_SLOT_SZ)).encode())
            st += prop("compatible", b"virtio,mmio\0")
            st += prop("reg", cells1(VIRTIO_BASE + idx * VIRTIO_SLOT_SZ, VIRTIO_SLOT_SZ))
            st += prop("interrupts", gic_spi_irq(VIRTIO_SPI_BASE + idx))
            st += prop("dma-coherent", b"")
            st += prop("status", b"okay\0")
            st += node_close()

    # /soc/framebuffer@0a005000（波9 DEV-05：寄存器窗 + 扫描区，自研兼容串。
    # 注意 simple-framebuffer/simpledrm 只取 reg[0]，故扫描区必须由下面的
    # 独立节点单独声明，否则 simpledrm 会把 MMIO 寄存器窗当显存映射。）
    if fb:
        st += node_open(("framebuffer@%08x\0" % FB_REG_BASE).encode())
        st += prop("compatible", b"armemu,framebuffer\0")
        st += prop("reg", cells1(FB_REG_BASE, FB_REG_SIZE) + cells1(FB_SCAN_BASE, FB_SCAN_SIZE))
        st += prop("width", u32(FB_WIDTH))
        st += prop("height", u32(FB_HEIGHT))
        st += prop("format", b"x8r8g8b8\0")
        st += prop("status", b"okay\0")
        st += node_close()
        # /soc/simple-framebuffer@6f000000：交给 simpledrm 自动接管 /dev/fb0。
        # 实测（build/Image, 6.1.0-50）：simplefb 要求显式 stride（否则
        # "Can't parse stride property", -EINVAL），且 format 名须为
        # "x8r8g8b8"（"XR24" 报 "Invalid format value"）。
        st += node_open(("simple-framebuffer@%x\0" % FB_SCAN_BASE).encode())
        st += prop("compatible", b"simple-framebuffer\0")
        st += prop("reg", cells1(FB_SCAN_BASE, FB_SCAN_SIZE))
        st += prop("width", u32(FB_WIDTH))
        st += prop("height", u32(FB_HEIGHT))
        st += prop("stride", u32(FB_WIDTH * 4))
        st += prop("format", b"x8r8g8b8\0")
        st += prop("status", b"okay\0")
        st += node_close()

    # /firmware/android/fstab（波17：Android init 首选的 DT fstab）
    # 子节点属性名对齐 system/core/fs_mgr/fs_mgr_fstab.cpp 的 ReadDtFstab：
    # dev / type / mnt_point / mnt_flags / fsmgr_flags（兼容写 fs_mgr_flags）。
    if fstab:
        st += node_open(b"firmware\0")
        st += node_open(b"android\0")
        st += node_open(b"fstab\0")
        st += prop("compatible", b"android,fstab\0")
        for ent in fstab:
            name, dev, mnt, typ, mntflags, fsflags = ent
            st += node_open(("%s\0" % name).encode())
            st += prop("dev", dev.encode() + b"\0")
            st += prop("type", typ.encode() + b"\0")
            st += prop("mnt_point", mnt.encode() + b"\0")
            st += prop("mnt_flags", mntflags.encode() + b"\0")
            st += prop("fsmgr_flags", fsflags.encode() + b"\0")
            st += prop("fs_mgr_flags", fsflags.encode() + b"\0")
            st += node_close()
        st += node_close()
        st += node_close()
        st += node_close()

    st += node_close()   # /soc
    st += node_close()   # /
    st += u32(FDT_END)
    st = pad4(st)

    strb = pad4(bytes(_strings_buf))

    struct_off = 40 + 16     # header(10×u32=40) + rsvmap(16)
    strings_off_v = struct_off + len(st)
    total = strings_off_v + len(strb)
    hdr = (u32(FDT_MAGIC) + u32(total) + u32(struct_off) + u32(strings_off_v) +
           u32(40) +                         # off_mem_rsvmap（紧跟 header）
           u32(17) + u32(16) + u32(0) +      # version 17, last-comp 16, boot cpuid 0
           u32(len(strb)) + u32(len(st)))    # size_dt_strings, size_dt_struct
    rsv = b"\0" * 16
    return hdr + rsv + st + strb


def _parse_fstab_entry(spec: str):
    parts = [p.strip() for p in spec.split(",")]
    if len(parts) != 6:
        raise argparse.ArgumentTypeError(
            "--fstab-entry 需为 name,dev,mnt,type,mntflags,fsflags")
    return tuple(parts)


def _parse_mem_node(spec: str):
    parts = spec.split(",")
    if len(parts) != 3:
        raise argparse.ArgumentTypeError("--mem-node 需为 name,base,size")
    return (parts[0], int(parts[1], 0), int(parts[2], 0))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", default="build/board.dtb")
    ap.add_argument("--mem-mb", type=int, default=1024)
    ap.add_argument("--sp804-base", type=lambda x: int(x, 0), default=SP804_BASE)
    ap.add_argument("--cma-size", type=lambda x: int(x, 0), default=CMA_SIZE,
                    help="0 = 不生成 CMA reserved-memory")
    ap.add_argument("--dma-buf-heap", default="%#x,%#x" % (DMABUF_BASE, DMABUF_SIZE),
                    help="base,size；空串 = 不生成 dma-buf heap 预留")
    ap.add_argument("--mem-node", action="append", type=_parse_mem_node, default=[],
                    metavar="NAME,BASE,SIZE", help="追加多 memory 节点（预留）")
    ap.add_argument("--fstab-entry", action="append", type=_parse_fstab_entry,
                    default=[], metavar="NAME,DEV,MNT,TYPE,MNTFLAGS,FSFLAGS",
                    help="追加 /firmware/android/fstab 分区（如 system,/dev/block/vda,/system,ext4,ro,first_stage_mount）")
    ap.add_argument("--disable-virtio", action="store_true")
    ap.add_argument("--virtio-blk2", action="store_true",
                    help="追加第二 virtio-blk 槽3 @0x0A00_0600（IRQ SPI19=51，vendor/vdb）")
    ap.add_argument("--virtio-blk3", action="store_true",
                    help="追加第三 virtio-blk 槽4 @0x0A00_0800（IRQ SPI20=52，userdata/vdc）")
    ap.add_argument("--disable-fb", action="store_true")
    ap.add_argument("--bootargs", default="console=ttyAMA0 earlycon=pl011,mmio,0x09000000 random.trust_cpu=on random.trust_bootloader=on norandmaps")
    a = ap.parse_args()
    dmabuf = a.dma_buf_heap.strip()
    if dmabuf:
        b, s = dmabuf.split(",")
        dmabuf_base, dmabuf_size = int(b, 0), int(s, 0)
    else:
        dmabuf_base, dmabuf_size = DMABUF_BASE, 0
    blob = build(a.mem_mb * 1024 * 1024, a.bootargs,
                 sp804_base=a.sp804_base,
                 cma_size=a.cma_size, dmabuf_base=dmabuf_base,
                 dmabuf_size=dmabuf_size, extra_mem=a.mem_node,
                 virtio=not a.disable_virtio, fb=not a.disable_fb,
                 fstab=a.fstab_entry, virtio_blk2=a.virtio_blk2,
                 virtio_blk3=a.virtio_blk3)
    with open(a.o, "wb") as f:
        f.write(blob)
    print(f"DTB {a.o}: {len(blob)} bytes (mem={a.mem_mb}MB sp804={a.sp804_base:#x})")


if __name__ == "__main__":
    main()
