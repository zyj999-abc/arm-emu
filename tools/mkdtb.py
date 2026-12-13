#!/usr/bin/env python3
"""mkdtb.py — 生成 arm-emu 默认机器的最小 FDT/DTB（逐字节按 Devicetree 规范手写，不依赖 dtc）

用法: mkdtb.py [-o out.dtb] [--mem-mb 256] [--bootargs '...']
"""
import argparse
import struct

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE, FDT_END_NODE, FDT_PROP, FDT_NOP, FDT_END = 1, 2, 3, 4, 9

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

def prop(name: str, value: bytes) -> bytes:
    # FDT_PROP: tok + val_len + nameoff（指向串表），值按规范补齐到 4 字节对齐
    return (struct.pack(">II", FDT_PROP, len(value)) + u32(str_off(name))
            + value + b"\0" * ((4 - len(value) % 4) % 4))

def pad4(buf: bytes) -> bytes:
    return buf + b"\0" * ((4 - len(buf) % 4) % 4)

def u32(v): return struct.pack(">I", v)
def u64(v): return struct.pack(">QQ", 0, v)  # address-cells=2: hi lo（基址 < 4G 时 hi=0）

def build(mem_size: int, bootargs: str, mem_base: int = 0x40000000) -> bytes:
    strings.clear(); strings_off.clear(); _strings_buf.clear()
    st = b""

    # 根节点
    st += node_open(b"\0")
    st += prop("compatible", b"armemu,virt\0")
    st += prop("#address-cells", u32(2))
    st += prop("#size-cells", u32(2))
    st += prop("interrupt-parent", u32(1))  # phandle 1 = /soc/intc

    # /memory@<base>（真机惯例：DRAM 从 0x40000000 起，内核装载基址依赖此约定）
    # 注意：mem_size 必须不超过模拟器后备内存 memsz-0x40000000（CLI 默认 1GB+64MB，
    # 即 DRAM 最多 64MB），否则内核顶部分配的页表页访问即宿主 OOB（r14 卡点根因）。
    st += node_open(("memory@%x\0" % mem_base).encode())
    st += prop("device_type", b"memory\0")
    st += prop("reg", u32(mem_base >> 32) + u32(mem_base & 0xFFFFFFFF)
               + u32(mem_size >> 32) + u32(mem_size & 0xFFFFFFFF))
    st += u32(FDT_END_NODE)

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
    st += u32(FDT_END_NODE)
    st += u32(FDT_END_NODE)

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
    st += u32(FDT_END_NODE)

    # /soc
    st += node_open(b"soc\0")
    st += prop("compatible", b"simple-bus\0")
    st += prop("#address-cells", u32(1))
    st += prop("#size-cells", u32(1))
    st += prop("ranges", b"")

    # /soc/uart0（PL011）
    st += node_open(b"uart0\0")
    st += prop("compatible", b"arm,pl011\0arm,primecell\0")
    st += prop("reg", u32(0x09000000) + u32(0x1000))
    st += prop("interrupts", u32(0) + u32(1) + u32(4))  # GIC SPI 1 (IRQ 33), level-high
    # r29：pl011 驱动 devm_clk_get(NULL) 需要 apb_pclk —— 无 clocks 属性时 probe
    # 静默 defer，ttyAMA0 永不注册 → /dev/console 打不开 → init write 无输出。
    st += prop("clocks", u32(2))           # phandle 2 = /soc/clock24m
    st += prop("clock-names", b"apb_pclk\0")
    st += prop("clock-frequency", u32(24000000))
    st += prop("status", b"okay\0")
    st += u32(FDT_END_NODE)

    # /soc/timer（SP804）
    st += node_open(b"timer@0a000000\0")
    st += prop("compatible", b"arm,sp804\0arm,primecell\0")
    st += prop("reg", u32(0x0A000000) + u32(0x1000))
    st += prop("interrupts", u32(0) + u32(4) + u32(4))  # IRQ 36
    st += prop("clocks", u32(2))           # phandle 2 = /soc/clock24m（r20：原误引 clock-frequency 值 24000000）
    st += prop("clock-names", b"apb_pclk\0")
    st += u32(FDT_END_NODE)

    # /soc/clock24m（fixed-clock，SP804 的 clock provider）
    st += node_open(b"clock24m\0")
    st += prop("compatible", b"fixed-clock\0")
    st += prop("#clock-cells", u32(0))
    st += prop("clock-frequency", u32(24000000))
    st += prop("phandle", u32(2))
    st += u32(FDT_END_NODE)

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
    st += u32(FDT_END_NODE)

    # /soc/intc（GICv2）
    st += node_open(b"intc@08000000\0")
    st += prop("compatible", b"arm,gic-400\0arm,cortex-a15-gic\0")
    st += prop("reg", u32(0x08000000) + u32(0x1000) + u32(0x08010000) + u32(0x100))
    st += prop("interrupt-controller", b"")
    st += prop("#interrupt-cells", u32(3))
    st += prop("#address-cells", u32(0))
    st += prop("phandle", u32(1))          # r20：根节点 interrupt-parent=1 的引用目标（原缺失）
    st += u32(FDT_END_NODE)

    st += u32(FDT_END_NODE)   # /soc
    st += u32(FDT_END_NODE)   # /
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

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", default="build/board.dtb")
    ap.add_argument("--mem-mb", type=int, default=64)
    ap.add_argument("--bootargs", default="console=ttyAMA0 earlycon=pl011,mmio,0x09000000 random.trust_cpu=on random.trust_bootloader=on norandmaps")
    a = ap.parse_args()
    blob = build(a.mem_mb * 1024 * 1024, a.bootargs)
    with open(a.o, "wb") as f:
        f.write(blob)
    print(f"DTB {a.o}: {len(blob)} bytes (mem={a.mem_mb}MB)")

if __name__ == "__main__":
    main()
