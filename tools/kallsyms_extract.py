#!/usr/bin/env python3
"""kallsyms_extract.py — 从 ARM64 Image 内嵌 kallsyms 表还原 System.map。

适用 CONFIG_KALLSYMS=y + CONFIG_KALLSYMS_ALL=y + CONFIG_KALLSYMS_BASE_RELATIVE=y
（Android/GKI 常见组合）。Image 无 ELF symtab，但 .rodata 内嵌：
  offsets(u32*N) | relative_base(u64) | num_syms(u32) |
  names(ULEB 压缩流) | markers(u32*ceil(N/256)) |
  token_table(256 个 asciz) | token_index(u16*256)

策略：先由 relative_base 高地址特征定位 offsets/num_syms；结构解析 names
（无需 token 即可得到 names_len）；再在其后锚定搜索 token_index/token_table。

用法: python3 tools/kallsyms_extract.py <kernel Image> [out.map]
"""
import sys
import numpy as np


def fail(msg):
    print("error:", msg, file=sys.stderr)
    sys.exit(2)


def align8(x):
    return (x + 7) & ~7


def struct_names_len(d, pos, nsyms):
    """顺序解析 nsyms 个符号（长度+负载），返回名字段结束位置。"""
    start = pos
    for _ in range(nsyms):
        b0 = d[pos]
        pos += 1
        ln = b0
        if b0 & 0x80:
            b1 = d[pos]
            pos += 1
            ln = (b0 & 0x7F) | ((b1 & 0x7F) << 7)
        pos += ln
        if ln == 0 or pos > len(d):
            return None
    return pos


def decompress(d, base, markers, nsyms, toks):
    out = []
    pos = base
    mi = 0
    for i in range(nsyms):
        if (i & 0xFF) == 0:
            pos = base + int(markers[mi])
            mi += 1
        b0 = d[pos]
        pos += 1
        ln = b0
        if b0 & 0x80:
            b1 = d[pos]
            pos += 1
            ln = (b0 & 0x7F) | ((b1 & 0x7F) << 7)
        payload = d[pos:pos + ln]
        if len(payload) != ln:
            return None, 0
        pos += ln
        out.append("".join(toks[c] for c in payload))
    return out, pos


def find_token_index_anchored(d, lo, hi):
    """在 [lo,hi) 中寻找合法的 token_index 数组并解析 token_table。"""
    arr16 = np.frombuffer(d, dtype="<u2")
    start = align8(lo)
    for p in range(start, min(hi, len(d) - 512), 8):
        idx = arr16[p // 2:p // 2 + 256]
        if idx[0] != 0 or idx[255] == 0 or idx[255] >= 0x20000:
            continue
        if np.diff(idx.astype(np.int64)).min() < 0:
            continue
        last_off = int(idx[255])
        # token_table 起始未知：在 [p-last_off-1024, p-last_off] 内暴力搜索，
        # 由 255 个「token 末尾必须是 NUL」的强约束唯一确定。
        lo_s = max(0, p - last_off - 1024)
        for tok_start in range(lo_s, p - last_off + 1):
            ok = True
            for i in range(255):
                j = tok_start + int(idx[i + 1]) - 1
                if j < 0 or j >= len(d) or d[j] != 0:
                    ok = False
                    break
            if not ok:
                continue
            s255 = tok_start + last_off
            q = s255
            while q < p and d[q] != 0:
                q += 1
            if q >= p:
                continue
            toks = []
            for i in range(256):
                s = tok_start + int(idx[i])
                e = (tok_start + int(idx[i + 1]) - 1) if i < 255 else q
                t = d[s:e]
                if not t or any(c < 32 or c > 126 for c in t):
                    ok = False
                    break
                toks.append(t.decode("ascii"))
            if ok:
                return tok_start, toks
    return None


def main():
    if len(sys.argv) < 2:
        fail("usage: kallsyms_extract.py <Image> [out.map]")
    path = sys.argv[1]
    outp = sys.argv[2] if len(sys.argv) > 2 else None
    d = open(path, "rb").read()
    n = len(d)
    arr64 = np.frombuffer(d, dtype="<u8")
    arr32 = np.frombuffer(d, dtype="<u4")

    cand = np.where((arr64 >= 0xFFFF000000000000))[0]
    print(f"relbase candidates={len(cand)}", file=sys.stderr)
    for ci in cand:
        r = int(ci) * 8
        if r + 12 > n:
            continue
        N = int.from_bytes(d[r + 8:r + 12], "little")
        if not (2000 <= N <= 600000):
            continue
        os_start = r - 4 * N
        if os_start < 0:
            continue
        offs = arr32[os_start // 4:os_start // 4 + N]
        if offs[0] != 0 or offs[-1] >= 0x80000000:
            continue
        if np.diff(offs.astype(np.int64)).min() < 0:
            continue
        relbase = int.from_bytes(d[r:r + 8], "little")
        names_start = align8(r + 12)
        names_end = struct_names_len(d, names_start, N)
        if names_end is None:
            continue
        M = (N + 255) // 256
        markers_start = align8(names_end)   # markers 标签前 ALGN
        markers = arr32[markers_start // 4:markers_start // 4 + M]
        if len(markers) != M or markers[0] != 0:
            continue
        if np.diff(markers.astype(np.int64)).min() < 0:
            continue
        if markers[-1] > markers_start - names_start:
            continue
        # token_index 紧随 token_table，token_table 又紧随 markers（ALGN）
        ti = find_token_index_anchored(d, markers_start + 4 * M,
                                      markers_start + 4 * M + 0x20000)
        if not ti:
            continue
        tok_start, toks = ti
        if tok_start < markers_start + 4 * M \
                or tok_start - markers_start > 0x20000:
            continue
        names, end = decompress(d, names_start, markers, N, toks)
        if names is None or end != names_end or len(names) != N:
            continue
        syms = [(relbase + int(o), nm) for o, nm in zip(offs, names)]
        out = outp or (path + ".map")
        with open(out, "w") as f:
            for a, nm in syms:
                f.write(f"{a:016x} {nm}\n")
        print(f"OK N={N} relbase={hex(relbase)} offsets@{hex(os_start)} "
              f"names={hex(names_start)}..{hex(names_end)} "
              f"tokens@{hex(tok_start)} -> {out}", file=sys.stderr)
        return 0
    fail("no valid kallsyms layout")


if __name__ == "__main__":
    sys.exit(main() or 0)
