#!/usr/bin/env python3
"""refmodel.py — ARM64 v0.2 子集的独立参考执行模型（含 L2 设备模型）

与 core/arm64.c + core/machine.c 相互独立实现，用于差分测试：
同一二进制、同一外设状态机，逐步/整体比较 寄存器/内存/输出/中断行为。
"""
import hashlib
import struct


class RefError(Exception):
    pass


def _s64(v):
    return v - (1 << 64) if v >> 63 else v


def _fld(w, hi, lo):
    return (w >> lo) & ((1 << (hi - lo + 1)) - 1)


# ---------------- 设备模型 ----------------
class PL011:
    DR, FR, IBRD, FBRD, LCRH, CR, IMSC, RIS, MIS, ICR = (
        0x00, 0x18, 0x24, 0x28, 0x2C, 0x30, 0x38, 0x3C, 0x40, 0x44)

    def __init__(self, e, out_cb=None):
        self.e = e
        self.rx = []
        self.imsc = 0
        self.cr = 0
        self.ris = 0
        self.out_cb = out_cb

    def read(self, off):
        if off == self.DR:
            ch = self.rx.pop(0) if self.rx else 0
            if not self.rx:
                self.ris &= ~1
            return ch
        if off == self.FR:
            return 0x10 if not self.rx else 0
        if off == self.CR:
            return self.cr
        if off == self.IMSC:
            return self.imsc
        if off == self.RIS:
            return self.ris
        if off == self.MIS:
            return self.ris & self.imsc
        return 0

    def write(self, off, val):
        if off == self.DR:
            s = chr(val & 0xFF)
            if self.out_cb:
                self.out_cb(s)
        elif off == self.CR:
            self.cr = val
        elif off == self.IMSC:
            self.imsc = val & 0xF
        elif off == self.ICR:
            self.ris &= ~(val & 0xF)

    def putc(self, ch):
        if len(self.rx) < 256:
            self.rx.append(ch)
            self.ris |= 1


class SP804:
    LOAD, VALUE, CTRL, INTCLR, RIS, MIS, BGLOAD = 0x00, 0x04, 0x08, 0x0C, 0x10, 0x14, 0x18
    ENABLE, PERIOD, IRQENA = 1 << 7, 1 << 6, 1 << 5

    def __init__(self, e):
        self.e = e
        self.load = self.value = self.control = self.bgload = 0
        self.last_cycles = 0
        self.expired = False
        self.ris = 0

    def tick(self, now):
        if not (self.control & self.ENABLE):
            self.last_cycles = now
            return
        elapsed = now - self.last_cycles
        self.last_cycles = now
        if self.value == 0 or elapsed == 0:
            return
        if elapsed < self.value:
            self.value -= elapsed
            return
        if self.control & self.PERIOD:
            self.value = self.load if self.load else 1
        else:
            self.value = 0
            self.control &= ~self.ENABLE
        self.expired = True

    def read(self, off):
        return {self.LOAD: self.load, self.VALUE: self.value,
                self.CTRL: self.control, self.BGLOAD: self.bgload,
                self.RIS: self.ris}.get(off, 0)

    def write(self, off, val):
        if off == self.LOAD:
            self.load = val
        elif off == self.VALUE:
            self.value = val
        elif off == self.BGLOAD:
            self.bgload = val
        elif off == self.CTRL:
            self.control = val
            self.last_cycles = self.e.cycles
            if (val & self.ENABLE) and self.value == 0:
                self.value = self.load if self.load else 1

    @property
    def mis(self):
        return self.ris if (self.control & self.IRQENA) else 0


class GICv2:
    def __init__(self, e):
        self.e = e
        self.ctlr = 0
        self.pmr = 0
        self.bpr = 0
        self.priority = [0] * 128
        self.enable = [0] * 4
        self.pending = [0] * 4
        self.active = [0] * 4
        self.prev_line = 0

    def signal(self):
        best = None
        for i in range(128):
            if not (self.pending[i >> 5] >> (i & 31)) & 1:
                continue
            if not (self.enable[i >> 5] >> (i & 31)) & 1:
                continue
            if self.priority[i] < self.pmr:
                continue
            if best is None or i < best:
                best = i
        line = 1 if (best is not None and (self.ctlr & 1)) else 0
        if line and not self.prev_line:
            self.e.irq_pending = True
        self.prev_line = line
        return best

    def set_pending(self, i):
        if 0 <= i < 128:
            self.pending[i >> 5] |= 1 << (i & 31)
            self.signal()

    def clear_pending(self, i):
        if 0 <= i < 128:
            self.pending[i >> 5] &= ~(1 << (i & 31))
            self.signal()

    # GICD
    def d_read(self, off):
        if off == 0x000:
            return self.ctlr
        if off == 0x004:
            return (1 << 5) | 0x0900
        if 0x400 <= off < 0x500:
            return self.priority[(off - 0x400) // 4]
        if 0x100 <= off < 0x180:
            return self.enable[(off - 0x100) // 4]
        if 0x200 <= off < 0x280:
            return self.pending[(off - 0x200) // 4]
        return 0

    def d_write(self, off, val):
        if off == 0x000:
            self.ctlr = val
            self.signal()
        elif 0x400 <= off < 0x500:
            self.priority[(off - 0x400) // 4] = val
        elif 0x100 <= off < 0x180:
            self.enable[(off - 0x100) // 4] |= val
            self.signal()
        elif 0x180 <= off < 0x200:
            self.enable[(off - 0x180) // 4] &= ~val
            self.signal()
        elif 0x280 <= off < 0x300:
            self.pending[(off - 0x280) // 4] &= ~val
            self.signal()

    # GICC
    def c_read(self, off):
        best = self._best()
        if off == 0x00:
            return self.ctlr
        if off == 0x04:
            return self.pmr
        if off == 0x08:
            return self.bpr
        if off == 0x0C:  # IAR
            if best is not None:
                self.active[best >> 5] |= 1 << (best & 31)
                return best
            return 1023
        if off == 0x10:
            return 0
        if off == 0x14:
            return 0
        if off == 0x18:
            return best if best is not None else 1023
        return 0

    def _best(self):
        best = None
        for i in range(128):
            if ((self.pending[i >> 5] >> (i & 31)) & 1) and \
               ((self.enable[i >> 5] >> (i & 31)) & 1) and \
               self.priority[i] >= self.pmr:
                if best is None or i < best:
                    best = i
        return best

    def c_write(self, off, val):
        if off == 0x00:
            self.ctlr = val
            self.signal()
        elif off == 0x04:
            self.pmr = val & 0xFF
            self.signal()
        elif off == 0x08:
            self.bpr = val & 7
        elif off == 0x10:  # EOIR：仅结束 active；pending 为电平源状态
            i = val & 127
            self.active[i >> 5] &= ~(1 << (i & 31))
            self.signal()


UART_IRQ = 33
TIMER0_IRQ = 36


class DefaultMachine:
    """与 core/machine.c 相同布局与语义的默认机器"""

    def __init__(self, e, uart_base=0x09000000, timer_base=0x0A004000,
                 gicd_base=0x08000000, gicc_base=0x08010000):
        self.e = e
        self.uart = PL011(e, out_cb=getattr(e, "out_cb", None))
        self.t = [SP804(e), SP804(e)]
        self.gic = GICv2(e)
        self.regions = [
            (uart_base, uart_base + 0x1000, self._uart_rd, self._uart_wr),
            (timer_base, timer_base + 0x100, self._tim_rd(0), self._tim_wr(0)),
            (timer_base + 0x100, timer_base + 0x200, self._tim_rd(1), self._tim_wr(1)),
            (gicd_base, gicd_base + 0x1000, self._gicd_rd, self._gicd_wr),
            (gicc_base, gicc_base + 0x1000, self._gicc_rd, self._gicc_wr),
        ]
        e.machine = self

    def step_hook(self):
        e = self.e
        now = e.cycles
        for idx, t in enumerate(self.t):
            t.tick(now)
            if t.expired:
                t.expired = False
                t.ris = 1
        if (self.t[0].control & SP804.IRQENA) and self.t[0].ris:
            self.gic.set_pending(TIMER0_IRQ)
        if self.uart.rx and (self.uart.imsc & 1):
            self.gic.set_pending(UART_IRQ)
        elif not self.uart.rx:
            self.gic.clear_pending(UART_IRQ)

    # ---- region handlers ----
    def find(self, addr, n):
        for start, end, rd, wr in self.regions:
            if start <= addr and addr + n <= end:
                return rd, wr, addr - start
        return None

    def _uart_rd(self, off):
        return self.uart.read(off)

    def _uart_wr(self, off, val):
        self.uart.write(off, val & 0xFFFFFFFF)

    def _tim_rd(self, idx):
        t = self.t[idx]

        def rd(off):
            if off == SP804.RIS:
                return t.ris
            if off == SP804.MIS:
                return t.mis
            return t.read(off)
        return lambda off: rd(off)

    def _tim_wr(self, idx):
        t = self.t[idx]

        def wr(off, val):
            if off == SP804.INTCLR:
                t.ris = 0
                self.gic.clear_pending(TIMER0_IRQ if idx == 0 else 37)
                return
            t.write(off, val & 0xFFFFFFFF)
        return lambda off, val: wr(off, val)

    def _gicd_rd(self, off):
        return self.gic.d_read(off)

    def _gicd_wr(self, off, val):
        self.gic.d_write(off, val & 0xFFFFFFFF)

    def _gicc_rd(self, off):
        return self.gic.c_read(off)

    def _gicc_wr(self, off, val):
        self.gic.c_write(off, val & 0xFFFFFFFF)


# ---------------- 参考执行模型 ----------------
class RefModel:
    def __init__(self, memsize=1 << 20, with_machine=True):
        self.mem = bytearray(memsize)
        self.x = [0] * 32
        # AdvSIMD/FP：32 × 128 位向量寄存器 + FPCR/FPSR
        self.fregs = [bytearray(16) for _ in range(32)]
        self.fpcr = 0
        self.fpsr = 0
        self.pc = 0
        self.sp = memsize
        self.nzcv = 0
        self.el = 1
        self.daif = 0
        self.spsr = {1: 0, 2: 0}
        self.elr = {1: 0, 2: 0}
        self.sysregs = {"sctlr_el1": 0, "tcr_el1": 0, "ttbr0_el1": 0, "ttbr1_el1": 0,
                        "mair_el1": 0, "vbar_el1": 0, "cntfrq_el0": 0, "cntpct_el0": 0,
                        "cntvct_el0": 0, "sp_el0": 0, "hcr_el2": 0, "sctlr_el2": 0,
                        "vbar_el2": 0, "vttbr_el2": 0, "cnthctl_el2": 0,
                        "midr_el1": 0x410FD080, "mpidr_el1": 0x80000000,
                        "id_aa64pfr0_el1": 0x1111, "id_aa64isar0_el1": 0x1120,
                        "id_aa64mmfr0_el1": 0x21, "ctr_el0": 0,
                        "cntvoff_el2": 0, "id_aa64dfr0_el1": 0, "pmcr_el0": 0,
                        "pmbidr_el1": 0, "pmscr_el2": 0, "dczid_el0": 0x04}
        self.cycles = 0
        self.irq_pending = False
        self.fiq_pending = False
        self.out = []
        self.out_cb = lambda s: self.out.append(s)
        self.machine = None
        if with_machine:
            DefaultMachine(self)

    # --- 内存（MMIO 优先） ---
    def _xlate(self, addr):
        # L3.2 恒等映射直通：内核高地址 VA 按 PA = VA & 0x7FFFFFFF 直通
        return (addr & 0x7FFFFFFF) if addr >= 0xFFFF800000000000 else addr

    def _rd(self, addr, n):
        addr = self._xlate(addr)
        if self.machine:
            hit = self.machine.find(addr, n)
            if hit:
                rd, _, off = hit
                return rd(off) & ((1 << (8 * n)) - 1)
        if addr + n > len(self.mem):
            raise RefError("mem read fault")
        return int.from_bytes(self.mem[addr:addr + n], "little")

    def _wr(self, addr, n, val):
        addr = self._xlate(addr)
        if self.machine:
            hit = self.machine.find(addr, n)
            if hit:
                _, wr, off = hit
                wr(off, val)
                return
        if addr + n > len(self.mem):
            raise RefError("mem write fault")
        self.mem[addr:addr + n] = (val & ((1 << (8 * n)) - 1)).to_bytes(n, "little")

    def load(self, blob, addr):
        self.mem[addr:addr + len(blob)] = blob

    # --- 异常 ---
    def take_exception(self, is_irq):
        cur = self.el
        self.spsr[cur] = ((self.nzcv & 0xF) << 28) | ((self.daif & 0xF) << 6) | cur
        self.elr[cur] = self.pc
        self.el = 1
        self.pc = self.sysregs["vbar_el1"] + (0x280 if is_irq else 0x200)
        self.daif |= 0x2 if is_irq else 0x1

    # --- 条件码 ---
    def _cond(self, c):
        n, z, cc, v = (self.nzcv >> 3) & 1, (self.nzcv >> 2) & 1, (self.nzcv >> 1) & 1, self.nzcv & 1
        return [z == 1, z == 0, cc == 1, cc == 0, n == 1, n == 0, v == 1, v == 0,
                cc == 1 and z == 0, cc == 0 or z == 1, n == v, n != v,
                z == 0 and n == v, z == 1 or n != v, True][c]

    @staticmethod
    def _shift(v, typ, amt, width):
        mask = (1 << width) - 1
        v &= mask
        if typ == 0:
            v <<= amt
        elif typ == 1:
            v >>= amt
        elif typ == 2:
            sign = 1 << (width - 1)
            sv = v | (~mask) if v & sign else v
            v = (sv >> amt) & mask
        elif typ == 3:
            amt %= width
            v = (v >> amt) | (v << (width - amt))
        return v & mask

    def step(self):
        # L3.2 恒等映射直通：内核高地址 VA 按 PA = VA & 0x7FFFFFFF 直通
        if self.pc + 4 > len(self.mem):
            raise RefError("fetch fault")
        w = struct.unpack_from("<I", self.mem, self.pc)[0]
        nxt = self.pc + 4
        sf = w >> 31
        width = 64 if sf else 32
        mask = (1 << width) - 1

        def R(r):
            return 0 if r == 31 else self.x[r]

        def W(r, v):
            if r != 31:
                self.x[r] = v & mask

        def B(r):   # 访存基址寄存器：31 = SP（非零寄存器）
            return self.sp if r == 31 else self.x[r]

        def BW(r, v):
            if r == 31:
                self.sp = v & 0xFFFFFFFFFFFFFFFF
            else:
                self.x[r] = v & mask

        def flags_add(a, b, res):
            self.nzcv = (8 if res >> (width - 1) else 0) | (4 if res == 0 else 0) \
                | (2 if res < a else 0) \
                | (1 if ((a ^ ~b) & (a ^ res)) >> (width - 1) else 0)

        def flags_sub(a, b, res):
            self.nzcv = (8 if res >> (width - 1) else 0) | (4 if res == 0 else 0) \
                | (2 if a >= b else 0) \
                | (1 if ((a ^ b) & (a ^ res)) >> (width - 1) else 0)

        if w == 0xD503201F:
            self.pc = nxt
            return
        if (w & 0xFFFFF000) in (0xD5033000, 0xD5032000):  # 屏障/hint：nop 语义
            self.pc = nxt
            return
        # AdvSIMD/FP 族：独立参考执行器（tools/simd_ref.py，延迟导入避免环）
        import simd_ref
        if simd_ref.exec_insn(self, w):
            self.pc = nxt
            return
        if (w & 0xFFE0001F) == 0xD4000001:  # SVC semihosting
            op, arg = self.x[0], self.x[1]
            if op == 0x04:
                s = b""
                a = arg
                while self.mem[a]:
                    s += bytes([self.mem[a]])
                    a += 1
                self.out.append(s.decode(errors="replace"))
            elif op == 0x18:
                self.halted = True
                self.pc = 0
                return
            self.pc = nxt
            return
        if (w & 0xFFC00000) == 0xD5000000:  # MSR/MRS 空间
            if (w >> 16) == 0xD503 and ((w >> 12) & 0xF) == 4:   # DAIFSet/Clr 立即数形式
                op2, imm = (w >> 5) & 7, (w >> 8) & 0xF
                if op2 == 6:
                    self.daif |= imm
                elif op2 == 7:
                    self.daif &= ~imm
                else:
                    raise RefError("bad pstatefield op")
                self.pc = nxt
                return
            # AT/DC/IC/TLBI 系统维护指令（op0=01, L=0）：nop 语义
            if ((w >> 21) & 1) == 0 and ((w >> 19) & 3) == 1:
                self.pc = nxt
                return
            is_mrs = (w >> 21) & 1
            pat = w & 0xFFFFFFE0
            table = {"sctlr_el1": (0xD5381000, 0xD5181000), "tcr_el1": (0xD5382040, 0xD5182040),
                     "ttbr0_el1": (0xD5382000, 0xD5182000), "ttbr1_el1": (0xD5382020, 0xD5182020),
                     "mair_el1": (0xD538A200, 0xD518A200), "vbar_el1": (0xD538C000, 0xD518C000),
                     "cntfrq_el0": (0xD53BE000, 0xD51BE000), "cntpct_el0": (0xD53BE020, None),
                     "cntvct_el0": (0xD53BE040, None), "sp_el0": (0xD5384100, 0xD5184000),
                     "elr_el1": (0xD5384020, 0xD5184020), "spsr_el1": (0xD5384000, None),
                     "currentel": (0xD5384240, None), "hcr_el2": (0xD53C1100, 0xD51C1100),
                     "sctlr_el2": (0xD53C1000, 0xD51C1000), "vbar_el2": (0xD53CC000, 0xD51CC000),
                     "vttbr_el2": (0xD53C2100, 0xD51C2100), "cnthctl_el2": (0xD53CE100, 0xD51CE100),
                     "daif": (0xD53B4220, 0xD51B4220),
                     "midr_el1": (0xD5380000, None), "mpidr_el1": (0xD53800A0, None),
                     "id_aa64pfr0_el1": (0xD5380400, None),
                     "id_aa64isar0_el1": (0xD5380600, None),
                     "id_aa64mmfr0_el1": (0xD5380700, None),
                     "ctr_el0": (0xD53B0020, None),
                     "cntvoff_el2": (None, 0xD51CE060),
                     "id_aa64dfr0_el1": (0xD5380500, None),
                     "pmcr_el0": (0xD53B9C00, 0xD51B9C00),
                     "pmbidr_el1": (0xD5389AE0, None),
                     "pmscr_el2": (None, 0xD51C9900),
                     "mdcr_el2": (None, 0xD51C1120),
                     "id_aa64mmfr1_el1": (0xD5380720, None),
                     "lorc_el1": (None, 0xD518A460),
                     "icc_sre_el2": (0xD53CC9A0, 0xD51CC9A0),
                     "ich_hcr_el2": (None, 0xD51CCB00),
                     "hstr_el2": (None, 0xD51C1160),
                     "vpidr_el2": (0xD53C0000, 0xD51C0000),
                     "vmpidr_el2": (0xD53C00A0, 0xD51C00A0),
                     "cptr_el2": (0xD53C1140, 0xD51C1140),
                     "cpacr_el1": (0xD5381040, 0xD5181040),
                     "mdscr_el1": (0xD5300240, 0xD5100240),
                     "pmuserenr_el0": (0xD53B9E00, 0xD51B9E00),
                     "amuserenr_el0": (0xD53BD260, 0xD51BD260),
                     "tpidr_el2": (0xD53CD040, 0xD51CD040),
                     "disr_el1": (0xD538C120, 0xD518C120),
                     "apiakeylo_el1": (None, 0xD5182100),
                     "apiakeyhi_el1": (None, 0xD5182120),
                     "dczid_el0": (0xD53B00E0, None),
                     "elr_el2": (0xD53C4020, 0xD51C4020),
                     "spsr_el2": (0xD53C4000, 0xD51C4000)}
            hit = None
            for name, (m, ms) in table.items():
                if pat in ((m & 0xFFFFFFE0) if m else -1, (ms & 0xFFFFFFE0) if ms else -1):
                    hit = (name, m, ms)
            if not hit:
                raise RefError(f"未知 sysreg 编码 {w:08X}")
            name, _, ms = hit
            rt = w & 31
            if is_mrs:
                if name == "currentel":
                    W(rt, self.el << 2)
                elif name == "daif":
                    W(rt, self.daif)
                elif name == "elr_el1":
                    W(rt, self.elr[1])
                else:
                    W(rt, self.sysregs.get(name, 0))
            else:
                v = R(rt)
                if name == "daif":
                    self.daif = v & 0xF
                elif name == "elr_el1":
                    self.elr[1] = v
                else:
                    self.sysregs[name] = v
            self.pc = nxt
            return
        if w == 0xD69F03E0:  # ERET
            s = self.spsr[self.el]
            m = s & 0xF
            self.nzcv = (s >> 28) & 0xF
            self.daif = (s >> 6) & 0xF
            # SPSR.M[3:2] 编码异常级：0b00=EL0（回落 EL1），0b01=EL1，0b10=EL2
            el_new = (m >> 2) & 3
            self.el = el_new if el_new else 1
            self.pc = self.elr[self.el]
            return
        if (w & 0xFFFFFC00) == 0xD61F0000:
            self.pc = R((w >> 5) & 31)
            return
        if (w & 0xFFFFFC00) == 0xD65F0000:
            self.pc = R((w >> 5) & 31)
            return
        if (w & 0x7C000000) == 0x14000000:
            imm = _fld(w, 25, 0)
            if imm & 0x2000000:
                imm -= 0x4000000
            if (w >> 31) & 1:  # BL=100101，B=000101：区分位是 bit31
                self.x[30] = nxt
            self.pc += imm * 4
            return
        if (w & 0xFF000010) == 0x54000000:
            imm = _fld(w, 23, 5)
            if imm & 0x40000:
                imm -= 0x80000
            self.pc = self.pc + imm * 4 if self._cond(w & 0xF) else nxt
            return
        key = (w >> 24) & 0xFF
        if key in (0x34, 0x35, 0xB4, 0xB5):
            rt = w & 31
            v = R(rt)
            imm = _fld(w, 23, 5)
            if imm & 0x40000:
                imm -= 0x80000
            take = (v != 0) if (key & 1) else (v == 0)
            self.pc = self.pc + imm * 4 if take else nxt
            return
        if (w & 0x3F000000) == 0x18000000:  # LDR (literal)
            off = _fld(w, 23, 5)
            if off & 0x40000:
                off -= 0x80000
            rt = w & 31
            is64 = (w >> 30) & 1
            nbytes = 8 if is64 else 4
            v = self._rd(self._xlate(self.pc + off * 4), nbytes)
            if not is64:
                v &= 0xFFFFFFFF
            W(rt, v)
            self.pc = nxt
            return
        if ((w >> 24) & 0x7F) in (0x36, 0x37, 0x3E, 0x3F):  # TBZ / TBNZ
            nz = ((w >> 24) & 1)
            bit = ((w >> 31) << 5) | _fld(w, 23, 19)
            imm = _fld(w, 18, 5)
            if imm & 0x2000:
                imm -= 0x4000
            v = R(w & 31)
            take = ((v >> bit) & 1) if nz else (not (v >> bit) & 1)
            self.pc = self.pc + imm * 4 if take else nxt
            return
        if ((w >> 23) & 0x3F) == 0x25:
            opc = (w >> 29) & 3
            hw = (w >> 21) & 3
            rd = w & 31
            v = (_fld(w, 20, 5) << (16 * hw)) & mask
            if opc == 2:
                W(rd, v)
            elif opc == 3:
                W(rd, (R(rd) & ~(0xFFFF << (16 * hw)) & mask) | v)
            self.pc = nxt
            return
        if ((w >> 24) & 0x1F) == 0x0B or ((w >> 23) & 0x3F) == 0x22:
            if ((w >> 23) & 0x3F) == 0x22:
                op = (w >> 30) & 1
                s = (w >> 29) & 1
                sh = 12 if (w >> 23) & 1 else 0
                b = _fld(w, 21, 10) << sh
                rn = _fld(w, 9, 5)
                rd = w & 31
                a = R(rn)
            else:
                op = (w >> 30) & 1
                s = (w >> 29) & 1
                st = (w >> 22) & 3
                rm = _fld(w, 20, 16)
                amt = _fld(w, 15, 10)
                rn = _fld(w, 9, 5)
                rd = w & 31
                a = R(rn)
                b = self._shift(R(rm), st, amt, width)
            res = (a + b) & 0xFFFFFFFFFFFFFFFF if op == 0 else (a - b) & 0xFFFFFFFFFFFFFFFF
            res &= mask
            if s:
                (flags_add if op == 0 else flags_sub)(a & mask, b & mask, res)
            W(rd, res)
            self.pc = nxt
            return
        if ((w >> 24) & 0x1F) == 0x0A:
            opc = (w >> 29) & 3
            st = (w >> 22) & 3
            inv = (w >> 21) & 1
            rm = _fld(w, 20, 16)
            amt = _fld(w, 15, 10)
            rn = _fld(w, 9, 5)
            rd = w & 31
            b = self._shift(R(rm), st, amt, width)
            if inv:
                b = ~b
            a = R(rn)
            res = (a & b) if opc in (0, 3) else (a | b) if opc == 1 else (a ^ b)
            if opc == 3:
                self.nzcv = (8 if res >> (width - 1) else 0) | (4 if res == 0 else 0)
            W(rd, res)
            self.pc = nxt
            return
        if ((w >> 24) & 0x1F) == 0x12:  # 逻辑立即数（bitmask immediate）
            opc = (w >> 29) & 3
            nbit = (w >> 22) & 1
            immr, imms = _fld(w, 22, 16), _fld(w, 15, 10)
            rn, rd = _fld(w, 9, 5), w & 31
            # DecodeBitMasks：len = N:~imms 的最高置位位置
            pat = (nbit << 6) | ((~imms) & 0x3F)
            ln = pat.bit_length() - 1
            if ln < 1:
                raise RefError("bad bitmask imm")
            levels = (1 << ln) - 1
            s, r = imms & levels, immr & levels
            if s == levels:
                raise RefError("bad bitmask imm")
            esize = 1 << ln
            welem = (1 << (s + 1)) - 1
            wrot = ((welem >> r) | (welem << (esize - r))) & (esize - 1)
            wmask = 0
            for i in range(0, width, esize):
                wmask |= wrot << i
            a = R(rn)
            res = (a & wmask) if opc in (0, 3) else (a | wmask) if opc == 1 else (a ^ wmask)
            if opc == 3:
                self.nzcv = (8 if res >> (width - 1) else 0) | (4 if res == 0 else 0)
            if rd != 31:
                W(rd, res)
            self.pc = nxt
            return
        if ((w >> 23) & 0x3F) == 0x26:  # 位域组 UBFM/SBFM/BFM
            opc = (w >> 29) & 3
            imr, ims = _fld(w, 21, 16), _fld(w, 15, 10)
            rn, rd = _fld(w, 9, 5), w & 31
            src = R(rn) & mask
            msk = mask if ims == width - 1 else (1 << (ims + 1)) - 1
            if ims + 1 == imr:
                res = (src << imr) & mask
            else:
                extract = (src >> imr) & ((1 << (ims - imr + 1)) - 1)
                if opc == 2:      # UBFM
                    res = extract
                elif opc == 0:    # SBFM：按位域最高位符号扩展
                    sb = ims - imr
                    res = (extract | (mask ^ ((1 << (sb + 1)) - 1))) if (extract >> sb) & 1 else extract
                else:             # BFM：按位替换（imms 为绝对位位置）
                    res = (R(rd) & ~msk) | ((src >> imr) & msk)
            W(rd, res)
            self.pc = nxt
            return
        if ((w >> 23) & 0x3F) == 0x27:  # EXTR（ROR 立即数变体）
            imr = _fld(w, 21, 16)
            rm, rn, rd = _fld(w, 20, 16), _fld(w, 9, 5), w & 31
            hi, lo = R(rn), R(rm)
            if imr:
                res = ((hi << (width - imr)) | (lo >> imr)) & mask
            else:
                res = lo
            W(rd, res)
            self.pc = nxt
            return
        if ((w >> 24) & 0x7E) == 0x7A and not ((w >> 10) & 1):  # CCMP/CCMN
            is_n = ((w >> 30) & 1) == 0
            is_imm = ((w >> 11) & 1) == 1
            cond = (w >> 12) & 0xF
            nzcv = w & 0xF
            rn = _fld(w, 9, 5)
            if not self._cond(cond):
                self.nzcv = nzcv
            else:
                a = R(rn) & mask
                b = (_fld(w, 20, 16) if is_imm else R(_fld(w, 20, 16)) & mask)
                if is_n:      # ADDS 语义
                    flags_add(a, b, (a + b) & mask)
                else:         # SUBS 语义
                    flags_sub(a, b, (a - b) & mask)
            self.pc = nxt
            return
        if ((w >> 21) & 0x7FF) in (0x6D6, 0x2D6) and ((w >> 10) & 0x3F) <= 4:  # CLZ/REV/RBIT
            op6 = (w >> 10) & 0x3F
            rn, rd = _fld(w, 9, 5), w & 31
            a = R(rn) & mask
            if op6 == 4:      # CLZ
                res = 0
                for i in range(width - 1, -1, -1):
                    if a & (1 << i):
                        break
                    res += 1
            elif op6 == 3:    # REV
                res = int.from_bytes(a.to_bytes(width // 8, "big"), "little")
            elif op6 == 2:    # REV32
                res = 0
                for i in range(0, width, 32):
                    res |= ((a >> i) & 0xFFFF) << (width - 32 - i)
            elif op6 == 1:    # REV16
                res = 0
                for i in range(0, width, 16):
                    res |= ((a >> i) & 0xFFFF) << (width - 16 - i)
            elif op6 == 0:    # RBIT
                res = int(bin(a)[2:].zfill(width)[::-1], 2) if a else 0
            else:
                raise RefError("bad data-proc-1 op")
            W(rd, res)
            self.pc = nxt
            return
        if ((w >> 21) & 0x7FF) in (0x4D6, 0xD6) and 8 <= ((w >> 10) & 0x3F) < 12:  # LSLV/LSRV/ASRV/RORV
            op = (w >> 10) & 3
            rm, rn, rd = _fld(w, 20, 16), _fld(w, 9, 5), w & 31
            a = R(rn) & mask
            amt = R(rm) & (width - 1)
            if op == 0:
                res = (a << amt) & mask
            elif op == 1:
                res = a >> amt
            elif op == 2:
                sa = _s64(a << (64 - width)) >> (64 - width)
                res = (sa >> amt) & mask
            else:
                res = ((a >> amt) | (a << (width - amt))) & mask if amt else a
            W(rd, res)
            self.pc = nxt
            return
        if (w & 0x7F800000) == 0x1A800000 or (w & 0x7F800000) == 0x1E800000:  # CSEL 族
            op = (w >> 10) & 3
            cond = (w >> 12) & 0xF
            rn, rm, rd = _fld(w, 9, 5), _fld(w, 20, 16), w & 31
            taken = self._cond(cond)
            b = R(rm) & mask
            res = R(rn) & mask if taken else b
            if op == 1 and not taken:
                res = (b + 1) & mask
            elif op == 2 and not taken:
                res = (~b) & mask
            elif op == 3 and not taken:
                res = (~b + 1) & mask
            W(rd, res)
            self.pc = nxt
            return
        if ((w & 0xFFE00C00) == 0xF8200800 or (w & 0xFFE00C00) == 0xB8200800):  # 寄存器偏移
            size = (w >> 30) & 3
            opc = (w >> 22) & 3
            rm, rn, rt = _fld(w, 20, 16), _fld(w, 9, 5), w & 31
            option, sbit = (w >> 13) & 7, (w >> 12) & 1
            nbytes = 1 << size if size != 2 else 4
            off = R(rm) & mask
            if option == 3:            # LSL
                if sbit:
                    off <<= size if size == 3 else (2 if size == 2 else 0)
            elif option in (2, 6):     # UXTW / SXTW
                off &= 0xFFFFFFFF
                if option == 6 and off & 0x80000000:
                    off |= ~0
                if sbit:
                    off <<= size if size == 3 else (2 if size == 2 else 0)
            elif option == 7:          # SXTX
                if sbit:
                    off <<= size if size == 3 else (2 if size == 2 else 0)
            else:
                raise RefError("bad reg-offset option")
            addr = self._xlate(B(rn) + off) & 0xFFFFFFFFFFFFFFFF
            if opc == 1:
                v = int.from_bytes(b"".join(self.mem[a:a+1] for a in range(addr, addr+nbytes)), "little")
                if size == 2:
                    v &= 0xFFFFFFFF
                W(rt, v)
            else:
                v = R(rt)
                if nbytes == 4:
                    v &= 0xFFFFFFFF
                for i in range(nbytes):
                    self.mem[addr + i] = (v >> (8 * i)) & 0xFF
            self.pc = nxt
            return
        if ((w >> 24) & 0x3F) == 0x38 and not (w >> 26) & 1:  # imm9：pre/post/unscaled
            size = (w >> 30) & 3
            opc = (w >> 22) & 3
            rn, rt = _fld(w, 9, 5), w & 31
            imm9 = _fld(w, 20, 12)
            if imm9 & 0x100:
                imm9 -= 0x200
            mode = (w >> 10) & 3
            nbytes = 1 << size if size != 2 else 4
            addr = self._xlate(B(rn))
            if mode == 3:
                addr += imm9
            if opc == 1:
                v = int.from_bytes(b"".join(self.mem[a:a+1] for a in range(addr, addr+nbytes)), "little")
                if size == 2:
                    v &= 0xFFFFFFFF
                W(rt, v)
            elif opc == 0:
                v = R(rt)
                if nbytes == 4:
                    v &= 0xFFFFFFFF
                for i in range(nbytes):
                    self.mem[addr + i] = (v >> (8 * i)) & 0xFF
            else:
                raise RefError("bad ldr/str imm9 opc")
            if mode == 0:
                BW(rn, B(rn) + imm9)
            elif mode == 3:
                BW(rn, addr)
            self.pc = nxt
            return
        if ((w >> 21) & 0xFF) == 0xD8 and _fld(w, 15, 10) == 0x1F:
            rd, rn, rm = w & 31, _fld(w, 9, 5), _fld(w, 20, 16)
            W(rd, (R(rn) * R(rm)) & mask)
            self.pc = nxt
            return
        if ((w >> 21) & 0xFF) == 0xD6:
            rd, rn, rm = w & 31, _fld(w, 9, 5), _fld(w, 20, 16)
            a, b = R(rn) & mask, R(rm) & mask
            sub = (w >> 10) & 3
            if b == 0:
                res = 0
            elif sub == 2:
                res = a // b
            elif sub == 3:
                sa = _s64(a << (64 - width)) >> (64 - width)
                sb = _s64(b << (64 - width)) >> (64 - width)
                q = abs(sa) // abs(sb)
                res = (-q if (sa < 0) != (sb < 0) else q) & mask
            else:
                raise RefError("bad div op")
            W(rd, res)
            self.pc = nxt
            return
        if ((w >> 27) & 7) == 5 and not (w >> 26) & 1:
            # LDP/STP 寄存器对：mode 01=post 10=offset 11=pre
            sf = (w >> 31) & 1
            L = (w >> 22) & 1
            mode = (w >> 23) & 3
            rn = _fld(w, 9, 5)
            rt = w & 31
            rt2 = _fld(w, 14, 10)
            imm = _fld(w, 21, 15)
            if imm & 0x40:
                imm -= 0x80
            nbytes = 8 if sf else 4
            imm *= nbytes
            addr = B(rn)
            if mode == 3:      # pre-index
                addr += imm
                BW(rn, addr)
            elif mode == 1:    # post-index
                BW(rn, B(rn) + imm)
            elif mode == 2:    # offset
                addr += imm
            else:
                raise RefError("bad ldp/stp mode")
            m = 0xFFFFFFFFFFFFFFFF if sf else 0xFFFFFFFF
            if L:
                W(rt, self._rd(addr, nbytes) & m)
                W(rt2, self._rd(addr + nbytes, nbytes) & m)
            else:
                self._wr(addr, nbytes, R(rt) & m)
                self._wr(addr + nbytes, nbytes, R(rt2) & m)
            self.pc = nxt
            return
        if (w & 0x1F000000) == 0x10000000:
            # ADR / ADRP
            immlo = _fld(w, 30, 29)
            immhi = _fld(w, 23, 5)
            imm = (immhi << 2) | immlo
            if imm & 0x100000:
                imm -= 0x200000
            rd = w & 31
            if (w >> 31) & 1:
                W(rd, (self.pc & ~0xFFF) + imm * 4096)
            else:
                W(rd, self.pc + imm)
            self.pc = nxt
            return
        if ((w >> 24) & 0x3F) == 0x39:
            size = (w >> 30) & 3
            opc = (w >> 22) & 3
            if size == 1 or opc not in (0, 1):
                raise RefError("unsupported ldr/str variant")
            rn = _fld(w, 9, 5)
            rt = w & 31
            nbytes = {0: 1, 2: 4, 3: 8}[size]
            addr = self._xlate(B(rn) + _fld(w, 21, 10) * nbytes)
            if opc == 1:
                v = self._rd(addr, nbytes)
                W(rt, v & 0xFFFFFFFF if size == 2 else v)
            else:
                self._wr(addr, nbytes, R(rt))
            self.pc = nxt
            return
        raise RefError(f"illegal insn {w:08X} @0x{self.pc:x}")

    def run(self, entry, max_insns=1_000_000):
        self.pc = entry
        self.halted = False
        for _ in range(max_insns):
            if self.pc == 0 or getattr(self, "halted", False):
                break
            self.step()
            self.cycles += 1
            if self.machine:
                self.machine.step_hook()
            if self.fiq_pending and not (self.daif & 1):
                self.fiq_pending = False
                self.take_exception(False)
            elif self.irq_pending and not (self.daif & 2):
                self.irq_pending = False
                self.take_exception(True)
        return {
            "pc": self.pc,
            "regs": self.x[:],
            "fregs": [bytes(b) for b in self.fregs],
            "nzcv": self.nzcv,
            "fpsr": self.fpsr,
            "out": list(self.out),
            "mem_sha": hashlib.sha256(bytes(self.mem)).hexdigest(),
        }


if __name__ == "__main__":
    import sys
    blob = open(sys.argv[1], "rb").read()
    m = RefModel()
    m.load(blob, 0x1000)
    r = m.run(0x1000)
    print({k: r[k] for k in ("pc", "nzcv", "out")})
