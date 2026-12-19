#!/usr/bin/env python3
"""disasm_a64.py — 轻量 AArch64 反汇编/字符串引用工具（capstone）。
用法: disasm_a64.py <elf> <vaddr> [size] [--xref]
"""
import sys, struct, re
try:
    import capstone
except ImportError:
    print("no capstone", file=sys.stderr); sys.exit(2)

class ELF:
    def __init__(self,p):
        self.d=open(p,'rb').read()
        d=self.d
        self.ph=[]
        e_phoff=struct.unpack_from('<Q',d,0x20)[0]; e_phentsize=struct.unpack_from('<H',d,0x36)[0]; e_phnum=struct.unpack_from('<H',d,0x38)[0]
        for i in range(e_phnum):
            off=e_phoff+i*e_phentsize
            t,fl=struct.unpack_from('<II',d,off)
            o,v,pa,fsz,msz,al=struct.unpack_from('<QQQQQQ',d,off+8)
            self.ph.append((t,fl,o,v,fsz,msz))
    def v2o(self,v):
        for t,fl,o,va,fsz,msz in self.ph:
            if t==1 and va<=v<va+fsz: return o+(v-va)
        return None
    def o2v(self,o):
        for t,fl,oo,va,fsz,msz in self.ph:
            if t==1 and oo<=o<oo+fsz: return va+(o-oo)
        return None
    def sec(self,name):
        # section headers
        d=self.d
        e_shoff=struct.unpack_from('<Q',d,0x28)[0]; e_shentsize=struct.unpack_from('<H',d,0x3a)[0]; e_shnum=struct.unpack_from('<H',d,0x3c)[0]; e_shstrndx=struct.unpack_from('<H',d,0x3e)[0]
        def sh(i):
            off=e_shoff+i*e_shentsize
            nm,typ,fl,addr,offset,size,link,info,align,entsz=struct.unpack_from('<IIQQQQIIQQ',d,off)
            return nm,typ,fl,addr,offset,size
        stroff=sh(e_shstrndx)[4]
        base=d[stroff:stroff+sh(e_shstrndx)[5]]
        for i in range(e_shnum):
            nm,typ,fl,addr,offset,size=sh(i)
            n=base[nm:].split(b'\0')[0].decode()
            if n==name: return (addr,offset,size)
        return None
    def cstr(self,o,maxlen=200):
        e=self.d.find(b'\0',o)
        if e<0 or e-o>maxlen: e=o+maxlen
        return self.d[o:e]

def main():
    elf=ELF(sys.argv[1]); start=int(sys.argv[2],0); size=int(sys.argv[3],0) if len(sys.argv)>3 else 0x200
    md=capstone.Cs(capstone.CS_ARCH_ARM64,capstone.CS_MODE_LITTLE_ENDIAN)
    md.detail=True
    ro=elf.sec('.rodata'); text=elf.sec('.text')
    o=elf.v2o(start)
    code=elf.d[o:o+size]
    # map addr->insn
    insns=list(md.disasm(code,start))
    byaddr={i.address:i for i in insns}
    # adrp tracking per basic block roughly: walk sequentially
    adrp={}
    for i in insns:
        if i.mnemonic=='adrp':
            try: adrp[i.operands[0].reg]=i.operands[1].imm
            except: pass
        elif i.mnemonic=='add' and len(i.operands)==3 and i.operands[2].type==capstone.arm64.ARM64_OP_IMM:
            dst,src,immop=i.operands
            try:
                imm=immop.imm
            except Exception:
                imm=None
            if imm is not None and src.type==capstone.arm64.ARM64_OP_REG and src.reg in adrp:
                addr=adrp[src.reg]+imm
                so=elf.v2o(addr)
                if so is not None:
                    ss=elf.cstr(so)
                    try: t=ss.decode()
                    except: t=repr(ss)
                    print(f"{i.address:x}: {i.mnemonic} {i.op_str}   ; STR={t!r}")
                    continue
        print(f"{i.address:x}: {i.mnemonic} {i.op_str}")
if __name__=='__main__': main()
