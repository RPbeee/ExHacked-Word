#!/usr/bin/env python3
"""EX-word firmware ARM disassembler. Usage: disasm.py <file> <blob_off hex/dec> [count] [--thumb]"""
import sys
from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM, CS_MODE_THUMB, CS_MODE_LITTLE_ENDIAN
path=sys.argv[1]; off=int(sys.argv[2],0)
count=int(sys.argv[3],0) if len(sys.argv)>3 and not sys.argv[3].startswith('--') else 64
thumb='--thumb' in sys.argv
base=0xfdc000  # this blob's offset inside dataout.img
d=open(path,'rb').read()
mode=(CS_MODE_THUMB if thumb else CS_MODE_ARM)|CS_MODE_LITTLE_ENDIAN
md=Cs(CS_ARCH_ARM, mode); md.detail=False
code=d[off:off+count*4]
for ins in md.disasm(code, base+off):
    b=' '.join(f'{x:02x}' for x in ins.bytes)
    print(f"{ins.address:#09x}  {b:<12}  {ins.mnemonic:<7} {ins.op_str}")
