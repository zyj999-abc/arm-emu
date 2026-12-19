#!/usr/bin/env python3
"""bn_diff_test.py — 波28：直接驱动 libcrypto 的 BN_mod_exp_mont，与 Python
pow() 金标准对拍（不经过 Android 启动）。

装载方式与 selftest_guest 相同（手工映射 PT_LOAD + RELR/JUMP_SLOT + 桩），
但入口是自写小程序：BN_new/BN_bin2bn/BN_CTX_new/
BN_MONT_CTX_new_consttime/BN_mod_exp_mont/BN_bn2bin，随后 SYS_EXIT。
"""
import ctypes
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import selftest_guest as SG  # noqa: E402
import fpvec_diff as F  # noqa: E402

MEMSZ = 1 << 26
BASE = 0x1000
N_ADDR = 0x770000
E_ADDR = 0x770100
A_ADDR = 0x770200
OUT_META = 0x750000
OUT_LIMBS = 0x760000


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


N_LEN = 0
E_LEN = 0
A_LEN = 0


def build_prog():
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

    # BN_new × 4 -> x19..x22
    for reg in (19, 20, 21, 22):
        bl_to(0xf0544)
        mov(reg, 0)
    # BN_bin2bn(src,len,bn)
    for src, ln, bn in ((N_ADDR, N_LEN, 19), (E_ADDR, E_LEN, 20),
                        (A_ADDR, A_LEN, 21)):
        for w in movx(0, src):
            emit(w)
        for w in movx(1, ln):
            emit(w)
        mov(2, bn)
        bl_to(0xf0f5c)

    for bn, slot in ((19, 24), (21, 40)):
        for w in movx(8, OUT_META + slot):
            emit(w)
        emit(0xF9400000 | (bn << 5) | 0)          # ldr x0,[x{bn}] dptr
        emit(0xF9000000 | (8 << 5) | 0)           # str x0,[x8]
        emit(0xB9400000 | (bn << 5) | (2 << 10))  # ldr w0,[x{bn},#8] top
        emit(0xB9000000 | (8 << 5) | (2 << 10))   # str w0,[x8,#8]
    import os as _os
    _skip = _os.environ.get('BN_NO_MOD')
    bl_to(0xf21f0)                      # BN_CTX_new -> x23（始终需要）
    mov(23, 0)
    if not _skip:
        mov(0, 19)                      # mont = BN_MONT_CTX_new_consttime
        mov(1, 23)
        bl_to(0xf6fc0)
        mov(24, 0)
        mov(0, 22)                      # BN_mod_exp_mont
        mov(1, 21)
        mov(2, 20)
        mov(3, 19)
        mov(4, 23)
        mov(5, 24)
        bl_to(int(_os.environ.get('BN_FN','0xf6650'),0))
        mov(2, 0)                           # 保存返回值
    for bn, buf, slot in ((19, 0x761000, 8), (20, 0x762000, 12),
                          (21, 0x763000, 16)):
        mov(0, bn)
        for w in movx(1, buf):
            emit(w)
        bl_to(0xf1378)
        mov(19, 0)
        for w in movx(9, OUT_META + slot):
            emit(w)
        emit(0xB9000000 | (9 << 5) | 19)
    op = os.environ.get("BN_OP")
    if op == "mul":
        mov(0, 22); mov(1, 21); mov(2, 21); mov(3, 23); bl_to(0xf49a8)
    elif op == "add":
        mov(0, 22); mov(1, 21); mov(2, 20); bl_to(0xf3a98)
    elif op == "mod":
        mov(0, 22); mov(1, 21); mov(2, 19); mov(3, 23); bl_to(0xf3150)
    elif op == "div":
        # dv=x22, rem=x21，a=被除数（x20 放较大值），n=x19
        mov(0, 22); mov(1, 21); mov(2, 20); mov(3, 19); mov(4, 23)
        bl_to(0xf2470)                      # 输出商（x22）
    elif op == "modmul":
        mov(0, 22); mov(1, 21); mov(2, 20); mov(3, 19); mov(4, 23)
        bl_to(0xf473c)
    elif op == "copy":
        mov(0, 22); mov(1, 21); bl_to(0xf06fc)
    elif op == "cmp":
        mov(0, 21); mov(1, 19); bl_to(0xef820)
        mov(22, 0)                      # 比较结果
    mov(0, 22)                          # BN_bn2bin(ret, OUT_LIMBS)
    for w in movx(1, OUT_LIMBS):
        emit(w)
    bl_to(0xf1378)
    mov(19, 0)                          # outlen
    for w in movx(9, OUT_META):
        emit(w)
    emit(0xB9000000 | (9 << 5) | 19)    # str w19,[x9]
    for w in movx(0, 0x18):             # SYS_EXIT
        emit(w)
    emit(0xD4000001)
    return b"".join(struct.pack("<I", w) for w in ws)


def main():
    sd, ssecs, smap = SG.build_stubs()
    lib = ctypes.CDLL(SG.LIB)
    lib.emu64_new.restype = ctypes.c_void_p
    lib.emu64_new.argtypes = [ctypes.c_size_t]
    lib.emu64_pc.restype = ctypes.c_uint64
    lib.emu64_pc.argtypes = [ctypes.c_void_p]
    lib.emu64_last_error.restype = ctypes.c_int
    lib.emu64_last_error.argtypes = [ctypes.c_void_p]
    lib.emu64_cycles.restype = ctypes.c_uint64
    lib.emu64_cycles.argtypes = [ctypes.c_void_p]
    lib.emu64_mem.restype = ctypes.POINTER(ctypes.c_uint8)
    lib.emu64_mem.argtypes = [ctypes.c_void_p]
    lib.emu64_set_sp.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.emu64_set_reg.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_uint64]
    lib.emu64_run.restype = ctypes.c_int
    lib.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64]
    lib.emu64_set_sp.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.emu64_set_pc.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.emu64_pc.restype = ctypes.c_uint64
    lib.emu64_pc.argtypes = [ctypes.c_void_p]
    lib.emu64_last_error.restype = ctypes.c_int
    lib.emu64_last_error.argtypes = [ctypes.c_void_p]

    e = lib.emu64_new(MEMSZ)
    addr = ctypes.cast(lib.emu64_mem(e), ctypes.c_void_p).value
    mem = (ctypes.c_uint8 * MEMSZ).from_address(addr)

    print('stage:map');
    print('  eok pc=',hex(lib.emu64_pc(e)),flush=True); SG.load_libcrypto(mem, 0)
    ld = open(SG.SO, "rb").read()
    lsecs = SG.elf_sections(ld)
    print('stage:relr');
    print('  eok pc=',hex(lib.emu64_pc(e)),flush=True); SG.apply_relr(mem, ld, lsecs)
    zero_stub = 0x710000
    mem[zero_stub:zero_stub + 8] = (0xD2800000).to_bytes(4, "little") + \
                                   (0xD65F03C0).to_bytes(4, "little")
    resolver = lambda nm: smap.get(nm.split("@")[0], zero_stub)  # noqa: E731
    print('stage:plt');
    print('  eok pc=',hex(lib.emu64_pc(e)),flush=True); SG.apply_jump_slots(mem, ld, lsecs, resolver)
    print('stage:stubs');
    print('  eok pc=',hex(lib.emu64_pc(e)),flush=True); SG.patch_stubs_relocs(mem, sd, ssecs)

    # 构造操作数
    import random
    rng = random.Random(28)
    nbits = int(os.environ.get("BN_NBITS", "256"))
    nlen = (nbits + 7) // 8
    n = int(os.environ.get("BN_N", hex((1 << (nbits - 1)) | 0x9A5B3C7D | 1)), 16)
    EXP = int(os.environ.get("BN_E", "0x10001"), 0)
    a = rng.getrandbits(nbits - 6) % n
    mem[N_ADDR:N_ADDR + nlen] = n.to_bytes(nlen, "big")
    mem[E_ADDR:E_ADDR + ((EXP.bit_length() + 7) // 8)] = \
        EXP.to_bytes((EXP.bit_length() + 7) // 8, "big")
    mem[A_ADDR:A_ADDR + nlen] = a.to_bytes(nlen, "big")

    global N_LEN, E_LEN, A_LEN
    N_LEN, E_LEN, A_LEN = nlen, ((EXP.bit_length() + 7) // 8), nlen
    print('stage:prog', flush=True); prog = build_prog()
    if "--engine-uc" in sys.argv:
        from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
        from unicorn.arm64_const import UC_ARM64_REG_SP, UC_ARM64_REG_X21
        uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        uc.mem_map(0, MEMSZ)
        img = bytearray(mem[:MEMSZ])
        # Unicorn 不支持 PAC/BTI：替换为 NOP（仅影响 Unicorn 金标准镜像）
        for i in range(0x70000, 0x140b70, 4):
            w = int.from_bytes(img[i:i + 4], "little")
            if w in (0xD503233F, 0xD503237F, 0xD503231F, 0xD503235F,
                     0xD503209F, 0xD50320BF, 0xD50320DF):
                img[i:i + 4] = (0xD503201F).to_bytes(4, "little")
        uc.mem_write(0, bytes(img))
        uc.mem_write(BASE, prog)   # 波29：原工具漏写测试程序，导致 UC 在 0x1000 执行零指令异常
        uc.reg_write(UC_ARM64_REG_SP, 0x7F0000)
        uc.reg_write(UC_ARM64_REG_X21, OUT_META)
        # 停机地址：程序末尾 svc；用 emu_start 到 svc 地址
        svc_addr = BASE + len(prog) - 4
        import collections
        trail = collections.deque(maxlen=12)

        def _h(u, address, size, ud):
            trail.append(address)
        uc.hook_add(F.UC_HOOK_CODE, _h)
        def _stop(u, address, size, ud):
            if address == svc_addr:
                u.emu_stop()
        uc.hook_add(F.UC_HOOK_CODE, _stop)
        try:
            uc.emu_start(BASE, svc_addr + 4, count=200_000_000)
        except Exception as ex:
            print("uc exc:", ex, "trail", [hex(x) for x in trail])
        outlen = int.from_bytes(uc.mem_read(OUT_META, 4), "little")
        got = int.from_bytes(uc.mem_read(OUT_LIMBS, max(outlen, 1)), "big")
        exp = pow(a, EXP, n)
        print("UC outlen=%d" % outlen)
        print("got", hex(got))
        print("exp", hex(exp))
        print("MATCH" if got == exp else "MISMATCH")
        return 0 if got == exp else 1
    mem[BASE:BASE + len(prog)] = prog
    if os.environ.get("BN_STEPS"):
        lib.emu64_reg.restype = ctypes.c_uint64
        lib.emu64_reg.argtypes = [ctypes.c_void_p, ctypes.c_int]
        lib.emu64_set_sp(e, 0x7F0000)
        lib.emu64_set_reg(e, 30, 0)
        lib.emu64_set_pc(e, BASE)
        for k in range(50000):
            pc = lib.emu64_pc(e)
            print("pre %d pc=%#x" % (k, pc), flush=True)
            r1 = lib.emu64_run(e, pc, 1)
            print("  rc=%d err=%d x0=%#x" % (
                r1, lib.emu64_last_error(e),
                lib.emu64_reg(e, 0)), flush=True)
            if lib.emu64_last_error(e):
                lib.emu64_sp.restype = ctypes.c_uint64
                lib.emu64_sp.argtypes = [ctypes.c_void_p]
                print("FAIL pc=%#x sp=%#x err=%d" % (
                    pc, lib.emu64_sp(e), lib.emu64_last_error(e)))
                break
        return 0
    
    lib.emu64_set_sp(e, 0x7F0000)
    print('sp ok', flush=True); lib.emu64_set_reg(e, 30, 0)
    print('reg ok', flush=True)
    if "--steps" in sys.argv:
        lib.emu64_reg.restype = ctypes.c_uint64
        lib.emu64_reg.argtypes = [ctypes.c_void_p, ctypes.c_int]
        for k in range(120):
            pc = lib.emu64_pc(e)
            print("pre %d pc=%#x" % (k, pc), flush=True)
            r1 = lib.emu64_run(e, pc, 1)
            print("st %d rc=%d x19=%#x x22=%#x err=%d" % (
                k, r1, lib.emu64_reg(e, 19), lib.emu64_reg(e, 22),
                lib.emu64_last_error(e)), flush=True)
            if lib.emu64_last_error(e):
                lib.emu64_sp.restype = ctypes.c_uint64
                lib.emu64_sp.argtypes = [ctypes.c_void_p]
                print("FAIL pc=%#x sp=%#x err=%d" % (
                    pc, lib.emu64_sp(e), lib.emu64_last_error(e)))
                break
        return 0
    if os.environ.get("BN_TRACE"):
        HOOK = ctypes.CFUNCTYPE(None, ctypes.c_void_p)
        pcs = []

        def _hk(u):
            pcs.append(lib.emu64_pc(e))
            if len(pcs) > 400000:
                raise SystemExit("trace full")
        lib.emu64_set_step_hook.argtypes = [ctypes.c_void_p, HOOK,
                                            ctypes.c_void_p]
        lib.emu64_set_step_hook(e, HOOK(_hk), None)
        rc = lib.emu64_run(e, BASE, 50_000_000)
        print("last pcs", [hex(x) for x in pcs[-20:]])
    else:
        rc = lib.emu64_run(e, BASE, 50_000_000)
    outlen = int.from_bytes(mem[OUT_META:OUT_META + 4], "little")
    in_n = int.from_bytes(mem[0x761000:0x761000 + 256], "big") >> \
        (8 * (256 - nlen))
    in_e_len = int.from_bytes(mem[OUT_META + 12:OUT_META + 16], "little")
    in_a_len = int.from_bytes(mem[OUT_META + 16:OUT_META + 20], "little")
    in_e = int.from_bytes(mem[0x762000:0x762000 + max(in_e_len, 1)], "big")
    in_a = int.from_bytes(mem[0x763000:0x763000 + max(in_a_len, 1)], "big")
    print("in_n ok", in_n == n, "in_e", hex(in_e),
          "alen", in_a_len, "nlen", nlen, "in_a", hex(in_a),
          "want_a", hex(a))
    limbs = bytes(mem[OUT_LIMBS:OUT_LIMBS + max(outlen, 1)])
    got = int.from_bytes(limbs, "big")
    md = [int.from_bytes(mem[OUT_META + o:OUT_META + o + 8], "little")
          for o in (24, 32, 40, 48)]
    print("meta dptr_a=%#x top_a=%d dptr_n=%#x top_n=%d" %
          (md[0], md[1], md[2], md[3]))
    print("bufN", hex(int.from_bytes(mem[N_ADDR:N_ADDR + nlen], "big")),
          "bufA", hex(int.from_bytes(mem[A_ADDR:A_ADDR + nlen], "big")))
    print("limbs a", hex(int.from_bytes(mem[md[0]:md[0] + 8 * max(md[1], 1)], "little")),
          "n", hex(int.from_bytes(mem[md[2]:md[2] + 8 * max(md[3], 1)], "little")))
    cmpres = int.from_bytes(mem[OUT_META + 4:OUT_META + 8], "little", signed=True)
    print("cmp( a, n ) =", cmpres, "(期望 -1)")
    op = os.environ.get("BN_OP")
    if op == "mul":
        exp = (a * a) & ((1 << 64) - 1)
    elif op == "add":
        exp = (a + EXP) & ((1 << 64) - 1)
    elif op == "mod":
        exp = a % n
    elif op == "div":
        exp = EXP // n
    elif op == "copy":
        exp = a
    elif op == "modmul":
        exp = (a * EXP) % n
    else:
        exp = pow(a, EXP, n)
    print("rc=%d outlen=%d" % (rc, outlen))
    print("got", hex(got))
    print("exp", hex(exp))
    print("MATCH" if got == exp else "MISMATCH")
    return 0 if got == exp else 1


if __name__ == "__main__":
    sys.exit(main())
