#!/usr/bin/env python3
"""crypto_qemu.py — qemu-aarch64-static 金标执行器（波27 加密扩展）

用本机 clang 生成的裸指令字（不经汇编器也可）拼出最小 AArch64 程序，
包装成单段 ET_EXEC ELF 后交给 qemu-aarch64-static 8.2.2 user-mode 执行，
以 guest `write(1, ...)` 取回向量寄存器结果，作为 ARMv8 加密扩展
（AESE/AESD/AESMC/AESIMC、SHA1*、SHA256*）的第三方金标准。

与 Unicorn 的区别：实测 unicorn 2.1.4 对该族抛 UC_ERR_EXCEPTION（不支持），
故加密指令只能以 QEMU 为金标准；QEMU 语义取自其 crypto_helper.c
（CRYPTO_STATE words[] 小端 lane 序），并由 FIPS-197 / FIPS-180 组合 KAT 复核。

二进制查找顺序：$ARMEMU_QEMU → tools/assets/qemu-aarch64-static
→ build/w27/qemu/usr/bin/... → /tmp/qemu-deb/usr/bin/... → PATH。
缺失时调用方应 skip 并对账说明（不得伪造通过）。

用法（模块）：
    from crypto_qemu import find_qemu, run_cases
    q = find_qemu()
    out = run_cases(q, [Case(words=[...], vd=..., vn=..., vm=...)])
"""
import os
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))

BASE = 0x400000
DATA = 0x800000
OUT = 0x820000
# ELF 头(64) + PHDR(56) = 120，代码紧随其后；e_entry 指向该处
ENTRY = BASE + 120

QEMU_CANDIDATES = [
    os.environ.get("ARMEMU_QEMU", ""),
    os.path.join(ROOT, "tools", "assets", "qemu-aarch64-static"),
    os.path.join(ROOT, "build", "w27", "qemu", "usr", "bin", "qemu-aarch64-static"),
    "/tmp/qemu-deb/usr/bin/qemu-aarch64-static",
    "qemu-aarch64-static",
]


def find_qemu():
    for p in QEMU_CANDIDATES:
        if not p:
            continue
        if os.path.sep not in p:
            from shutil import which
            p = which(p)
            if not p:
                continue
        if os.path.isfile(p) and os.access(p, os.X_OK):
            return p
    return None


# ---------------------------------------------------------------- 编码
def enc_movz(rd, imm):
    return 0xD2800000 | ((imm & 0xFFFF) << 5) | rd


def enc_movk(rd, imm, hw):
    return 0xF2800000 | (hw << 21) | ((imm & 0xFFFF) << 5) | rd


def enc_set_reg(x, val):
    ws = []
    for i in range(4):
        part = (val >> (16 * i)) & 0xFFFF
        if i == 0:
            ws.append(enc_movz(x, part))
        elif part:
            ws.append(enc_movk(x, part, i))
    return ws or [enc_movz(x, 0)]


def enc_ldr_q(rt, rn, off):
    assert off % 16 == 0
    return 0x3DC00000 | ((off // 16) << 10) | (rn << 5) | rt


def enc_str_q(rt, rn, off):
    assert off % 16 == 0
    return 0x3D800000 | ((off // 16) << 10) | (rn << 5) | rt


def enc_svc():
    return 0xD4000001


class Case:
    """一条用例：words 为待执行指令字序列；vd/vn/vm 为执行前向量初值。"""

    def __init__(self, words, vd=b"\x00" * 16, vn=b"\x00" * 16, vm=b"\x00" * 16):
        self.words = list(words)
        self.vd = bytes(vd)
        self.vn = bytes(vn)
        self.vm = bytes(vm)


def _elf(code_words, data_bytes, out_len):
    ehdr = struct.pack(
        "<4sBBBBB7xHHIQQQIHHHHHH",
        b"\x7fELF", 2, 1, 1, 0, 0,
        2, 183, 1, ENTRY, 64, 0, 0, 64, 56, 1, 0, 0, 0,
    )
    memsz = OUT + out_len + 0x1000 - BASE
    phdr = struct.pack("<IIQQQQQQ", 1, 7, 0, BASE, BASE,
                       0x1000, memsz, 0x1000)
    blob = ehdr + phdr + b"".join(struct.pack("<I", w) for w in code_words)
    assert len(blob) <= 0x1000, "代码超过一页"
    blob += b"\x00" * (-len(blob) % 0x1000)
    blob += b"\x00" * (DATA - BASE - len(blob))
    blob += data_bytes
    return blob


def run_cases(qemu, cases, timeout=60, cpu=None):
    """执行全部用例，返回 OUT 处 32*n 字节（每例 Vd||Vn）。"""
    n = len(cases)
    if n == 0:
        return b""
    code = []
    for i, c in enumerate(cases):
        daddr = DATA + 48 * i
        oaddr = OUT + 32 * i
        code += enc_set_reg(3, daddr)
        code += enc_set_reg(4, oaddr)
        code += [enc_ldr_q(0, 3, 0), enc_ldr_q(1, 3, 16), enc_ldr_q(2, 3, 32)]
        code += c.words                     # rd=0, rn=1, rm=2
        code += [enc_str_q(0, 4, 0), enc_str_q(1, 4, 16)]
    out_len = 32 * n
    code += enc_set_reg(0, 1) + enc_set_reg(3, OUT) + enc_set_reg(4, out_len)
    code += enc_set_reg(8, 64) + [enc_svc()]
    code += enc_set_reg(0, 0) + enc_set_reg(8, 93) + [enc_svc()]
    data = b"".join(c.vd + c.vn + c.vm for c in cases)
    elf = _elf(code, data, out_len)
    tmpd = os.path.join(ROOT, "build", "w27")
    os.makedirs(tmpd, exist_ok=True)
    elfp = os.path.join(tmpd, "qemu_case.elf")
    with open(elfp, "wb") as f:
        f.write(elf)
    cmd = [qemu]
    if cpu:
        cmd += ["-cpu", cpu]
    cmd += [elfp]
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       timeout=timeout)
    if r.returncode != 0:
        raise RuntimeError("qemu rc=%d err=%r" % (r.returncode, r.stderr[:300]))
    got = r.stdout
    if len(got) != out_len:
        raise RuntimeError("qemu 输出长度 %d != %d（截断/异常）" % (len(got), out_len))
    return got


def enc_crypto(name, rd, rn, rm=None):
    """按 clang/GNU as -march=armv8-a+crypto 基准生成编码（供对拍构造指令字）。"""
    tbl = {
        "aese": (0x4E284800, True), "aesd": (0x4E285800, True),
        "aesmc": (0x4E286800, True), "aesimc": (0x4E287800, True),
        "sha1c": (0x5E000000, False), "sha1p": (0x5E001000, False),
        "sha1m": (0x5E002000, False), "sha1su0": (0x5E003000, False),
        "sha256h": (0x5E004000, False), "sha256h2": (0x5E005000, False),
        "sha256su1": (0x5E006000, False),
        "sha1h": (0x5E280800, True), "sha1su1": (0x5E281800, True),
        "sha256su0": (0x5E282800, True),
    }[name]
    base, two = tbl
    if two:
        return base | (rn << 5) | rd
    return base | ((rm or 0) << 16) | (rn << 5) | rd


if __name__ == "__main__":
    q = find_qemu()
    print("qemu:", q or "NOT FOUND")
    if not q:
        sys.exit(1)
    c = Case([enc_crypto("aese", 0, 1)],
             vd=bytes(range(16)), vn=bytes([0xFF] * 16))
    out = run_cases(q, [c])
    print("aese(vd,vn) =", out[:16].hex(), "vn(不变)=", out[16:].hex())
