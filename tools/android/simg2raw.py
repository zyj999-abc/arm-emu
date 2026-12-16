#!/usr/bin/env python3
"""simg2raw.py — Android sparse image（system.img/vendor.img）转 raw ext4

依据 Android sparse 格式（system/core/libSparse/sparse_format.h）：
  sparse_header (28B, LE):
    magic 0xED26FF3A | major=1 minor<=2 | file_hdr_sz | chunk_hdr_sz |
    block_size(u32, 4 的倍数) | total_blocks | total_chunks | image_checksum
  chunk_header (12B, LE): type(u16) | reserved(u16) | chunk_sz(u32, 块数) |
                          total_sz(u32, 本 chunk 数据字节数)
  chunk types: RAW=0xCAC1 | FILL=0xCAC2 | DONATE=0xCAC3 | SPARSE=0xCAC4 |
               SKIP/CRC32? 未使用类型按 0 处理。
  RAW:  紧跟 chunk_sz*block_size 字节原始数据
  FILL: 紧跟 4 字节填充图案，展开为 chunk_sz*block_size
其它类型：输出全零（DONATE 语义为忽略；本机只读提取，不做 donate 语义）。

用法: simg2raw.py <in.img> <out.img> [--verify-size]
"""
from __future__ import annotations

import argparse
import struct
import sys

SPARSE_MAGIC = 0xED26FF3A
CHUNK_RAW = 0xCAC1
CHUNK_FILL = 0xCAC2
CHUNK_DONATE = 0xCAC3
CHUNK_SPARSE = 0xCAC4


def is_sparse(data: bytes) -> bool:
    return len(data) >= 28 and struct.unpack_from("<I", data, 0)[0] == SPARSE_MAGIC


def simg2raw(data: bytes) -> bytes:
    if not is_sparse(data):
        return data
    magic, major, minor, file_hdr_sz, chunk_hdr_sz, block_size, total_blocks, total_chunks, _crc = \
        struct.unpack_from("<IHHIIIIII", data, 0)
    if major != 1 or file_hdr_sz < 28 or chunk_hdr_sz < 12 or block_size == 0:
        raise ValueError("不支持的 sparse 头: major=%d file_hdr_sz=%d chunk_hdr_sz=%d block=%d"
                         % (major, file_hdr_sz, chunk_hdr_sz, block_size))
    out = bytearray()
    off = file_hdr_sz
    nchunks = 0
    while off + chunk_hdr_sz <= len(data) and nchunks < total_chunks:
        ctype, _res, chunk_blocks, total_sz = struct.unpack_from("<HHII", data, off)
        off += chunk_hdr_sz
        need = chunk_blocks * block_size
        if ctype == CHUNK_RAW:
            payload = data[off:off + need]
            if len(payload) != need:
                raise ValueError("RAW chunk 截断: 期望 %d 实得 %d" % (need, len(payload)))
            out += payload
            off += total_sz
        elif ctype == CHUNK_FILL:
            if total_sz < 4:
                raise ValueError("FILL chunk 数据不足 4 字节")
            pat = data[off:off + 4]
            out += pat * (need // 4)
            off += total_sz
        elif ctype in (CHUNK_DONATE, CHUNK_SPARSE):
            # 这些 chunk 表示洞；输出零块
            out += b"\0" * need
            off += total_sz
        else:
            # 未知类型（如 CRC32 chunk）：跳过其 total_sz，不产数据
            sys.stderr.write("警告: 未知 sparse chunk 类型 0x%04X，跳过 %d 字节\n" % (ctype, total_sz))
            off += total_sz
        nchunks += 1
    if len(out) < total_blocks * block_size:
        out += b"\0" * (total_blocks * block_size - len(out))
    return bytes(out[:total_blocks * block_size])


def main(argv=None):
    ap = argparse.ArgumentParser(description="Android sparse image -> raw image")
    ap.add_argument("input")
    ap.add_argument("output")
    ap.add_argument("--verify-size", action="store_true")
    args = ap.parse_args(argv)
    with open(args.input, "rb") as f:
        data = f.read()
    raw = simg2raw(data)
    with open(args.output, "wb") as f:
        f.write(raw)
    print("%s: %d bytes -> %s: %d bytes (sparse=%s)"
          % (args.input, len(data), args.output, len(raw), is_sparse(data)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
