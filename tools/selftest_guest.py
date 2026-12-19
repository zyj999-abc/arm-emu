#!/usr/bin/env python3
"""selftest_guest.py — 波28：在 libarmemu 上直接运行 GSI libcrypto.so 的
BORINGSSL_self_test()，无需 Android 启动（秒级迭代）。

做法：手工 ELF 装载器把 PT_LOAD 段映射到基址 0；解码 .relr.dyn（RELATIVE）
与 .rela.plt（JUMP_SLOT）；把 libc/内存导入指向 tools/guest_stubs.c 编译出的
freestanding 桩；设置栈/tpidr，跳到 BORINGSSL_self_test（文件偏移 0x126a38）。
配合 ARMEMU_TRACE_SELFTEST=1 可直接拿到四个子检查与 19 个 KAT 的结果。

用法：ARMEMU_TRACE_SELFTEST=1 python3 tools/selftest_guest.py [--max N]
"""
import argparse
import ctypes
import os
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
SO = os.path.join(ROOT, "build", "w27", "libcrypto.so")
STUBS_O = os.path.join(ROOT, "build", "w28", "guest_stubs.o")
LIB = os.path.join(ROOT, "build", "libarmemu.so")

# 桩各段的宿主装载地址
ST_TEXT = 0x500000
ST_RODATA = 0x504000
ST_DATA = 0x505000
ST_BSS = 0x600000
MEMSZ = 1 << 26


def elf_sections(d):
    e_shoff = struct.unpack_from("<Q", d, 0x28)[0]
    e_shentsize = struct.unpack_from("<H", d, 0x3A)[0]
    e_shnum = struct.unpack_from("<H", d, 0x3C)[0]
    e_shstrndx = struct.unpack_from("<H", d, 0x3E)[0]

    def sh(i):
        o = e_shoff + i * e_shentsize
        return struct.unpack_from("<IIQQQQIIQQ", d, o)

    str_off = sh(e_shstrndx)[4]
    str_size = sh(e_shstrndx)[5]
    tab = d[str_off:str_off + str_size]
    secs = {}
    for i in range(e_shnum):
        nm, typ, fl, addr, off, size, link, info, al, ent = sh(i)
        name = tab[nm:].split(b"\0")[0].decode()
        secs[name] = {"type": typ, "addr": addr, "off": off,
                      "size": size, "link": link, "ent": ent}
    return secs


def elf_syms(d, secs, secname):
    s = secs.get(secname)
    if not s:
        return []
    off, size, ent, link = s["off"], s["size"], s["ent"], s["link"]
    strsec = secs[".dynstr"] if ".dynstr" in secs else None
    # 用节头 link 找字符串表
    e_shoff = struct.unpack_from("<Q", d, 0x28)[0]
    e_shentsize = struct.unpack_from("<H", d, 0x3A)[0]
    so = e_shoff + link * e_shentsize
    stroff = struct.unpack_from("<Q", d, so + 24)[0]
    strsize = struct.unpack_from("<Q", d, so + 32)[0]
    stab = d[stroff:stroff + strsize]
    out = []
    n = size // ent
    for i in range(n):
        o = off + i * ent
        nameoff, info, other, shndx, value, sz = struct.unpack_from("<IBBHQQ", d, o)
        nm = stab[nameoff:].split(b"\0")[0].decode() if nameoff < len(stab) else ""
        out.append((nm, value, info, shndx))
    return out


def load_libcrypto(mem, base=0):
    d = open(SO, "rb").read()
    e_phoff = struct.unpack_from("<Q", d, 0x20)[0]
    e_phentsize = struct.unpack_from("<H", d, 0x36)[0]
    e_phnum = struct.unpack_from("<H", d, 0x38)[0]
    for i in range(e_phnum):
        o = e_phoff + i * e_phentsize
        t, fl = struct.unpack_from("<II", d, o)
        off, va, pa, fsz, msz, al = struct.unpack_from("<QQQQQQ", d, o + 8)
        if t != 1:
            continue
        mem[base + va:base + va + fsz] = d[off:off + fsz]
    return d


def apply_relr(mem, d, secs):
    s = secs[".relr.dyn"]
    data = d[s["off"]:s["off"] + s["size"]]
    where = 0
    i = 0
    n = len(data) // 8
    while i < n:
        entry = struct.unpack_from("<Q", data, i * 8)[0]
        i += 1
        if entry & 1:
            bitmap = entry >> 1
            for j in range(63):
                if bitmap & (1 << j):
                    a = where
                    val = struct.unpack_from("<Q", mem, a)[0]
                    struct.pack_into("<Q", mem, a, val)  # base=0
                where += 8
        else:
            where = entry
            val = struct.unpack_from("<Q", mem, where)[0]
            struct.pack_into("<Q", mem, where, val)
            where += 8


def import_names(d, secs):
    syms = elf_syms(d, secs, ".dynsym")
    return [nm for nm, v, info, shndx in syms if shndx == 0]


def apply_jump_slots(mem, d, secs, resolver):
    s = secs[".rela.plt"]
    data = d[s["off"]:s["off"] + s["size"]]
    syms = elf_syms(d, secs, ".dynsym")
    n = len(data) // 24
    for i in range(n):
        off, info, addend = struct.unpack_from("<QQq", data, i * 24)
        symidx = info >> 32
        nm = syms[symidx][0]
        addr = resolver(nm)
        struct.pack_into("<Q", mem, off, addr)


def patch_stubs_relocs(mem, d, secs):
    """把桩 .o 的 .rela.text 应用到已放置的段上（节符号 → 段基址）。"""
    # 先放置非 .text 段
    ts = secs[".text"]
    mem[ST_TEXT:ST_TEXT + ts["size"]] = d[ts["off"]:ts["off"] + ts["size"]]
    for secname, base in ((".rodata.str1.1", ST_RODATA),
                          (".data", ST_DATA), (".bss", ST_BSS)):
        if secname in secs:
            ss = secs[secname]
            if ss["type"] == 8:      # SHT_NOBITS（.bss）：清零而非拷文件字节
                mem[base:base + ss["size"]] = b"\0" * ss["size"]
            else:
                blob = d[ss["off"]:ss["off"] + ss["size"]]
                mem[base:base + len(blob)] = blob
    # 节索引 → 段基址
    e_shoff = struct.unpack_from("<Q", d, 0x28)[0]
    e_shentsize = struct.unpack_from("<H", d, 0x3A)[0]
    e_shnum = struct.unpack_from("<H", d, 0x3C)[0]
    e_shstrndx = struct.unpack_from("<H", d, 0x3E)[0]
    stro = struct.unpack_from("<Q", d, e_shoff + e_shstrndx * e_shentsize + 24)[0]
    strsz = struct.unpack_from("<Q", d, e_shoff + e_shstrndx * e_shentsize + 32)[0]
    stab = d[stro:stro + strsz]
    secbase_by_idx = {}
    for i in range(e_shnum):
        o = e_shoff + i * e_shentsize
        nm, typ, fl, addr, off, size = struct.unpack_from("<IIQQQQ", d, o)[:6]
        name = stab[nm:].split(b"\0")[0].decode()
        if name in (".text", ".rodata.str1.1", ".data", ".bss"):
            secbase_by_idx[i] = {".text": ST_TEXT, ".rodata.str1.1": ST_RODATA,
                                 ".data": ST_DATA, ".bss": ST_BSS}[name]

    syms = elf_syms(d, secs, ".symtab")
    rs = secs[".rela.text"]
    rdata = d[rs["off"]:rs["off"] + rs["size"]]
    n = len(rdata) // 24
    for i in range(n):
        off, info, addend = struct.unpack_from("<QQq", rdata, i * 24)
        rtype = info & 0xFFFFFFFF
        symidx = info >> 32
        shndx = syms[symidx][3]
        target = secbase_by_idx[shndx] + addend
        pc = ST_TEXT + off
        insn = struct.unpack_from("<I", mem, pc)[0]
        if rtype == 0x113:      # ADR_PREL_PG_HI21
            imm = (target - (pc & ~0xFFF)) >> 12
            insn = (insn & ~(0x3 << 29 | 0x7FFFF << 5)) | ((imm & 3) << 29) | \
                   (((imm >> 2) & 0x7FFFF) << 5)
        elif rtype == 0x115:    # ADD_ABS_LO12_NC
            insn = (insn & ~(0xFFF << 10)) | ((target & 0xFFF) << 10)
        elif rtype == 0x11D:    # LDST32_ABS_LO12_NC
            insn = (insn & ~(0xFFF << 10)) | (((target >> 2) & 0xFFF) << 10)
        elif rtype == 0x11E:    # LDST64_ABS_LO12_NC
            insn = (insn & ~(0xFFF << 10)) | (((target >> 3) & 0xFFF) << 10)
        elif rtype == 0x116:    # LDST8_ABS_LO12_NC
            insn = (insn & ~(0xFFF << 10)) | ((target & 0xFFF) << 10)
        elif rtype == 0x117:    # LDST16_ABS_LO12_NC
            insn = (insn & ~(0xFFF << 10)) | (((target >> 1) & 0xFFF) << 10)
        else:
            raise SystemExit("未处理的桩重定位类型 %#x" % rtype)
        struct.pack_into("<I", mem, pc, insn)


def stub_symbol_map(d, secs):
    m = {}
    for nm, val, info, shndx in elf_syms(d, secs, ".symtab"):
        if shndx == 0 or nm == "" or nm == "stderr":
            continue                # 只取 .text 内已定义函数
        m[nm] = ST_TEXT + val
    return m


def build_stubs():
    subprocess.run(["clang", "--target=aarch64-linux-gnu", "-ffreestanding",
                    "-fno-builtin", "-O1", "-c",
                    os.path.join(HERE, "guest_stubs.c"), "-o", STUBS_O],
                   check=True, cwd=ROOT)
    d = open(STUBS_O, "rb").read()
    secs = elf_sections(d)
    return d, secs, stub_symbol_map(d, secs)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--max", type=lambda x: int(x, 0), default=400_000_000)
    ap.add_argument("--entry", default="0x126a38")
    ap.add_argument("--steps", type=int, default=0)
    ap.add_argument("--engine", default="c", choices=["c", "uc"])
    a = ap.parse_args()

    sd, ssecs, smap = build_stubs()
    lib = ctypes.CDLL(LIB)
    lib.emu64_new.restype = ctypes.c_void_p
    lib.emu64_new.argtypes = [ctypes.c_size_t]
    lib.emu64_mem.restype = ctypes.POINTER(ctypes.c_uint8)
    lib.emu64_mem.argtypes = [ctypes.c_void_p]
    lib.emu64_set_reg.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_uint64]
    lib.emu64_set_sp.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.emu64_run.restype = ctypes.c_int
    lib.emu64_run.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64]
    lib.emu64_last_error.restype = ctypes.c_int
    lib.emu64_last_error.argtypes = [ctypes.c_void_p]
    lib.emu64_cycles.restype = ctypes.c_uint64
    lib.emu64_cycles.argtypes = [ctypes.c_void_p]
    lib.emu64_set_tpidr_el0.argtypes = [ctypes.c_void_p, ctypes.c_uint64]

    e = lib.emu64_new(MEMSZ)
    addr = ctypes.cast(lib.emu64_mem(e), ctypes.c_void_p).value
    mem = (ctypes.c_uint8 * MEMSZ).from_address(addr)

    load_libcrypto(mem, 0)
    ld = open(SO, "rb").read()
    lsecs = elf_sections(ld)
    apply_relr(mem, ld, lsecs)

    zero_stub = 0x710000  # 通用零返回桩（避开桩段/栈/TLS）
    movz_ret = bytes().join([
        (0xD2800000).to_bytes(4, "little"),
        (0xD65F03C0).to_bytes(4, "little"),
    ])
    mem[zero_stub:zero_stub + 8] = movz_ret

    def resolver(name):
        base = name.split("@")[0]
        if base in smap:
            return smap[base]
        return zero_stub

    apply_jump_slots(mem, ld, lsecs, resolver)
    patch_stubs_relocs(mem, sd, ssecs)

    # 波29：实验开关——手工装载器在 check1 的 AES-GCM 段不可保真（见 §26），
    # 直跑完整自检无法到达 check2。置位后把 check1 返回值的 cbz 改成 NOP，
    # 使流程继续进入 check2(RSA)，仅用于隔离 RSA 路径（不改 GSI system.img）。
    if os.environ.get("ARMEMU_SELFTEST_SKIP_CHECK1"):
        struct.pack_into("<I", mem, 0x126a44, 0xD503201F)  # cbz w0,… -> nop
        print("[selftest] skip-check1 patch applied at 0x126a44")

    # 栈 / TLS / 入口
    sp = 0x7F0000
    entry = int(a.entry, 0)
    halt = 0x720000
    save_x0 = 0x740000
    halt_code = [
        (0xF9000000 | (0 << 10) | (21 << 5) | 0).to_bytes(4, "little"),  # str x0,[x21]
        (0xD2800000 | (0x18 << 5) | 0).to_bytes(4, "little"),
        (0xD4000001).to_bytes(4, "little"),
    ]
    mem[halt:halt + 12] = b"".join(halt_code)
    tpidr = 0x800000
    mem[tpidr:tpidr + 0x80] = b"\0" * 0x80

    lib.emu64_set_sp(e, sp)
    lib.emu64_set_reg(e, 21, save_x0)
    lib.emu64_set_reg(e, 30, halt)
    lib.emu64_set_reg(e, 29, sp)   # x29 随意
    lib.emu64_set_tpidr_el0(e, tpidr)

    # 跑 .preinit_array/.init_array（libcrypto 的 CPU 特性/库初始化构造器；
    # 手工装载器不执行它们会导致 EVP_AEAD 方法指针仍为 NULL）。
    for arr in (".preinit_array", ".init_array"):
        if arr not in lsecs:
            continue
        s = lsecs[arr]
        for off in range(0, s["size"], 8):
            fn = struct.unpack_from("<Q", mem, s["addr"] + off)[0]
            if fn == 0:
                continue
            if fn == 0x12979c and entry != 0x126a38:
                # 波29：该构造器前半是库初始化（CRYPTO_library_init=0x88f48 +
                # CPU 特性=0x1297c4），后半才跑 check1/abort。直跑子检查时必须
                # 执行前半，否则 EVP/BN 初始化缺失（实测 check2 两侧都失败）。
                lib.emu64_set_reg(e, 30, halt)
                lib.emu64_run(e, 0x88f48, 2000000)
                lib.emu64_run(e, 0x1297c4, 2000000)
                continue
            lib.emu64_set_reg(e, 30, halt)
            lib.emu64_run(e, fn, 2000000)
    lib.emu64_set_reg(e, 30, halt)
    dbg = lambda a: struct.unpack_from('<Q', mem, a)[0]
    ia = lsecs.get('.init_array')
    print('DBG init_array=%s ptrs=%s' % (ia,
          [hex(struct.unpack_from('<Q', mem, ia['addr']+k*8)[0]) for k in range(ia['size']//8)] if ia else None))
    print('DBG evp=%#x/%#x flag=%#x cycles=%d' % (dbg(0x1764f8), dbg(0x176508), mem[0x176500], lib.emu64_cycles(e)))
    if a.engine == "uc":
        from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
        from unicorn.arm64_const import UC_ARM64_REG_SP, UC_ARM64_REG_PC, \
            UC_ARM64_REG_X0, UC_ARM64_REG_X21, UC_ARM64_REG_X30
        import fpvec_diff as F
        uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        uc.mem_map(0, MEMSZ)
        uc.mem_write(0, bytes(mem[:MEMSZ]))
        uc.reg_write(UC_ARM64_REG_SP, sp)
        uc.reg_write(UC_ARM64_REG_X21, save_x0)
        uc.reg_write(UC_ARM64_REG_X30, halt)

        def stop_at_svc(u, address, size, ud):
            if address == halt + 8:          # 停机码的 svc（保存 x0 之后）
                u.emu_stop()
        uc.hook_add(F.UC_HOOK_CODE, stop_at_svc)
        try:
            # until=0：靠 hook 在停机 svc 处停，确保 str x0,[x21] 已执行
            uc.emu_start(entry, 0, count=2000000000)
        except Exception as ex:
            print("uc exc:", ex)
        saved = struct.unpack_from("<Q", uc.mem_read(save_x0, 8))[0] \
            if False else int.from_bytes(uc.mem_read(save_x0, 8), "little")
        print("UC ret=%#x" % saved)
        return 0
    if a.steps:
        lib.emu64_reg.restype = ctypes.c_uint64
        lib.emu64_reg.argtypes = [ctypes.c_void_p, ctypes.c_int]
        lib.emu64_set_pc(e, entry)
        for k in range(a.steps):
            pc = lib.emu64_pc(e)
            rc1 = lib.emu64_run(e, pc, 1)
            print("step %d pc=%#x rc=%d x0=%#x x19=%#x" % (
                k, pc, rc1, lib.emu64_reg(e, 0), lib.emu64_reg(e, 19)))
            if lib.emu64_last_error(e):
                break
        return 0
    rc = lib.emu64_run(e, entry, a.max)
    lib.emu64_reg.restype = ctypes.c_uint64
    lib.emu64_reg.argtypes = [ctypes.c_void_p, ctypes.c_int]
    saved = struct.unpack_from("<Q", mem, save_x0)[0]
    print("rc=%d err=%d cycles=%d ret=%#x" % (
        rc, lib.emu64_last_error(e), lib.emu64_cycles(e), saved))
    return 0


if __name__ == "__main__":
    sys.exit(main())
