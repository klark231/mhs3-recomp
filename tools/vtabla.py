#!/usr/bin/env python3
"""Imprime los métodos de una vtable exportada por un NSO del ExeFS (en orden de slot).

Uso: python3 tools/vtabla.py <nso> <símbolo de vtable, p. ej. _ZTVN5movie9ExtractorE> [slots = 40]
Resuelve las relocaciones ABS64/GLOB_DAT/RELATIVE de la tabla dinámica (el ELF de nso.py no las trae).
"""
import struct, subprocess, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import nso

m = nso.Nso('x', open(sys.argv[1], 'rb').read())
img = m.image
mod0 = m.u32(4)
off = mod0 + struct.unpack_from('<i', img, mod0 + 4)[0]
tags = {}
while True:
    t, v = struct.unpack_from('<qQ', img, off)
    off += 16
    if t == 0:
        break
    tags.setdefault(t, []).append(v)
rel = {}
for st, sz in ((7, 8), (23, 2)):
    if st in tags:
        for o in range(tags[st][0], tags[st][0] + tags[sz][0], 24):
            r_off, info, add = struct.unpack_from('<QQq', img, o)
            rel[r_off] = (info & 0xffffffff, info >> 32, add)
names = {}
for s in m.symbols:
    if s.value and s.shndx:
        names.setdefault(s.value, s.name)
vt = next(s for s in m.symbols if s.name == sys.argv[2])
n = int(sys.argv[3]) if len(sys.argv) > 3 else 40
out = []
for i in range(2, n + 2):
    a = vt.value + 8 * i
    if a >= vt.value + max(vt.size, 16) and vt.size:
        break
    r = rel.get(a)
    if not r:
        break
    tgt = (m.symbols[r[1]].value if r[1] else 0) + r[2]
    out.append((i - 2, tgt, m.symbols[r[1]].name if r[1] else names.get(tgt, '?')))
dem = subprocess.run(['c++filt'], input='\n'.join(x[2] for x in out), capture_output=True, text=True).stdout.split('\n')
for (i, tgt, _), d in zip(out, dem):
    print(f'{i:3d} {tgt:#10x} {d}')
