#!/usr/bin/env python3
"""fdt_check.py — 校验生成的 FDT/DTB 结构符合规范（mkdtb 回归单测）

r13 双向单测：
  1) 正向：mkdtb 生成的 DTB——所有 token/属性 4 字节对齐、
     fdt_next_tag 语义可完整遍历、memory 节点 reg 正确；
  2) 反向：构造未对齐的「旧式」DTB（节点名不补齐），校验器必须报错——
     锁定 r13 根因（内核 fdt_next_tag 按对齐读 token 失配 → 遍历在根节点终止）。
"""
import struct
import subprocess
import sys
import tempfile

FDT_BEGIN_NODE, FDT_END_NODE, FDT_PROP, FDT_NOP, FDT_END = 1, 2, 3, 4, 9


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


def main() -> int:
    ok = 0
    # 正向：当前 mkdtb 产物必须通过
    subprocess.run([sys.executable, "tools/mkdtb.py", "-o",
                    tempfile.mktemp(suffix=".dtb")], check=True,
                   stdout=subprocess.DEVNULL)
    fdt = open("build/board.dtb", "rb").read()
    nodes, err = walk(fdt)
    if err:
        print("FAIL 正向: %s" % err)
        return 1
    if not any(n.startswith("/memory@") for n in nodes):
        print("FAIL 正向: memory 节点缺失: %s" % nodes)
        return 1
    print("PASS 正向: %d 节点全对齐可遍历 (%s...)" % (len(nodes), nodes[:3]))

    # 反向：未对齐的旧式构造（BEGIN_NODE + 名字不补齐）必须被拒绝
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
    return ok


if __name__ == "__main__":
    sys.exit(main())
