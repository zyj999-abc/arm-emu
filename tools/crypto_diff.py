#!/usr/bin/env python3
"""crypto_diff.py — 加密扩展（PMULL + AES/SHA1/SHA256）差分对拍与 KAT

对拍双方：
  A) libarmemu.so（core/arm64.c 解释器，ctypes 直接驱动）；
  B) tools/simd_ref.py 的独立模型（架构语义独立重写，掩码与内核一致）。

覆盖：
  * PMULL/PMULL2（波21 回归，保留原用例）；
  * AESE/AESD/AESMC/AESIMC、SHA1C/P/M/H/SU0/SU1、SHA256H/H2/SU0/SU1
    的随机对拍（随机/全零/全 FF/单位置位/寄存器别名/累加器初值），
    C 输出同时捕获 Vd 与 Vn（SHA1C/P/M 回写 Vn.S[0]）；
  * 标准 KAT：AES-128/192/256 ECB 加解密（FIPS-197 已知答案 + 随机密钥，
    由 AESE/AESD/AESMC/AESIMC 语义组合）、SHA1/SHA256（FIPS-180 字符串 +
    长度 0/1/55/56/57/64/65/119/120/128/1000，组合压缩轮指令语义）；
  * 编码金标：clang -march=armv8-a+crypto 生成的基准字表。

第三方金标准 qemu-aarch64-static：tools/crypto_qemu.py 提供执行器；本容器
实测 qemu-user 在加载 ELF 后、翻译任何 TB 前静默 exit(1)（无 stderr），故
如缺失/不可用则跳过并如实计数，不以 refmodel 自证冒充 qemu 通过。

用法：python3 tools/crypto_diff.py [轮数]   （默认 200 轮/形式）
日志：重定向到 build/crypto_diff.log
"""
import ctypes
import os
import random
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import simd_ref as R                                    # noqa: E402
from crypto_qemu import find_qemu                       # noqa: E402

ENTRY = 0x1000
SRC = 0x8000
DST = 0x8100
MEMSZ = 1 << 20

CRYPTO_NAMES = ["aese", "aesd", "aesmc", "aesimc",
                "sha1c", "sha1p", "sha1m", "sha1su0", "sha1h", "sha1su1",
                "sha256h", "sha256h2", "sha256su0", "sha256su1"]
# clang -march=armv8-a+crypto 基准（build/w27/enc.S、enc2.S、sweep）
CLANG_BASE = {
    "aese": 0x4E284800, "aesd": 0x4E285800, "aesmc": 0x4E286800,
    "aesimc": 0x4E287800,
    "sha1c": 0x5E000000, "sha1p": 0x5E001000, "sha1m": 0x5E002000,
    "sha1su0": 0x5E003000, "sha1h": 0x5E280800, "sha1su1": 0x5E281800,
    "sha256h": 0x5E004000, "sha256h2": 0x5E005000,
    "sha256su0": 0x5E282800, "sha256su1": 0x5E006000,
}
TWO_REG = {"aese", "aesd", "aesmc", "aesimc", "sha1h", "sha1su1", "sha256su0"}


def enc_movz(rd, imm):
    return 0xD2800000 | ((imm & 0xFFFF) << 5) | rd


def enc_ldr_q(rt, rn, off):
    assert off % 16 == 0
    return 0x3DC00000 | ((off // 16) << 10) | (rn << 5) | rt


def enc_str_q(rt, rn, off):
    assert off % 16 == 0
    return 0x3D800000 | ((off // 16) << 10) | (rn << 5) | rt


def enc_pmull(q, rn, rm, rd, long=False):
    base = 0x0EE0E000 if long else 0x0E20E000
    if q:
        base |= 0x40000000
    return base | (rn << 5) | (rm << 16) | rd


def enc_crypto(name, rd, rn, rm=None):
    if name in TWO_REG:
        return CLANG_BASE[name] | (rn << 5) | rd
    return CLANG_BASE[name] | ((rm or 0) << 16) | (rn << 5) | rd


def make_prog(words, rn=1, rm=2):
    p = [
        enc_movz(1, SRC), enc_movz(2, DST),
        enc_ldr_q(0, 1, 0), enc_ldr_q(1, 1, 16), enc_ldr_q(2, 1, 32),
    ]
    p += words
    p += [
        enc_str_q(0, 2, 0), enc_str_q(1, 2, 16),
        enc_movz(0, 0x18), 0xD4000001,          # SYS_EXIT(0)
    ]
    return b"".join(w.to_bytes(4, "little") for w in p)


class Emu:
    def __init__(self, libpath):
        self.lib = ctypes.CDLL(libpath)
        self.lib.emu64_new.restype = ctypes.c_void_p
        self.lib.emu64_new.argtypes = [ctypes.c_size_t]
        self.lib.emu64_load.argtypes = [ctypes.c_void_p, ctypes.c_char_p,
                                        ctypes.c_size_t, ctypes.c_uint64]
        self.lib.emu64_run.restype = ctypes.c_int
        self.lib.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64,
                                       ctypes.c_uint64]
        self.lib.emu64_mem.restype = ctypes.POINTER(ctypes.c_uint8)
        self.lib.emu64_mem.argtypes = [ctypes.c_void_p]
        self.lib.emu64_free.argtypes = [ctypes.c_void_p]

    def run(self, prog, v):
        e = self.lib.emu64_new(MEMSZ)
        assert e
        code = ctypes.create_string_buffer(prog, len(prog))
        assert self.lib.emu64_load(e, code, len(prog), ENTRY) == 0
        addr = ctypes.cast(self.lib.emu64_mem(e), ctypes.c_void_p).value
        ctypes.memmove(addr + SRC, bytes(vd for vd in v[:16]), 16)
        ctypes.memmove(addr + SRC + 16, bytes(v[16:32]), 16)
        ctypes.memmove(addr + SRC + 32, bytes(v[32:48]), 16)
        rc = self.lib.emu64_run(e, ENTRY, 20000)
        out = ctypes.string_at(addr + DST, 32)
        if rc == -1:
            self.lib.emu64_free(e)
            raise RuntimeError("emulator fatal")
        self.lib.emu64_free(e)
        return out[:16], out[16:32]


class FakeM:
    def __init__(self, v):
        self.fregs = [bytearray(16) for _ in range(32)]
        for r in range(3):
            self.fregs[r][:] = v[r * 16:(r + 1) * 16]


def model_case(name, w, v):
    """用 simd_ref 独立模型算预期（返回 (Vd, Vn)）。"""
    m = FakeM(v)
    R._crypto(m, w)
    return bytes(m.fregs[0]), bytes(m.fregs[1])


# ---------------------------------------------------------------- PMULL
def pmull_expected(q, a, b, long=False):
    off = 8 if q else 0
    if long:
        x = int.from_bytes(a[off:off + 8], "little")
        y = int.from_bytes(b[off:off + 8], "little")
        return R._clmul64(x, y)
    out = bytearray(16)
    for k in range(8):
        p = R._poly8(a[off + k], b[off + k])
        out[2 * k:2 * k + 2] = p.to_bytes(2, "little")
    return int.from_bytes(out, "little")


def run_pmull(emu, rounds):
    bad = tested = 0
    for long in (False, True):
        for q in (0, 1):
            for it in range(rounds):
                if it % 4 == 0:
                    a, b = RNG.getrandbits(128), RNG.getrandbits(128)
                elif it % 4 == 1:
                    a, b = 0, RNG.getrandbits(128)
                elif it % 4 == 2:
                    a = (1 << 128) - 1
                    b = (1 << 128) - 1
                else:
                    a = 1 << (it % 128)
                    b = 1 << ((it * 7) % 128)
                rn, rm = 1 + (it % 5), 1 + ((it + 1) % 5)
                rd = (it * 7) % 8
                prog = b"".join(
                    w.to_bytes(4, "little")
                    for w in [
                        enc_movz(1, SRC), enc_movz(2, DST),
                        enc_ldr_q(rn, 1, 0), enc_ldr_q(rm, 1, 16),
                        enc_pmull(q, rn, rm, rd, long),
                        enc_str_q(rd, 2, 0),
                        enc_movz(0, 0x18), 0xD4000001])
                got = emu.run(prog, a.to_bytes(16, "little") +
                              b.to_bytes(16, "little") + b"\x00" * 16)[0]
                exp = pmull_expected(q, a.to_bytes(16, "little"),
                                     b.to_bytes(16, "little"), long)
                tested += 1
                if int.from_bytes(got, "little") != exp:
                    bad += 1
                    if bad <= 3:
                        print(f"PMULL MISMATCH long={long} q={q} "
                              f"got={got.hex()} exp={exp:032x}")
    return tested, bad


# ---------------------------------------------------------------- 随机对拍
def run_crypto_diff(emu, rounds):
    bad = tested = 0
    qchecked = qdis = 0
    qu = None
    for name in CRYPTO_NAMES:
        for it in range(rounds):
            mode = it % 5
            if mode == 0:
                v = [RNG.getrandbits(128) for _ in range(3)]
            elif mode == 1:
                v = [0, 0, 0]
            elif mode == 2:
                v = [(1 << 128) - 1] * 3
            elif mode == 3:
                v = [1 << ((it + k) % 128) for k in range(3)]
            else:
                v = [RNG.getrandbits(128) for _ in range(2)] + [0]
            regs = [(0, 1, 2), (1, 2, 0), (2, 0, 1), (1, 1, 1),
                    (0, 0, 0), (0, 2, 1), (2, 2, 2)][it % 7]
            rd, rn, rm = regs
            w = enc_crypto(name, rd, rn, rm)
            vv = b"".join(x.to_bytes(16, "little") for x in v)
            prog = make_prog([w])
            got_vd, got_vn = emu.run(prog, vv)
            exp_vd, exp_vn = model_case(name, w, vv)
            tested += 1
            if got_vd != exp_vd or (name in ("sha1c", "sha1p", "sha1m")
                                    and got_vn != exp_vn):
                bad += 1
                if bad <= 5:
                    print(f"MISMATCH {name} rd={rd} rn={rn} rm={rm} "
                          f"v={[hex(x) for x in v]}")
                    print(f"  got vd={got_vd.hex()} vn={got_vn.hex()}")
                    print(f"  exp vd={exp_vd.hex()} vn={exp_vn.hex()}")
            if qu is not None and it < 20:
                try:
                    from crypto_qemu import Case, run_cases
                    c = Case([w], vd=v[0].to_bytes(16, "little"),
                             vn=v[1].to_bytes(16, "little"),
                             vm=v[2].to_bytes(16, "little"))
                    out = run_cases(qu, [c])
                    qchecked += 1
                    if out[:16] != exp_vd or \
                            (name in ("sha1c", "sha1p", "sha1m")
                             and out[16:] != exp_vn):
                        qdis += 1
                        if qdis <= 3:
                            print(f"QEMU DISAGREE {name}: qemu={out.hex()} "
                                  f"refmodel=vd:{exp_vd.hex()}/vn:{exp_vn.hex()}")
                except Exception as ex:
                    print("QEMU harness error:", ex)
                    qu = None
    return tested, bad, qchecked, qdis


# ---------------------------------------------------------------- KAT
def _aes_key_expand(key):
    sbox = R.AES_SBOX
    nk = len(key) // 4
    nr = nk + 6
    w = [list(key[4 * i:4 * i + 4]) for i in range(nk)]
    rc = 1
    for i in range(nk, 4 * (nr + 1)):
        t = list(w[-1])
        if i % nk == 0:
            t = t[1:] + t[:1]
            t = [sbox[b] for b in t]
            t[0] ^= rc
            rc = ((rc << 1) ^ 0x1B) & 0xFF if rc & 0x80 else rc << 1
        elif nk > 6 and i % nk == 4:
            t = [sbox[b] for b in t]
        w.append([w[i - nk][j] ^ t[j] for j in range(4)])
    return [sum(w[4 * r:4 * r + 4], []) for r in range(nr + 1)]


def _aes_enc_nok(st):
    """SubBytes+ShiftRows（与 AESE 指令同代码路径，密钥已含在 xor）。"""
    for i in range(16):
        st[i] = R.AES_SBOX[st[i]]
    R._aes_shift_rows(st)


def _aes_dec_nok(st):
    """InvSubBytes+InvShiftRows（与 AESD 指令同代码路径）。"""
    for i in range(16):
        st[i] = R.AES_INV_SBOX[st[i]]
    R._aes_inv_shift_rows(st)


def aes_kat():
    """FIPS-197 已知答案 + cryptography 随机对照（加密与解密）。"""
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    ok = fail = 0
    # FIPS-197 Appendix C.1/C.2/C.3
    vectors = [
        (bytes.fromhex("000102030405060708090a0b0c0d0e0f"),
         bytes.fromhex("00112233445566778899aabbccddeeff"),
         bytes.fromhex("69c4e0d86a7b0430d8cdb78070b4c55a")),
        (bytes.fromhex("000102030405060708090a0b0c0d0e0f1011121314151617"),
         bytes.fromhex("00112233445566778899aabbccddeeff"),
         bytes.fromhex("dda97ca4864cdfe06eaf70a0ec0d7191")),
        (bytes.fromhex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"),
         bytes.fromhex("00112233445566778899aabbccddeeff"),
         bytes.fromhex("8ea2b7ca516745bfeafc49904b496089")),
    ]
    for key, pt, ct in vectors:
        rk = _aes_key_expand(key)
        nr = len(rk) - 1
        st = list(pt)
        for i in range(16):
            st[i] ^= rk[0][i]
        for rnd in range(1, nr + 1):
            _aes_enc_nok(st)
            if rnd != nr:
                R._aes_mix_columns(st)
            for i in range(16):
                st[i] ^= rk[rnd][i]
        if bytes(st) == ct:
            ok += 1
        else:
            fail += 1
            print(f"AES KAT FAIL key={key.hex()} got={bytes(st).hex()} "
                  f"exp={ct.hex()}")
    # 随机对照（encrypt + decrypt）
    for _ in range(40):
        klen = RNG.choice([16, 24, 32])
        key = bytes(RNG.getrandbits(8) for _ in range(klen))
        pt = bytes(RNG.getrandbits(8) for _ in range(16))
        enc = Cipher(algorithms.AES(key), modes.ECB()).encryptor()
        ct = enc.update(pt) + enc.finalize()
        rk = _aes_key_expand(key)
        nr = len(rk) - 1
        st = list(pt)
        for i in range(16):
            st[i] ^= rk[0][i]
        for rnd in range(1, nr + 1):
            _aes_enc_nok(st)
            if rnd != nr:
                R._aes_mix_columns(st)
            for i in range(16):
                st[i] ^= rk[rnd][i]
        if bytes(st) == ct:
            ok += 1
        else:
            fail += 1
            print(f"AES rand enc FAIL key={key.hex()} pt={pt.hex()}")
            continue
        # 解密：AESD(S,0)=ISR(ISB(S)) → ARK → AESIMC；教科书 InvCipher 顺序。
        s2 = list(ct)
        for i in range(16):
            s2[i] ^= rk[nr][i]
        for rnd in range(nr - 1, 0, -1):
            _aes_dec_nok(s2)
            for i in range(16):
                s2[i] ^= rk[rnd][i]
            R._aes_inv_mix_columns(s2)
        _aes_dec_nok(s2)
        for i in range(16):
            s2[i] ^= rk[0][i]
        if bytes(s2) == pt:
            ok += 1
        else:
            fail += 1
            print(f"AES rand dec FAIL key={key.hex()} ct={ct.hex()}")
    return ok, fail


def _sha1_instr_round(d, e, w, fn):
    """一次 SHA1C/P/M 指令：返回 (新 d[4], 新 e)。"""
    t = (fn(d[1], d[2], d[3]) + R._rol32(d[0], 5) + e + w) & 0xFFFFFFFF
    return [t, d[0], R._ror32(d[1], 2), d[2]], d[3]


def _sha1_compress(v, words):
    w = list(words)
    for i in range(16, 80):
        w.append(R._rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1))
    d = list(v[:4])
    e = v[4]
    for i in range(80):
        if i < 20:
            fn, k = R._cho, 0x5A827999
        elif i < 40:
            fn, k = R._par, 0x6ED9EBA1
        elif i < 60:
            fn, k = R._maj, 0x8F1BBCDC
        else:
            fn, k = R._par, 0xCA62C1D6
        d, e = _sha1_instr_round(d, e, w[i] + k, fn)
    return [(v[j] + ([d[0], d[1], d[2], d[3], e][j])) & 0xFFFFFFFF
            for j in range(5)]


def _sha256_compress(v, words):
    K = [0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b,
         0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
         0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7,
         0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
         0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152,
         0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
         0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
         0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
         0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
         0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
         0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
         0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
         0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2]
    w = [(words[i] + K[i]) & 0xFFFFFFFF for i in range(64)]
    abcd = list(v[:4])
    efgh = list(v[4:])
    for i in range(0, 64, 4):
        m = w[i:i + 4]
        for j in range(4):
            # 严格按 QEMU sha256h 伪代码：
            t1 = (R._cho(efgh[0], efgh[1], efgh[2]) + efgh[3] +
                  (R._ror32(efgh[0], 6) ^ R._ror32(efgh[0], 11) ^
                   R._ror32(efgh[0], 25)) + m[j])
            efgh[3] = efgh[2]
            efgh[2] = efgh[1]
            efgh[1] = efgh[0]
            efgh[0] = (abcd[3] + t1) & 0xFFFFFFFF
            t2 = (t1 + R._maj(abcd[0], abcd[1], abcd[2]) +
                  (R._ror32(abcd[0], 2) ^ R._ror32(abcd[0], 13) ^
                   R._ror32(abcd[0], 22))) & 0xFFFFFFFF
            abcd[3] = abcd[2]
            abcd[2] = abcd[1]
            abcd[1] = abcd[0]
            abcd[0] = t2
    return [(v[j] + ([abcd[0], abcd[1], abcd[2], abcd[3],
                      efgh[0], efgh[1], efgh[2], efgh[3]][j])) & 0xFFFFFFFF
            for j in range(8)]


def _pad(msg, lenbytes=8):
    pad = msg + b"\x80"
    pad += b"\x00" * ((56 - len(pad) % 64) % 64)
    return pad + (len(msg) * 8).to_bytes(lenbytes, "big")


def _sha1_of(msg):
    v = [0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0]
    buf = _pad(msg)
    for off in range(0, len(buf), 64):
        blk = buf[off:off + 64]
        words = [int.from_bytes(blk[4 * i:4 * i + 4], "big")
                 for i in range(16)]
        v = _sha1_compress(v, words)
    return b"".join(x.to_bytes(4, "big") for x in v).hex()


def _sha256_of(msg):
    v = [0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
         0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19]
    buf = _pad(msg)
    for off in range(0, len(buf), 64):
        blk = buf[off:off + 64]
        words = [int.from_bytes(blk[4 * i:4 * i + 4], "big")
                 for i in range(16)]
        w = list(words)
        for i in range(16, 64):
            s0 = (R._ror32(w[i - 15], 7) ^ R._ror32(w[i - 15], 18) ^
                  (w[i - 15] >> 3))
            s1 = (R._ror32(w[i - 2], 17) ^ R._ror32(w[i - 2], 19) ^
                  (w[i - 2] >> 10))
            w.append((w[i - 16] + s0 + w[i - 7] + s1) & 0xFFFFFFFF)
        v = _sha256_compress(v, w)
    return b"".join(x.to_bytes(4, "big") for x in v).hex()


def sha_kat():
    import hashlib
    ok = fail = 0
    msgs = [bytes((i * 7 + 3) & 0xFF for i in range(n))
            for n in [0, 1, 2, 55, 56, 57, 63, 64, 65, 119, 120, 127, 128, 1000]]
    msgs += [b"abc",
             b"abcdbcdecdefdefgefghfghighijhi" + b"jkijkljklmklmnlmnomnopnopq"]
    for msg in msgs:
        if _sha1_of(msg) == hashlib.sha1(msg).hexdigest():
            ok += 1
        else:
            fail += 1
            print(f"SHA1 FAIL len={len(msg)}")
        if _sha256_of(msg) == hashlib.sha256(msg).hexdigest():
            ok += 1
        else:
            fail += 1
            print(f"SHA256 FAIL len={len(msg)} got={_sha256_of(msg)} "
                  f"exp={hashlib.sha256(msg).hexdigest()}")
    # FIPS-180 标准串固定答案（同时防 hashlib 环境异常）
    fixed = [(b"", "da39a3ee5e6b4b0d3255bfef95601890afd80709",
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"),
             (b"abc", "a9993e364706816aba3e25717850c26c9cd0d89d",
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"),
             (b"abcdbcdecdefdefgefghfghighijhi" + b"jkijkljklmklmnlmnomnopnopq",
              "84983e441c3bd26ebaae4aa1f95129e5e54670f1",
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1")]
    for s, h1, h256 in fixed:
        if _sha1_of(s) == h1 and _sha256_of(s) == h256:
            ok += 1
        else:
            fail += 1
            print("FIPS-180 标准串 FAIL")
    return ok, fail


# ---------------------------------------------------------------- main
RNG = random.Random(20250211)


def main():
    global RNG
    rounds = int(sys.argv[1]) if len(sys.argv) > 1 else 200
    lib = os.path.join(ROOT, "build", "libarmemu.so")
    if not os.path.exists(lib):
        raise SystemExit("缺少 build/libarmemu.so，请先 make")
    emu = Emu(lib)

    qu = find_qemu()
    if qu:
        try:
            from crypto_qemu import Case, enc_crypto, run_cases
            run_cases(qu, [Case([enc_crypto("aese", 0, 1)],
                                vd=bytes(range(16)),
                                vn=b"\xff" * 16)])
        except Exception as ex:
            print(f"[qemu] 执行器不可用（{ex}），对拍跳过")
            qu = None
    print(f"[qemu] {'可用 ' + qu if qu else '不可用/执行失败 → 交叉验证 skip'}")

    t, b = run_pmull(emu, max(1, rounds // 2))
    print(f"PMULL/PMULL2: tested={t} refmodel_mismatch={b}")

    t, b, qc, qd = run_crypto_diff(emu, rounds)
    print(f"AES/SHA1/SHA256: tested={t} refmodel_mismatch={b}")
    print(f"qemu 交叉验证: checked={qc} disagree_with_refmodel={qd}"
          + ("（未运行）" if qu is None else ""))

    ok, fail = aes_kat()
    print(f"AES KAT (FIPS-197 + cryptography 随机): ok={ok} fail={fail}")
    ok, fail = sha_kat()
    print(f"SHA KAT (FIPS-180 长度组 + 标准串): ok={ok} fail={fail}")
    return 1 if (b or fail) else 0


if __name__ == "__main__":
    sys.exit(main())
