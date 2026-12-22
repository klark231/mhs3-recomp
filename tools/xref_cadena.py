#!/usr/bin/env python3
"""Referencias ADRP+ADD/LDR a una dirección (o a una cadena por su texto) en work/scope/main.elf.
Uso: xref_cadena.py <texto | 0xVA>"""
import struct, sys
elf = open('work/scope/main.elf', 'rb').read()
phoff, = struct.unpack_from('<Q', elf, 0x20); nph, = struct.unpack_from('<H', elf, 0x38)
segs = []
for i in range(nph):
    t, fl, off, va, _, fsz, msz = struct.unpack_from('<IIQQQQQ', elf, phoff + i * 56)
    if t == 1: segs.append((va, off, fsz, fl))
arg = sys.argv[1]
if arg.startswith('0x'): targets = [int(arg, 16)]
else:
    targets = []
    pat = arg.encode() + b'\0'
    at = elf.find(pat)
    while at >= 0:
        if elf[at - 1] == 0:
            for va, o, z, f in segs:
                if o <= at < o + z: targets.append(va + at - o)
        at = elf.find(pat, at + 1)
print('objetivos', [hex(t) for t in targets])
va0, off, sz, _ = [s for s in segs if s[3] & 1][0]
code = elf[off:off + sz]
def sx(v, b): return v - (1 << b) if v >> (b - 1) & 1 else v
regs = {}
for i in range(0, len(code), 4):
    w, = struct.unpack_from('<I', code, i); pc = va0 + i
    if w & 0x9f000000 == 0x90000000:  # ADRP
        imm = sx(((w >> 29) & 3) | ((w >> 5) & 0x7ffff) << 2, 21) << 12
        regs[w & 31] = ((pc & ~0xfff) + imm, pc)
    elif w & 0xffc00000 == 0x91000000:  # ADD imm
        rn = (w >> 5) & 31
        if rn in regs and pc - regs[rn][1] < 64:
            a = regs[rn][0] + ((w >> 10) & 0xfff)
            if a in targets: print(hex(pc))
