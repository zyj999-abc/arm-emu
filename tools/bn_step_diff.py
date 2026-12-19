#!/usr/bin/env python3
"""bn_step_diff.py — 波29：BN 模幂失败的首个分歧指令钉死工具

在同一手工装载环境（selftest_guest 装载器 + guest_stubs）下，把同一个
BN_mod_exp_mont 测试程序分别交给 core/arm64.c 与 Unicorn 逐指令执行，
记录每条指令执行前的 (pc, x0..x30, nzcv)，找第一处不一致。

用法：
  BN_NBITS=64 BN_E=1 python3 tools/bn_step_diff.py [max_steps]
环境变量同 bn_diff_test.py（BN_NBITS/BN_E/BN_N/BN_OP）。
输出：第一分歧的步号、PC、两侧寄存器、该 PC 处 4 字节指令字。
"""
import ctypes
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import selftest_guest as SG          # noqa: E402
import fpvec_diff as F               # noqa: E402
import bn_diff_test as B            # noqa: E402

MEMSZ = B.MEMSZ
BASE = B.BASE
# 快照窗口：guest_stubs .bss（hp/heap）起始区，足以捕获未回写寄存器的store分歧
MEM_LO = 0x600000
MEM_HI = 0x604000


def setup_env():
    """复刻 bn_diff_test.main 的装载与操作数构造，返回 (lib, mem, prog, exp)。"""
    sd, ssecs, smap = SG.build_stubs()
    lib = ctypes.CDLL(SG.LIB)
    lib.emu64_new.restype = ctypes.c_void_p
    lib.emu64_new.argtypes = [ctypes.c_size_t]
    lib.emu64_pc.restype = ctypes.c_uint64
    lib.emu64_pc.argtypes = [ctypes.c_void_p]
    lib.emu64_reg.restype = ctypes.c_uint64
    lib.emu64_reg.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.emu64_nzcv.restype = ctypes.c_uint32
    lib.emu64_nzcv.argtypes = [ctypes.c_void_p]
    lib.emu64_last_error.restype = ctypes.c_int
    lib.emu64_last_error.argtypes = [ctypes.c_void_p]
    lib.emu64_mem.restype = ctypes.POINTER(ctypes.c_uint8)
    lib.emu64_mem.argtypes = [ctypes.c_void_p]
    lib.emu64_set_sp.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.emu64_set_reg.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_uint64]
    lib.emu64_set_pc.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.emu64_run.restype = ctypes.c_int
    lib.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64]
    if hasattr(lib, "emu64_set_jit"):
        lib.emu64_set_jit.argtypes = [ctypes.c_void_p, ctypes.c_int]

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

    import random
    rng = random.Random(28)
    nbits = int(os.environ.get("BN_NBITS", "256"))
    nlen = (nbits + 7) // 8
    n = int(os.environ.get("BN_N", hex((1 << (nbits - 1)) | 0x9A5B3C7D | 1)), 16)
    EXP = int(os.environ.get("BN_E", "0x10001"), 0)
    a = rng.getrandbits(nbits - 6) % n
    mem[B.N_ADDR:B.N_ADDR + nlen] = n.to_bytes(nlen, "big")
    mem[B.E_ADDR:B.E_ADDR + ((EXP.bit_length() + 7) // 8)] = \
        EXP.to_bytes((EXP.bit_length() + 7) // 8, "big")
    mem[B.A_ADDR:B.A_ADDR + nlen] = a.to_bytes(nlen, "big")
    B.N_LEN, B.E_LEN, B.A_LEN = nlen, ((EXP.bit_length() + 7) // 8), nlen
    prog = B.build_prog()
    return lib, e, mem, prog, pow(a, EXP, n)


def run_arm(lib, e, mem, prog, max_steps):
    if hasattr(lib, "emu64_set_jit"):
        lib.emu64_set_jit(e, 0)
    mem[BASE:BASE + len(prog)] = prog   # 波29：测试程序写入 arm 侧内存
    lib.emu64_set_sp(e, 0x7F0000)
    lib.emu64_set_reg(e, 30, 0)
    lib.emu64_set_pc(e, BASE)
    tr = []
    for k in range(max_steps):
        pc = lib.emu64_pc(e)
        regs = [lib.emu64_reg(e, i) for i in range(31)]
        nzcv = lib.emu64_nzcv(e)
        msnap = bytes(mem[MEM_LO:MEM_HI])
        tr.append((pc, regs, nzcv, msnap))
        rc = lib.emu64_run(e, pc, 1)
        err = lib.emu64_last_error(e)
        if err:
            print("ARM error at step %d pc=%#x err=%d" % (k, pc, err))
            break
        if rc != 0 and pc == BASE + len(prog) - 4:
            print("ARM reached svc at step %d" % k)
            break
    return tr


def run_uc(img, prog, max_steps):
    from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
    from unicorn.arm64_const import UC_ARM64_REG_SP, UC_ARM64_REG_PC
    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    uc.mem_map(0, MEMSZ)
    uc.mem_write(0, img)
    uc.mem_write(BASE, prog)
    uc.reg_write(UC_ARM64_REG_SP, 0x7F0000)
    uc.reg_write(F.UC_ARM64_REG_NZCV, 0)
    tr = []
    regs_n = [F.UC_REGS[i] for i in range(31)]

    def hk(u, address, size, ud):
        if len(tr) >= max_steps:
            u.emu_stop()
            return
        tr.append((u.reg_read(UC_ARM64_REG_PC),
                   [u.reg_read(r) for r in regs_n],
                   (u.reg_read(F.UC_ARM64_REG_NZCV) >> 28) & 0xF,
                   bytes(u.mem_read(MEM_LO, MEM_HI - MEM_LO))))
        if address == BASE + len(prog) - 4:
            u.emu_stop()

    uc.hook_add(F.UC_HOOK_CODE, hk)
    try:
        uc.emu_start(BASE, BASE + len(prog), count=max_steps)
    except Exception as ex:  # noqa: BLE001
        print("UC exc:", ex)
    return tr


def main():
    max_steps = int(sys.argv[1]) if len(sys.argv) > 1 else 2_000_000
    lib, e, mem, prog, exp = setup_env()
    pristine = bytes(mem[:MEMSZ])   # UC 必须用执行前镜像，不能用 arm 跑过的内存
    print("prog_len=%d exp=%#x" % (len(prog), exp), flush=True)
    ta = run_arm(lib, e, mem, prog, max_steps)
    print("arm steps=%d" % len(ta), flush=True)
    tu = run_uc(pristine, prog, max_steps)
    print("uc  steps=%d" % len(tu), flush=True)
    n = min(len(ta), len(tu))
    for i in range(n):
        pa, ra, ca, ma = ta[i]
        pu, ru, cu, mu = tu[i]
        if pa != pu or ra != ru or ca != cu or ma != mu:
            mdiff = [j for j in range(len(ma)) if ma[j] != mu[j]]
            print("FIRST DIVERGENCE step=%d (%s)" % (
                i, "mem" if (ma != mu and ra == ru and pa == pu) else "state"))
            print("  pc   arm=%#x uc=%#x" % (pa, pu))
            print("  nzcv arm=%#x uc=%#x" % (ca, cu))
            if mdiff:
                print("  mem diffs=%d first=%s" % (
                    len(mdiff), ",".join("%#x" % (MEM_LO + j) for j in mdiff[:12])))
                j = mdiff[0]
                print("  [%#x] arm=%#x uc=%#x" % (MEM_LO + j, ma[j], mu[j]))
            for j in range(31):
                if ra[j] != ru[j]:
                    print("  x%-2d  arm=%#018x uc=%#018x" % (j, ra[j], ru[j]))
            # 状态在 i 处首次不同 ⇒ 由第 i-1 步执行的指令产生差异。
            # 打印“凶器”指令（两侧对齐的最后一条）及其反汇编与操作数现场。
            try:
                import capstone
                md = capstone.Cs(capstone.CS_ARCH_ARM64,
                                 capstone.CS_MODE_LITTLE_ENDIAN)
                for k in range(max(0, i - 2), i):
                    pc = ta[k][0]
                    w = int.from_bytes(mem[pc:pc + 4], "little")
                    asm = ""
                    for ins in md.disasm(bytes(mem[pc:pc + 4]), pc):
                        asm = "%s %s" % (ins.mnemonic, ins.op_str)
                        break
                    print("  culprit-step %d pc=%#x insn=%#010x %s" %
                          (k, pc, w, asm))
                    print("    pre  x0=%#x x1=%#x x2=%#x x8=%#x x9=%#x "
                          "x19=%#x nzcv=%#x" %
                          (ta[k][1][0], ta[k][1][1], ta[k][1][2],
                           ta[k][1][8], ta[k][1][9], ta[k][1][19], ta[k][2]))
            except ImportError:
                pass
            for tag, pc in (("arm", pa), ("uc", pu)):
                try:
                    w = int.from_bytes(mem[pc:pc + 4], "little")
                    print("  insn@%s %#x: %#010x" % (tag, pc, w))
                except Exception as ex:  # noqa: BLE001
                    print("  insn@%s %#x: %s" % (tag, pc, ex))
            return 1
    if len(ta) != len(tu):
        print("LENGTH MISMATCH arm=%d uc=%d" % (len(ta), len(tu)))
        return 1
    print("TRACE IDENTICAL steps=%d" % n)
    return 0


if __name__ == "__main__":
    sys.exit(main())
