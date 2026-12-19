#!/usr/bin/env python3
"""rsa_step_diff.py — 波29：check2(RSA KAT) 端到端逐指令差分

在同一手工装载环境（selftest_guest 装载器 + guest_stubs，libcrypto 为其
自身构建）下，把 BORINGSSL_self_test 的 check2(RSA) 分别交给 core/arm64.c
与 Unicorn 逐指令执行，逐步比较 (pc, x0..x30, nzcv) 与内存校验和，锁定
**第一个**产生分歧的指令与操作数现场。

背景：BN_mod_exp_mont/consttime 单独对拍已通过，但 check2 仍失败于
BN_bn2bin_padded 返回 0；需要判断是 core/arm64.c 的指令级缺陷，还是手工
装载环境（RELR/桩/初始化）对两个引擎同等缺欠。

用法：
  ARMEMU_SELFTEST_SKIP_CHECK1=1 python3 tools/rsa_step_diff.py [max_steps]
环境：RSA_ENTRY（默认 0x126a38）、CHECK2_ONLY=1 时直接跑 0x12744c。
退出码：0=全程一致；1=发现首个分歧（详情见输出）；2=单侧异常。
"""
import ctypes
import os
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import selftest_guest as SG          # noqa: E402
import fpvec_diff as F               # noqa: E402

MEMSZ = SG.MEMSZ
HALT = 0x720000
SAVE_X0 = 0x740000
DEFAULT_ENTRY = 0x126a38
CHECK2_ENTRY = 0x127444 + 8           # check2 函数体（跳过 bl 前缀）


def load_env():
    """复刻 selftest_guest.main 的装载/初始化，返回 (lib,e,mem,pristine,uc_img)。"""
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
    lib.emu64_reg.restype = ctypes.c_uint64
    lib.emu64_reg.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.emu64_nzcv.restype = ctypes.c_uint32
    lib.emu64_nzcv.argtypes = [ctypes.c_void_p]
    lib.emu64_set_tpidr_el0.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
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

    if os.environ.get("ARMEMU_SELFTEST_SKIP_CHECK1"):
        struct.pack_into("<I", mem, 0x126a44, 0xD503201F)   # cbz w0,… -> nop
    if os.environ.get("CHECK2_ONLY"):
        entry = CHECK2_ENTRY
    else:
        entry = int(os.environ.get("RSA_ENTRY", hex(DEFAULT_ENTRY)), 0)
    if entry != DEFAULT_ENTRY:
        # 直跑子检查也要先补库初始化（构造器 0x12979c 的前半）
        lib.emu64_set_sp(e, 0x7F0000)
        lib.emu64_set_reg(e, 30, HALT)
        lib.emu64_run(e, 0x88f48, 2000000)
        lib.emu64_run(e, 0x1297c4, 2000000)

    # 栈 / TLS / 停机
    lib.emu64_set_sp(e, 0x7F0000)
    lib.emu64_set_reg(e, 21, SAVE_X0)
    lib.emu64_set_reg(e, 30, HALT)
    lib.emu64_set_reg(e, 29, 0x7F0000)
    lib.emu64_set_tpidr_el0(e, 0x800000)
    mem[HALT:HALT + 12] = b"".join([
        (0xF9000000 | (0 << 10) | (21 << 5) | 0).to_bytes(4, "little"),
        (0xD2800000 | (0x18 << 5) | 0).to_bytes(4, "little"),
        (0xD4000001).to_bytes(4, "little")])
    mem[0x800000:0x800080] = b"\0" * 0x80

    # init_array（0x12979c 构造器按 selftest_guest 语义处理其前半）
    for arr in (".preinit_array", ".init_array"):
        if arr not in lsecs:
            continue
        s = lsecs[arr]
        for off in range(0, s["size"], 8):
            fn = struct.unpack_from("<Q", mem, s["addr"] + off)[0]
            if fn == 0:
                continue
            if fn == 0x12979c:
                lib.emu64_set_reg(e, 30, HALT)
                lib.emu64_run(e, 0x88f48, 2000000)
                lib.emu64_run(e, 0x1297c4, 2000000)
                continue
            lib.emu64_set_reg(e, 30, HALT)
            lib.emu64_run(e, fn, 2000000)

    pristine = bytes(mem[:MEMSZ])
    return lib, e, mem, pristine, entry


def _mk_c(lib, pristine, base_regs, entry):
    e = lib.emu64_new(MEMSZ)
    addr = ctypes.cast(lib.emu64_mem(e), ctypes.c_void_p).value
    m = (ctypes.c_uint8 * MEMSZ).from_address(addr)
    m[:] = pristine
    lib.emu64_set_sp(e, 0x7F0000)
    lib.emu64_set_tpidr_el0(e, 0x800000)
    for i in range(31):
        lib.emu64_set_reg(e, i, base_regs[i])
    lib.emu64_set_reg(e, 21, SAVE_X0)
    lib.emu64_set_reg(e, 30, HALT)
    lib.emu64_set_sp(e, 0x7F0000)
    if hasattr(lib, "emu64_set_jit"):
        lib.emu64_set_jit(e, 0)
    return e, m


def _mk_uc(pristine, base_regs, entry):
    uc = F.Uc(F.UC_ARCH_ARM64, F.UC_MODE_ARM)
    uc.mem_map(0, MEMSZ)
    uc.mem_write(0, pristine)
    for i in range(31):
        uc.reg_write(F.UC_REGS[i], base_regs[i])
    uc.reg_write(F.UC_ARM64_REG_NZCV, 0)
    uc.reg_write(F.UC_ARM64_REG_TPIDR_EL0, 0x800000)
    uc.reg_write(F.UC_ARM64_REG_X21, SAVE_X0)
    uc.reg_write(F.UC_ARM64_REG_X30, HALT)
    uc.reg_write(F.UC_ARM64_REG_SP, 0x7F0000)
    uc.reg_write(F.UC_ARM64_REG_PC, entry)
    return uc


def snap_c(lib, e, m):
    return {"pc": lib.emu64_pc(e),
            "regs": [lib.emu64_reg(e, i) for i in range(31)],
            "nzcv": lib.emu64_nzcv(e),
            "crc": zlib.crc32(bytes(m)),
            "err": lib.emu64_last_error(e)}


def snap_u(uc):
    return {"pc": uc.reg_read(F.UC_ARM64_REG_PC),
            "regs": [uc.reg_read(r) for r in F.UC_REGS],
            "nzcv": (uc.reg_read(F.UC_ARM64_REG_NZCV) >> 28) & 0xF,
            "crc": zlib.crc32(bytes(uc.mem_read(0, MEMSZ))),
            "err": 0}


def diff_snap(a, b):
    # 停机等价：C 引擎在 halt svc 处注入异常后 pc=0、UC 抛 UcError 且
    # pc 停在 halt+8/+0xc。只要寄存器/NZCV/内存一致，视为同一条指令流终点，
    # 不算指令级分歧（否则会把终止语义差异误报为首个分歧）。
    def halted(s):
        return (s["pc"] in (0, HALT + 8, HALT + 0xC)) or bool(s.get("err"))

    if (a["regs"] == b["regs"] and a["nzcv"] == b["nzcv"] and
            a["crc"] == b["crc"] and halted(a) and halted(b)):
        return False
    return (a["pc"] != b["pc"] or a["regs"] != b["regs"] or
            a["nzcv"] != b["nzcv"] or a["crc"] != b["crc"] or
            a["err"] != b["err"])


def run_to(lib, pristine, base_regs, entry, k, engine):
    """从统一基线执行 k 条指令后取快照。engine: 'c' | 'uc'。"""
    if engine == "c":
        e, m = _mk_c(lib, pristine, base_regs, entry)
        rc = lib.emu64_run(e, entry, k)
        s = snap_c(lib, e, m)
        s["rc"] = rc
        lib.emu64_free(e)
        return s
    uc = _mk_uc(pristine, base_regs, entry)
    try:
        uc.emu_start(entry, 0, count=k)
    except Exception as ex:  # noqa: BLE001
        s = snap_u(uc)
        s["err"] = str(ex)
        return s
    return snap_u(uc)


def describe(tag, s):
    print("  %s pc=%#x nzcv=%#x crc=%#x err=%s" %
          (tag, s["pc"], s["nzcv"], s["crc"], s.get("err")))


def main():
    max_steps = int(sys.argv[1]) if len(sys.argv) > 1 else 30_000_000
    lib, e, mem, pristine, entry = load_env()
    base_regs = [lib.emu64_reg(e, i) for i in range(31)]
    lib.emu64_free(e)
    print("entry=%#x max_steps=%d crc0=%#x" %
          (entry, max_steps, zlib.crc32(pristine)), flush=True)

    # 端点检查：若两侧在 max_steps 内完全一致，则本路径无指令分歧
    sc = run_to(lib, pristine, base_regs, entry, max_steps, "c")
    su = run_to(lib, pristine, base_regs, entry, max_steps, "uc")
    print("end c :", end=" "); describe("", sc)
    print("end uc:", end=" "); describe("", su)
    if not diff_snap(sc, su):
        # 端点一致不等于全程一致：再按网格抽取检查点复核（防止中途分歧后
        # 恰好重新收敛）。10 等分点逐一比对快照。
        bad = None
        for i in range(1, 11):
            k = max_steps * i // 10
            a = run_to(lib, pristine, base_regs, entry, k, "c")
            b = run_to(lib, pristine, base_regs, entry, k, "uc")
            if diff_snap(a, b):
                bad = (k, a, b)
                break
        if bad is None:
            print("TRACE IDENTICAL to max_steps (endpoint + 10 checkpoints)")
            print("RESULT arm=%#x uc=%#x MATCH" % (sc["regs"][0], su["regs"][0]))
            return 0
        print("CHECKPOINT DIVERGENCE at step=%d" % bad[0])
        describe("  a", bad[1]); describe("  b", bad[2])
        # 落入下方二分流程：以该点为端点重设 hi
        su = bad[2]
        sc = bad[1]
        max_steps = bad[0]
        # 继续执行二分（lo 从 0 开始）

    # 二分首个分歧步 k（快照在“执行 k 条指令后”取；单调性成立）
    lo, hi = 0, max_steps
    while lo < hi:
        mid = (lo + hi) // 2
        a = run_to(lib, pristine, base_regs, entry, mid, "c")
        b = run_to(lib, pristine, base_regs, entry, mid, "uc")
        if diff_snap(a, b):
            if os.environ.get("RSA_STEP_DEBUG"):
                print("  diff@%d" % mid, flush=True)
                describe("  a", a); describe("  b", b)
                for j in range(31):
                    if a["regs"][j] != b["regs"][j]:
                        print("    x%-2d a=%#018x b=%#018x" %
                              (j, a["regs"][j], b["regs"][j]))
            hi = mid
        else:
            lo = mid + 1
        if lo % 1048576 == 0 or lo == hi:
            print("  bisect lo=%d hi=%d" % (lo, hi), flush=True)
    k = lo
    print("FIRST DIVERGENCE after %d instructions" % k)
    pre = run_to(lib, pristine, base_regs, entry, k - 1, "c")
    preu = run_to(lib, pristine, base_regs, entry, k - 1, "uc")
    print(" pre-state identical: %s" % (not diff_snap(pre, preu)))
    for tag, s in (("arm", pre), ("uc", preu)):
        describe(tag, s)
        for j in range(31):
            o = (pre if tag == "arm" else preu)
            b = (preu if tag == "arm" else pre)
            if o["regs"][j] != b["regs"][j]:
                print("  x%-2d arm=%#018x uc=%#018x" %
                      (j, pre["regs"][j], preu["regs"][j]))
    print("  pre x0..x10: %s" %
          " ".join("%#x" % pre["regs"][i] for i in range(11)))
    pc = pre["pc"]
    w = int.from_bytes(pristine[pc:pc + 4], "little")
    try:
        import capstone
        md = capstone.Cs(capstone.CS_ARCH_ARM64,
                         capstone.CS_MODE_LITTLE_ENDIAN)
        asm = ""
        for ins in md.disasm(pristine[pc:pc + 4], pc):
            asm = "%s %s" % (ins.mnemonic, ins.op_str)
            break
    except ImportError:
        asm = "(capstone 不可用)"
    print("  culprit insn @%#x: %#010x %s" % (pc, w, asm))
    post = run_to(lib, pristine, base_regs, entry, k, "c")
    postu = run_to(lib, pristine, base_regs, entry, k, "uc")
    for tag, s in (("post-arm", post), ("post-uc", postu)):
        describe(tag, s)
        print("  %s x0..x10: %s" %
              (tag, " ".join("%#x" % s["regs"][i] for i in range(11))))
    # 全内存首个差异（store 型分歧）
    e2, m2 = _mk_c(lib, pristine, base_regs, entry)
    lib.emu64_run(e2, entry, k)
    uc2 = _mk_uc(pristine, base_regs, entry)
    try:
        uc2.emu_start(entry, 0, count=k)
    except Exception:
        pass
    first = None
    n = 0
    for base in range(0, MEMSZ, 1 << 20):
        a = bytes(m2[base:base + (1 << 20)])
        b = bytes(uc2.mem_read(base, 1 << 20))
        if a != b:
            for j in range(len(a)):
                if a[j] != b[j]:
                    n += 1
                    if first is None:
                        first = (base + j, a[j], b[j])
    print("  mem diffs=%d first=%s" % (
        n, ("%#x arm=%#x uc=%#x" % first) if first else "none"))
    return 1


if __name__ == "__main__":
    sys.exit(main())
