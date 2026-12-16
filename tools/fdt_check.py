#!/usr/bin/env python3
"""fdt_check.py — 校验生成的 FDT/DTB 结构符合规范（mkdtb 回归单测）

r13 双向单测：
  1) 正向：mkdtb 生成的 DTB——所有 token/属性 4 字节对齐、
     fdt_next_tag 语义可完整遍历、memory 节点 reg 正确；
  2) 反向：构造未对齐的「旧式」DTB（节点名不补齐），校验器必须报错。

波9 DEV-01/03/05 扩展：正向断言新节点（多 memory 预留接口下的主 memory、
reserved-memory CMA/dma-buf、virtio-mmio slot0/1/2、framebuffer）与 SP804 迁址；
反向用例（reserved-memory 缺 #address-cells、virtio reg 长度非 0x200）必须报错。
"""
import os
import struct
import subprocess
import sys
import tempfile

FDT_BEGIN_NODE, FDT_END_NODE, FDT_PROP, FDT_NOP, FDT_END = 1, 2, 3, 4, 9


class FdtError(Exception):
    pass


def _u32(v):
    return struct.pack(">I", v & 0xFFFFFFFF)


def _align(buf):
    return buf + b"\0" * ((4 - len(buf) % 4) % 4)


def walk(fdt: bytes):
    """按内核 fdt_next_tag 的对齐语义遍历结构区，返回 (节点路径列表, 错误)。"""
    totalsize, off_struct, off_strings = struct.unpack(">III", fdt[4:16])
    if fdt[:4] != b"\xd0\x0d\xfe\xed":
        return [], "magic 错"
    p, nodes, path = off_struct, [], []
    depth = 0
    while True:
        if p % 4:
            return [], "token 未对齐 @struct+%d" % (p - off_struct)
        tok = struct.unpack(">I", fdt[p:p + 4])[0]
        p += 4
        if tok == FDT_BEGIN_NODE:
            end = fdt.index(b"\0", p)
            name = fdt[p:end].decode(errors="replace")
            # 名字+NUL 按规范补齐到 4 字节：下一个 token 必须落回对齐位置
            p = (p + len(name) + 1 + 3) & ~3
            depth += 1
            path.append(name)
            nodes.append("/" + "/".join(x for x in path if x))
        elif tok == FDT_END_NODE:
            if path:
                path.pop()
                depth -= 1
            if depth == 0:
                break
        elif tok == FDT_PROP:
            val_len, _nameoff = struct.unpack(">II", fdt[p:p + 8])
            p += 8
            p += (val_len + 3) & ~3   # 值按 4 字节补齐后指向下一 token
        elif tok == FDT_NOP:
            continue
        else:
            return [], "非法 token %d @struct+%d" % (tok, p - off_struct - 4)
    return nodes, None


def parse(fdt: bytes):
    """完整解析为树：{name, props{name:bytes}, children[]}；错位/坏 token 抛 FdtError。"""
    if fdt[:4] != b"\xd0\x0d\xfe\xed":
        raise FdtError("magic 错")
    totalsize, off_struct, off_strings = struct.unpack(">III", fdt[4:16])
    strings = fdt[off_strings:totalsize]
    root = {"name": "", "props": {}, "children": []}
    stack = [root]
    p = off_struct
    while p + 4 <= totalsize:
        if p % 4:
            raise FdtError("token 未对齐 @%#x" % p)
        tok = struct.unpack(">I", fdt[p:p + 4])[0]
        p += 4
        if tok == FDT_BEGIN_NODE:
            end = fdt.index(b"\0", p)
            name = fdt[p:end].decode(errors="replace")
            p = (p + len(name) + 1 + 3) & ~3
            node = {"name": name, "props": {}, "children": []}
            stack[-1]["children"].append(node)
            stack.append(node)
        elif tok == FDT_END_NODE:
            if len(stack) == 1:
                raise FdtError("END_NODE 多余")
            stack.pop()
        elif tok == FDT_PROP:
            vlen, nameoff = struct.unpack(">II", fdt[p:p + 8])
            p += 8
            s = strings[nameoff:]
            nm = s[:s.index(b"\0")].decode(errors="replace")
            stack[-1]["props"][nm] = fdt[p:p + vlen]
            p = (p + vlen + 3) & ~3
        elif tok == FDT_NOP:
            continue
        elif tok == FDT_END:
            break
        else:
            raise FdtError("非法 token %d @%#x" % (tok, p - 4))
    if len(stack) != 1:
        raise FdtError("节点未闭合")
    return root


def _find(node, pred, out):
    if pred(node["name"]):
        out.append(node)
    for c in node["children"]:
        _find(c, pred, out)
    return out


def _named(root, name):
    """按精确节点名收集（节点名不含路径分隔符）。"""
    return _find(root, lambda n: n == name, [])


def _p32(b, i=0):
    return struct.unpack(">I", b[i:i + 4])[0]


def _p64(b):
    return (_p32(b, 0) << 32) | _p32(b, 4)


def validate_semantics(root, mem_mb: int) -> None:
    """波9 设备面语义断言；任何一项不满足抛 FdtError（反向用例依赖它报错）。"""
    # 主 memory：1GiB @0x4000_0000
    mem = _named(root, "memory@40000000")
    if len(mem) != 1:
        raise FdtError("缺 /memory@40000000")
    reg = mem[0]["props"].get("reg")
    if not reg or len(reg) != 16:
        raise FdtError("memory reg 非 2×u64")
    if _p64(reg) != 0x40000000 or _p64(reg[8:]) != mem_mb * 1024 * 1024:
        raise FdtError("memory reg=%#x+%#x 不等于声明值" % (_p64(reg), _p64(reg[8:])))

    # reserved-memory：CMA + dma-buf heap
    rm = _named(root, "reserved-memory")
    if len(rm) != 1:
        raise FdtError("缺 /reserved-memory")
    rm = rm[0]
    if "#address-cells" not in rm["props"]:
        raise FdtError("reserved-memory 缺 #address-cells")
    if _p32(rm["props"]["#address-cells"]) != 2 or _p32(rm["props"].get("#size-cells", b"\0\0\0\0")) != 2:
        raise FdtError("reserved-memory #address-cells/#size-cells 应为 2/2")
    cm = _named(rm, "cma@60000000")
    dh = _named(rm, "dma-buf-heap@70000000")
    if len(cm) != 1 or len(dh) != 1:
        raise FdtError("reserved-memory 子节点 cma/dma-buf-heap 缺失")
    for nd, base in ((cm[0], 0x60000000), (dh[0], 0x70000000)):
        if "reusable" not in nd["props"]:
            raise FdtError("%s 缺 reusable" % nd["name"])
        r = nd["props"].get("reg")
        if not r or _p64(r) != base or _p64(r[8:]) != 0x10000000:
            raise FdtError("%s reg 不等于 %#x+0x10000000" % (nd["name"], base))
    # virtio-mmio slot0/1/2：reg 0x200、hwirq=SPI16+n、dma-coherent
    vs = _find(root, lambda n: n.startswith("virtio-"), [])
    if len(vs) != 3:
        raise FdtError("virtio 节点数 %d != 3" % len(vs))
    for label, i in (("net", 0), ("blk", 1), ("console", 2)):
        found = [v for v in vs if v["name"] == "virtio-%s@%08x" % (
            label, 0x0A000000 + i * 0x200)]
        if len(found) != 1:
            raise FdtError("缺 virtio-%s @%#x" % (label, 0x0A000000 + i * 0x200))
        v = found[0]
        r = v["props"].get("reg")
        if not r or len(r) != 8:
            raise FdtError("%s reg 长度 %s 非 8（cells1）" % (v["name"], len(r) if r else None))
        addr, size = _p32(r), _p32(r, 4)
        if addr != 0x0A000000 + i * 0x200 or size != 0x200:
            raise FdtError("%s reg=%#x+%#x 应=%#x+0x200" % (
                v["name"], addr, size, 0x0A000000 + i * 0x200))
        if "dma-coherent" not in v["props"]:
            raise FdtError("%s 缺 dma-coherent" % v["name"])
        ir = v["props"].get("interrupts")
        if not ir or len(ir) != 12 or _p32(ir) != 0 or _p32(ir, 4) != 16 + i or _p32(ir, 8) != 4:
            raise FdtError("%s interrupts hwirq 应=%d（SPI）" % (v["name"], 16 + i))
    # 32 槽 virtio 区与 SP804/fb 不得重叠（SP804@0x0A004000、fb@0x0A005000）
    if not (0x0A000000 + 32 * 0x200 <= 0x0A004000):
        raise FdtError("VIRT_MMIO 32 槽区与 SP804 重叠")
    # fb 扫描区：no-map 预留（否则 simplefb request_mem_region 撞 System RAM）。
    # 位置 0x5F00_0000：必须避开 CMA 0x6000_0000..0x6FFF_FFFF，否则
    # early_init_dt_reserve_memory 报 OVERLAP DETECTED（实测）。
    rms = _named(rm, "framebuffer@5f000000")
    if len(rms) != 1:
        raise FdtError("reserved-memory 缺 framebuffer@5f000000")
    if "no-map" not in rms[0]["props"]:
        raise FdtError("framebuffer@5f000000 缺 no-map")
    rr = rms[0]["props"].get("reg")
    if not rr or _p64(rr) != 0x5F000000 or _p64(rr[8:]) != 0x708000:
        raise FdtError("framebuffer@5f000000 reg 应为 0x5f000000+0x708000")


    # framebuffer：寄存器窗 + 扫描区
    fbs = _named(root, "framebuffer@0a005000")
    if len(fbs) != 1:
        raise FdtError("缺 /framebuffer@0a005000")
    fr = fbs[0]["props"].get("reg")
    if not fr or len(fr) != 16:
        raise FdtError("framebuffer reg 非两组 cells1")
    want = (0x0A005000, 0x40, 0x5F000000, 0x708000)
    got = tuple(_p32(fr, 4 * i) for i in range(4))
    if got != want:
        raise FdtError("framebuffer reg=%s 应为 %s" % (
            ",".join("%#x" % x for x in got), ",".join("%#x" % x for x in want)))
    if _p32(fbs[0]["props"].get("width", b"")) != 1280 or \
       _p32(fbs[0]["props"].get("height", b"")) != 720:
        raise FdtError("framebuffer width/height 应为 1280x720")
    if b"armemu,framebuffer" not in fbs[0]["props"].get("compatible", b""):
        raise FdtError("framebuffer compatible 应为 armemu,framebuffer")

    # simple-framebuffer@6f000000：simpledrm 专用，reg[0] 必须是扫描区
    sfs = _named(root, "simple-framebuffer@5f000000")
    if len(sfs) != 1:
        raise FdtError("缺 /soc/simple-framebuffer@5f000000（simpledrm 节点）")
    sr = sfs[0]["props"].get("reg")
    if not sr or len(sr) != 8 or _p32(sr) != 0x5F000000 or _p32(sr, 4) != 0x708000:
        raise FdtError("simple-framebuffer reg 应为 0x5f000000+0x708000")
    if _p32(sfs[0]["props"].get("stride", b"")) != 1280 * 4:
        raise FdtError("simple-framebuffer stride 应为 5120（驱动强制要求）")
    if sfs[0]["props"].get("format") != b"x8r8g8b8\0":
        raise FdtError("simple-framebuffer format 应为 x8r8g8b8")

    # SP804 迁址：存在 timer@0a004000，且不得残留 timer@0a000000
    t = _named(root, "timer@0a004000")
    if len(t) != 1:
        raise FdtError("缺 /soc/timer@0a004000（SP804 未迁址）")
    if _named(root, "timer@0a000000"):
        raise FdtError("旧 SP804 地址 0x0a000000 仍被声明")
    tr = t[0]["props"].get("reg")
    if not tr or _p32(tr) != 0x0A004000 or _p32(tr, 4) != 0x1000:
        raise FdtError("SP804 reg 应为 0x0a004000+0x1000")
    ti = t[0]["props"].get("interrupts")
    if not ti or _p32(ti, 4) != 4:
        raise FdtError("SP804 interrupts hwirq 应为 SPI4（IRQ36）")


def _mini_dtb(specs) -> bytes:
    """测试用最小 FDT 构造器：specs=[(path_tuple, {prop: bytes}), ...]"""
    strs = {}
    sbuf = bytearray()

    def soff(s):
        if s not in strs:
            strs[s] = len(sbuf)
            sbuf.extend(s.encode() + b"\0")
        return strs[s]

    st = bytearray()
    stack = []
    cur = []                          # 当前已展开的路径（含根，由 begin 维护）

    def begin(path):
        st.extend(_u32(FDT_BEGIN_NODE))
        nb = path.encode() + b"\0"
        st.extend(nb)
        st.extend(b"\0" * ((4 - len(nb) % 4) % 4))
        stack.append(path)
        cur.append(path)

    def write_props(node, props):
        for nm, val in props.items():
            st.extend(struct.pack(">II", FDT_PROP, len(val)) + _u32(soff(nm)))
            st.extend(val)
            st.extend(b"\0" * ((4 - len(val) % 4) % 4))

    begin("")
    for path, props in specs:
        parts = [p for p in path.split("/") if p]
        if not parts:                       # 根节点属性
            write_props({}, props)
            continue
        i = 0
        while i < len(cur) and i < len(parts) + 1 and \
                (i == 0 or cur[i] == parts[i - 1]):
            i += 1
        while len(stack) > i:
            st.extend(_u32(FDT_END_NODE)); stack.pop(); cur.pop()
        while len(cur) <= len(parts):
            begin(parts[len(cur) - 1])
        write_props(stack[-1], props)
    while stack:
        st.extend(_u32(FDT_END_NODE)); stack.pop()
    st.extend(_u32(FDT_END))
    st = bytearray(_align(bytes(st)))
    sb = _align(bytes(sbuf))
    struct_off = 40 + 16
    hdr = (struct.pack(">10I", 0xD00DFEED, struct_off + len(st) + len(sb),
                       struct_off, struct_off + len(st), 40, 17, 16, 0,
                       len(sb), len(st)))
    return hdr + b"\0" * 16 + bytes(st) + sb


def main() -> int:
    # 正向：mkdtb 产物必须通过结构与语义校验（自生成到临时文件，
    # 不依赖 build/board.dtb 是否为本轮产物；内存契约随 BOOT_MEM_MB）
    mem_mb = int(os.environ.get("BOOT_MEM_MB", "1024"))
    tmp = os.path.join(tempfile.gettempdir(), "armemu_fdt_check.dtb")
    subprocess.run([sys.executable, "tools/mkdtb.py", "-o", tmp,
                    "--mem-mb", str(mem_mb)], check=True,
                   stdout=subprocess.DEVNULL)
    fdt = open(tmp, "rb").read()
    nodes, err = walk(fdt)
    if err:
        print("FAIL 正向: %s" % err)
        return 1
    if not any(n.startswith("/memory@") for n in nodes):
        print("FAIL 正向: memory 节点缺失: %s" % nodes)
        return 1
    try:
        validate_semantics(parse(fdt), mem_mb)
    except FdtError as e:
        print("FAIL 正向语义: %s" % e)
        return 1
    print("PASS 正向: %d 节点全对齐可遍历；reserved-memory/virtio×3/fb/SP804@0a004000/simple-fb 语义齐备" % len(nodes))

    # 反向 1：未对齐的旧式构造必须被拒绝
    st = struct.pack(">I", FDT_BEGIN_NODE) + b"\0"          # 根名 1 字节不补齐
    st += struct.pack(">III", FDT_PROP, 12, 0) + b"armemu,virt\0"
    st += struct.pack(">II", FDT_END_NODE, FDT_END)
    strings = b"compatible\0"
    hdr = struct.pack(">10I", 0xD00DFEED, 40 + 16 + len(st) + len(strings),
                      56, 56 + len(st), 40, 17, 16, 0, len(strings), len(st))
    bad = hdr + b"\0" * 16 + st + strings
    _, err = walk(bad)
    if err is None:
        print("FAIL 反向: 未对齐 DTB 未被拒绝")
        return 1
    print("PASS 反向: 未对齐构造被拒绝 (%s)" % err)

    # 反向 2：reserved-memory 缺 #address-cells 必须报错（前置节点均合法，
    # 确保校验器确实走到 reserved-memory 分支）
    mem_reg = _u32(0) + _u32(0x40000000) + _u32(0) + _u32(1024 * 1024 * 1024)
    bad2 = _mini_dtb([
        ("/", {"#address-cells": _u32(2), "#size-cells": _u32(2)}),
        ("/memory@40000000", {"device_type": b"memory\0", "reg": mem_reg}),
        ("/reserved-memory", {"ranges": b""}),
    ])
    try:
        validate_semantics(parse(bad2), mem_mb)
        print("FAIL 反向: reserved-memory 缺 #address-cells 未报错")
        return 1
    except FdtError as e:
        if "#address-cells" not in str(e):
            print("FAIL 反向: 报错原因不符（%s）" % e)
            return 1
        print("PASS 反向: reserved-memory 缺 #address-cells 被拒绝")

    # 反向 3：virtio reg 长度非 0x200 必须报错
    bad3 = _mini_dtb([
        ("/", {"#address-cells": _u32(2), "#size-cells": _u32(2)}),
        ("/memory@40000000", {"device_type": b"memory\0", "reg": mem_reg}),
        ("/reserved-memory", {"#address-cells": _u32(2), "#size-cells": _u32(2),
                               "ranges": b""}),
        ("/reserved-memory/cma@60000000", {"compatible": b"shared-dma-pool\0",
                                           "reusable": b"",
                                           "reg": _u32(0) + _u32(0x60000000)
                                                  + _u32(0) + _u32(0x10000000)}),
        ("/reserved-memory/dma-buf-heap@70000000", {"compatible": b"shared-dma-pool\0",
                                                    "reusable": b"",
                                                    "reg": _u32(0) + _u32(0x70000000)
                                                           + _u32(0) + _u32(0x10000000)}),
        ("/soc", {"#address-cells": _u32(1), "#size-cells": _u32(1)}),
        # 三槽齐备，仅 net 的 reg 长度错误（0x100）——确保校验器走到 reg 断言
        ("/soc/virtio-net@0a000000", {
            "compatible": b"virtio,mmio\0",
            "reg": _u32(0x0A000000) + _u32(0x100),
            "interrupts": _u32(0) + _u32(16) + _u32(4),
            "dma-coherent": b"",
        }),
        ("/soc/virtio-blk@0a000200", {
            "compatible": b"virtio,mmio\0",
            "reg": _u32(0x0A000200) + _u32(0x200),
            "interrupts": _u32(0) + _u32(17) + _u32(4),
            "dma-coherent": b"",
        }),
        ("/soc/virtio-console@0a000400", {
            "compatible": b"virtio,mmio\0",
            "reg": _u32(0x0A000400) + _u32(0x200),
            "interrupts": _u32(0) + _u32(18) + _u32(4),
            "dma-coherent": b"",
        }),
    ])
    try:
        validate_semantics(parse(bad3), mem_mb)
        print("FAIL 反向: virtio reg 长度非 0x200 未报错")
        return 1
    except FdtError as e:
        if "reg" not in str(e):
            print("FAIL 反向: 报错原因不符（%s）" % e)
            return 1
        print("PASS 反向: virtio reg 长度非 0x200 被拒绝")
    return 0


if __name__ == "__main__":
    sys.exit(main())
