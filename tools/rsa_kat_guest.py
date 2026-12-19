#!/usr/bin/env python3
"""rsa_kat_guest.py — 波29：在手工装载环境直驱 libcrypto 的 RSA_sign，
与 Python 独立计算的 PKCS#1 v1.5 签名对拍（脱离 Android，秒级迭代）。

背景：BN_mod_exp_mont/consttime 单独对拍已通过，但 Android check2(RSA)
仍在 rsa 自检的 BN_equal_consttime 比较处失败——需要端到端复现以钉死
下一个分歧指令。用 RSA_set0_key/factors/crt_params + RSA_sign，密钥与
摘要均在 Python 侧生成，签名结果回读后与 pow(d) 期望值比较。

用法：python3 tools/rsa_kat_guest.py [--engine-uc]
环境：RSA_BITS（默认 2048）、RSA_SEED。

波29 状态：已补库初始化（0x88f48 + 0x1297c4，否则 RSA_new 返回 NULL）。
剩余缺口【实测，非模拟器缺陷】：直驱 RSA_sign 会进入 libcrypto FIPS
service_indicator 检查并调用 abort（栈上 LR=0xede8c；Unicorn 引擎同样
abort、siglen=0），需自检构造器设置指示器状态后才能端到端直驱。端到端
RSA KAT 由 selftest_guest.py check2(RSA)（w0=1）与 rsa_step_diff.py
（逐步与 Unicorn 全等）覆盖；本工具保留为随机密钥直驱的待办脚手架。
"""
import ctypes
import os
import random
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import selftest_guest as SG  # noqa: E402
import fpvec_diff as F       # noqa: E402

MEMSZ = 1 << 26
BASE = 0x1000
N_ADDR = 0x770000
E_ADDR = 0x770100
D_ADDR = 0x770200
P_ADDR = 0x770300
Q_ADDR = 0x770400
DMP1_ADDR = 0x770500
DMQ1_ADDR = 0x770600
IQMP_ADDR = 0x770700
DIGEST_ADDR = 0x770800
SIG_ADDR = 0x771000
SIGLEN_ADDR = 0x772000
OUT_SIG = 0x773000


def movx(rd, val):
    out = []
    first = True
    for k in range(0, 64, 16):
        chunk = (val >> k) & 0xFFFF
        if first or chunk:
            out.append((0xD2800000 if first else 0xF2800000) |
                       ((k // 16) << 21) | (chunk << 5) | rd)
            first = False
    if not out:
        out.append(0xD2800000 | rd)
    return out


def bl(cur_addr, target):
    off = (target - cur_addr) // 4
    assert -(1 << 25) <= off < (1 << 25)
    return 0x94000000 | (off & 0x3FFFFFF)


def build_prog(addrs):
    ws = []
    addr = BASE

    def emit(w):
        nonlocal addr
        ws.append(w & 0xFFFFFFFF)
        addr += 4

    def bl_to(t):
        emit(bl(addr, t))

    def mov(rd, rm):
        emit(0xAA0003E0 | (rm << 16) | rd)

    def marker(k):
        for w in movx(9, OUT_SIG + 4 * k):
            emit(w)
        emit(0xB9000000 | (9 << 5) | 0)      # str w0,[x9]

    # RSA_new -> x19
    bl_to(addrs["RSA_new"]); mov(19, 0)
    marker(1)
    # BN_bin2bn × 7 -> x20..x26（n,e,d,p,q,dmp1,dmq1,iqmp）
    regs = [20, 21, 22, 23, 24, 25, 26]
    srcs = [N_ADDR, E_ADDR, D_ADDR, P_ADDR, Q_ADDR, DMP1_ADDR, DMQ1_ADDR]
    # 第 7 个（iqmp）复用 x20？不需要长期保存，直接顺序设置
    all_bns = [
        (N_ADDR, "n"), (E_ADDR, "e"), (D_ADDR, "d"),
        (P_ADDR, "p"), (Q_ADDR, "q"), (DMP1_ADDR, "dmp1"),
        (DMQ1_ADDR, "dmq1"), (IQMP_ADDR, "iqmp"),
    ]
    tmp = {}
    for i, (src, tag) in enumerate(all_bns):
        for w in movx(0, src):
            emit(w)
        # 长度写入 x1
        ln = addrs["len_" + tag]
        for w in movx(1, ln):
            emit(w)
        # 目标 BN 指针放 x2：先 BN_new? 直接 BN_bin2bn(src,len,bn)，bn 需先建
        bl_to(addrs["BN_new"]); mov(2, 0)
        bl_to(addrs["BN_bin2bn"])
        tmp[tag] = None
        # 暂存返回的 BIGNUM 指针：mov x27,x0
        mov(27, 0)
        for w in movx(9, OUT_SIG + 32 + 4 * i):
            emit(w)
        emit(0xB9000000 | (9 << 5) | 27)      # str w27,[x9]（心跳）
        tmp[tag] = ("reg", 27)
        # 需要每个 BIGNUM 都有独立寄存器；改用栈式：保存到内存表
        for w in movx(1, addrs["bn_table"] + 8 * i):
            emit(w)
        emit(0xF9000000 | (1 << 5) | 27)      # str x27,[x1]
    # RSA_set0_key(rsa=x19, n, e, d)
    emit(0xAA0003E0 | (19 << 16) | 0)         # mov x0,x19
    for reg, off in ((1, 0), (2, 1), (3, 2)):
        for w in movx(1, addrs["bn_table"] + 8 * off):
            emit(w)
        emit(0xF9400000 | (1 << 5) | reg)
    bl_to(addrs["RSA_set0_key"])
    marker(2)
    # set0_factors(rsa,p,q)
    emit(0xAA0003E0 | (19 << 16) | 0)
    for reg, off in ((1, 3), (2, 4)):
        for w in movx(1, addrs["bn_table"] + 8 * off):
            emit(w)
        emit(0xF9400000 | (1 << 5) | reg)
    bl_to(addrs["RSA_set0_factors"])
    marker(3)
    # set0_crt_params(rsa,dmp1,dmq1,iqmp)
    emit(0xAA0003E0 | (19 << 16) | 0)
    for reg, off in ((1, 5), (2, 6), (3, 7)):
        for w in movx(1, addrs["bn_table"] + 8 * off):
            emit(w)
        emit(0xF9400000 | (1 << 5) | reg)
    bl_to(addrs["RSA_set0_crt_params"])
    marker(4)
    # RSA_sign(type=672, m=DIGEST, mlen=32, sig, &siglen, rsa)
    for w in movx(0, addrs.get("type", 672)):
        emit(w)
    for w in movx(1, DIGEST_ADDR):
        emit(w)
    for w in movx(2, 32):
        emit(w)
    for w in movx(3, SIG_ADDR):
        emit(w)
    for w in movx(4, SIGLEN_ADDR):
        emit(w)
    emit(0xAA0003E0 | (19 << 16) | 5)         # mov x5,x19
    bl_to(addrs["RSA_sign"])
    marker(5)
    mov(2, 0)                                # 返回值
    # 输出：siglen 与签名体
    for w in movx(0, 2):
        emit(w)
    for w in movx(9, OUT_SIG):
        emit(w)
    emit(0xB9000000 | (9 << 5) | 2)          # str w2,[x9]（siglen 位置）
    # 拷贝签名（长度 = siglen）
    for w in movx(1, SIG_ADDR):
        emit(w)
    for w in movx(2, OUT_SIG + 8):
        emit(w)
    for w in movx(3, 256):
        emit(w)
    bl_to(addrs["memcpy"])
    marker(6)
    marker(7)
    for w in movx(0, 0x18):
        emit(w)
    emit(0xD4000001)
    return b"".join(struct.pack("<I", w) for w in ws)


ADDRS = {
    "RSA_new": 0x121d8c, "RSA_free": 0x121ed4,
    "RSA_set0_key": 0x1223d0, "RSA_set0_factors": 0x1224d8,
    "RSA_set0_crt_params": 0x12259c, "RSA_sign": 0x122d20,
    "BN_new": 0xf0544, "BN_bin2bn": 0xf0f5c, "memcpy": 0,
}
ADDRS["bn_table"] = 0x774000


def is_prime(n, rng):
    if n < 2:
        return False
    for p in (2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37):
        if n % p == 0:
            return n == p
    d = n - 1
    r = 0
    while d % 2 == 0:
        d //= 2
        r += 1
    for _ in range(16):
        a = rng.randrange(2, n - 1)
        x = pow(a, d, n)
        if x in (1, n - 1):
            continue
        for _ in range(r - 1):
            x = pow(x, 2, n)
            if x == n - 1:
                break
        else:
            return False
    return True


def gen_key(bits, rng):
    hb = bits // 2
    while True:
        p = rng.getrandbits(hb) | (1 << (hb - 1)) | 1
        if is_prime(p, rng):
            break
    while True:
        q = rng.getrandbits(hb) | (1 << (hb - 1)) | 1
        if q != p and is_prime(q, rng):
            break
    n = p * q
    phi = (p - 1) * (q - 1)
    e = 65537
    d = pow(e, -1, phi)
    return dict(n=n, e=e, d=d, p=p, q=q,
                dmp1=d % (p - 1), dmq1=d % (q - 1),
                iqmp=pow(q, -1, p))


def emsa_pkcs1_v15_sha256(digest):
    # DigestInfo: SHA-256 OID 前缀
    prefix = bytes.fromhex("3031300d060960864801650304020105000420")
    t = prefix + digest
    k = 256
    ps = b"\xff" * (k - 3 - len(t))
    return b"\x00\x01" + ps + b"\x00" + t


def main():
    rng = random.Random(int(os.environ.get("RSA_SEED", "29")))
    bits = int(os.environ.get("RSA_BITS", "2048"))
    key = gen_key(bits, rng)
    digest = bytes((i * 7 + 3) & 0xFF for i in range(32))
    exp_sig = pow(int.from_bytes(emsa_pkcs1_v15_sha256(digest), "big"),
                  key["d"], key["n"]).to_bytes(bits // 8, "big")

    sd, ssecs, smap = SG.build_stubs()
    lib = ctypes.CDLL(SG.LIB)
    lib.emu64_new.restype = ctypes.c_void_p
    lib.emu64_new.argtypes = [ctypes.c_size_t]
    lib.emu64_mem.restype = ctypes.POINTER(ctypes.c_uint8)
    lib.emu64_mem.argtypes = [ctypes.c_void_p]
    lib.emu64_set_sp.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.emu64_set_reg.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_uint64]
    lib.emu64_set_pc.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.emu64_run.restype = ctypes.c_int
    lib.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64]
    lib.emu64_last_error.restype = ctypes.c_int
    lib.emu64_last_error.argtypes = [ctypes.c_void_p]
    lib.emu64_pc.restype = ctypes.c_uint64
    lib.emu64_pc.argtypes = [ctypes.c_void_p]

    e = lib.emu64_new(MEMSZ)
    addr = ctypes.cast(lib.emu64_mem(e), ctypes.c_void_p).value
    mem = (ctypes.c_uint8 * MEMSZ).from_address(addr)

    SG.load_libcrypto(mem, 0)
    ld = open(SG.SO, "rb").read()
    lsecs = SG.elf_sections(ld)
    SG.apply_relr(mem, ld, lsecs)
    zero_stub = 0x710000
    mem[zero_stub:zero_stub + 8] = (0xD2800000).to_bytes(4, "little") + \
                                   (0xD65F03C0).to_bytes(4, "little")
    resolver = lambda nm: smap.get(nm.split("@")[0], zero_stub)  # noqa: E731
    SG.apply_jump_slots(mem, ld, lsecs, resolver)
    SG.patch_stubs_relocs(mem, sd, ssecs)

    # 波29：先跑库初始化（CRYPTO_library_init=0x88f48 + CPU 特性=0x1297c4）。
    # 缺这一步时 RSA_get_default_method() 尚未就绪，RSA_new() 返回 NULL
    # （实测 heartbeat marker1=0），并非 BN/RSA 算法缺陷。
    lib.emu64_set_sp(e, 0x7F0000)
    lib.emu64_set_reg(e, 30, 0x720000)
    lib.emu64_run(e, 0x88f48, 2000000)
    lib.emu64_run(e, 0x1297c4, 2000000)

    ADDRS["type"] = int(os.environ.get("RSA_TYPE", "672"))
    ADDRS["len_n"] = (bits + 7) // 8
    for tag, val in (("e", key["e"]), ("d", key["d"]), ("p", key["p"]),
                     ("q", key["q"]), ("dmp1", key["dmp1"]),
                     ("dmq1", key["dmq1"]), ("iqmp", key["iqmp"])):
        ADDRS["len_" + tag] = (val.bit_length() + 7) // 8
    mem[N_ADDR:N_ADDR + ADDRS["len_n"]] = key["n"].to_bytes(ADDRS["len_n"], "big")
    for tag, val, base in (("e", key["e"], E_ADDR), ("d", key["d"], D_ADDR),
                           ("p", key["p"], P_ADDR), ("q", key["q"], Q_ADDR),
                           ("dmp1", key["dmp1"], DMP1_ADDR),
                           ("dmq1", key["dmq1"], DMQ1_ADDR),
                           ("iqmp", key["iqmp"], IQMP_ADDR)):
        ln = ADDRS["len_" + tag]
        mem[base:base + ln] = val.to_bytes(ln, "big")
    mem[DIGEST_ADDR:DIGEST_ADDR + 32] = digest
    ADDRS["memcpy"] = smap["memcpy", None] if False else smap.get("memcpy", zero_stub)
    prog = build_prog(ADDRS)

    if "--engine-uc" in sys.argv:
        from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
        from unicorn.arm64_const import UC_ARM64_REG_SP
        uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        uc.mem_map(0, MEMSZ)
        img = bytearray(mem[:MEMSZ])
        for i in range(0x70000, 0x140b70, 4):
            w = int.from_bytes(img[i:i + 4], "little")
            if w in (0xD503233F, 0xD503237F, 0xD503231F, 0xD503235F,
                     0xD503209F, 0xD50320BF, 0xD50320DF):
                img[i:i + 4] = (0xD503201F).to_bytes(4, "little")
        uc.mem_write(0, bytes(img))
        uc.mem_write(BASE, prog)
        uc.reg_write(UC_ARM64_REG_SP, 0x7F0000)
        svc_addr = BASE + len(prog) - 4

        def stop(u, a, s, d):
            if a == svc_addr:
                u.emu_stop()
        uc.hook_add(F.UC_HOOK_CODE, stop)
        try:
            uc.emu_start(BASE, svc_addr + 4, count=200_000_000)
        except Exception as ex:  # noqa: BLE001
            print("uc exc:", ex)
        siglen = int.from_bytes(uc.mem_read(OUT_SIG, 4), "little")
        got = bytes(uc.mem_read(OUT_SIG + 8, max(siglen, 1)))
        print("UC siglen=%d match=%s" % (siglen, got == exp_sig))
        return 0 if got == exp_sig else 1

    mem[BASE:BASE + len(prog)] = prog
    lib.emu64_set_sp(e, 0x7F0000)
    rc = lib.emu64_run(e, BASE, 500_000_000)
    err = lib.emu64_last_error(e)
    siglen = int.from_bytes(mem[OUT_SIG:OUT_SIG + 4], "little")
    got = bytes(mem[OUT_SIG + 8:OUT_SIG + 8 + max(siglen, 1)])
    markers = [int.from_bytes(mem[OUT_SIG + 4 * i:OUT_SIG + 4 * i + 4], "little")
               for i in range(8)]
    tbl = [int.from_bytes(mem[ADDRS["bn_table"] + 8 * i:
                             ADDRS["bn_table"] + 8 * i + 8], "little")
           for i in range(8)]
    print("bn_table", [hex(x) for x in tbl])
    hb = [int.from_bytes(mem[OUT_SIG + 32 + 4 * i:OUT_SIG + 36 + 4 * i], "little")
          for i in range(8)]
    print("heartbeat", [hex(x) for x in hb])
    print("markers", [hex(x) for x in markers])
    print("pc=%#x" % lib.emu64_pc(e))
    # 直驱 RSA_sign 会进入 libcrypto FIPS service_indicator 检查并 abort。
    # abort 桩把 x30 存在 [sp]（str x30,[sp,#-0x10]!），可取回调用点。
    try:
        lib.emu64_sp.restype = ctypes.c_uint64
        lib.emu64_sp.argtypes = [ctypes.c_void_p]
        spv = lib.emu64_sp(e)
        lr = int.from_bytes(mem[spv:spv + 8], "little")
        print("halt_lr(stack)=%#x pc=%#x" % (lr, lib.emu64_pc(e)))
    except Exception as ex:  # noqa: BLE001
        print("halt_lr?", ex)
    print("rc=%d err=%d siglen=%d" % (rc, err, siglen))
    print("got", got.hex())
    print("exp", exp_sig.hex())
    print("MATCH" if got == exp_sig else "MISMATCH")
    return 0 if got == exp_sig else 1


if __name__ == "__main__":
    sys.exit(main())
