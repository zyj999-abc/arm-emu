#!/usr/bin/env python3
"""在 libarmemu 上直接运行从 GSI libcrypto.so 提取的 BoringSSL CE 压缩函数：
  sha1   @0x138c40（常量 0x38600）
  sha256 @0x139c80（常量 0x386c0）
对拍 hashlib。用途：隔离验证波27 AES/SHA 指令语义（不经过 Android 启动）。"""
import ctypes, hashlib, struct, sys

LIB = 'build/libarmemu.so'
SO = 'build/w27/libcrypto.so'

CODE = 0x300000
STATE = 0x400000
DATA = 0x400100
STACK = 0x500000
HALT = 0x302000


def run(kind, msg):
    d = open(SO, 'rb').read()
    if kind == 'sha1':
        func = d[0x138C40:0x138E0C]
        const = d[0x38600:0x38600 + 0x40]
        page_off, c_off = 0x100000, 0x600
        st = [0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0]
        nwords, nlen = 5, 20
        hf = hashlib.sha1
    else:
        func = d[0x139C80:0x139E70]
        const = d[0x386C0:0x386C0 + 0x100]
        page_off, c_off = 0x101000, 0x6C0
        st = [0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A,
              0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19]
        nwords, nlen = 8, 32
        hf = hashlib.sha256
    func_addr = CODE + 0x1000
    const_addr = ((func_addr & ~0xFFF) - page_off) + c_off
    padlen = (55 - len(msg) % 64) % 64
    full = msg + b'\x80' + b'\x00' * padlen + (len(msg) * 8).to_bytes(8, 'big')
    nblk = len(full) // 64
    block = full
    lib = ctypes.CDLL(LIB)
    lib.emu64_new.restype = ctypes.c_void_p
    lib.emu64_new.argtypes = [ctypes.c_size_t]
    lib.emu64_mem.restype = ctypes.POINTER(ctypes.c_uint8)
    lib.emu64_mem.argtypes = [ctypes.c_void_p]
    lib.emu64_set_reg.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_uint64]
    lib.emu64_set_sp.restype = None
    lib.emu64_set_sp.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.emu64_run.restype = ctypes.c_int
    lib.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64]
    lib.emu64_last_error.restype = ctypes.c_int
    lib.emu64_last_error.argtypes = [ctypes.c_void_p]
    e = lib.emu64_new(1 << 23)
    addr = ctypes.cast(lib.emu64_mem(e), ctypes.c_void_p).value
    ctypes.memmove(addr + func_addr, func, len(func))
    ctypes.memmove(addr + const_addr, const, len(const))
    ctypes.memmove(addr + STATE, struct.pack('<%dI' % nwords, *st), nlen)
    ctypes.memmove(addr + DATA, block, len(block))
    halt = [(0xD2800000).to_bytes(4, 'little'),
            (0xD2800000 | (93 << 5) | 8).to_bytes(4, 'little'),
            (0xD4000001).to_bytes(4, 'little')]
    ctypes.memmove(addr + HALT, b''.join(halt), 12)
    tramp = [(0xAA0103E0).to_bytes(4, 'little'),
             (0xAA0303E1).to_bytes(4, 'little'),
             (0x14000000 | (((func_addr - (CODE + 8)) // 4) & 0x3FFFFFF)).to_bytes(4, 'little')]
    ctypes.memmove(addr + CODE, b''.join(tramp), 12)
    lib.emu64_set_reg(e, 1, STATE)
    lib.emu64_set_reg(e, 2, nblk)
    lib.emu64_set_reg(e, 3, DATA)
    lib.emu64_set_reg(e, 30, HALT)
    lib.emu64_set_sp(e, STACK)
    rc = lib.emu64_run(e, CODE, 200000)
    out = bytes(ctypes.string_at(addr + STATE, nlen))
    vals = struct.unpack('<%dI' % nwords, out)
    got = b''.join(struct.pack('>I', x) for x in vals)
    exp = hf(msg).digest()
    print("[%s] rc=%d err=%d" % (kind, rc, lib.emu64_last_error(e)))
    print("  got", got.hex())
    print("  exp", exp.hex(), "MATCH" if got == exp else "MISMATCH")
    return got == exp


if __name__ == '__main__':
    import random
    rng = random.Random(20261219)
    msgs = [b'', b'a', b'abc'] + [bytes(rng.getrandbits(8) for _ in range(n))
                                  for n in (55, 56, 57, 63, 64, 65, 119, 120, 128, 1000)]
    bad = 0
    for kind in ('sha1', 'sha256'):
        for i, m in enumerate(msgs):
            if not run(kind, m):
                bad += 1
                print("FAIL", kind, i, len(m))
    print("guest_kat: total=%d fail=%d" % (2 * len(msgs), bad))
    sys.exit(1 if bad else 0)
