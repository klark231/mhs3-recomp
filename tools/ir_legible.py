#!/usr/bin/env python3
"""IR de Eden (IR=1 shadertool) -> pseudo-código legible: resuelve Identity, nombra cbufs y atributos,
y sustituye en línea los valores de un solo uso. uso: ir_legible.py fichero.ir.txt"""
import re, sys
lines = open(sys.argv[1]).read().splitlines()
defs = {}; order = []; uses = {}
pat = re.compile(r'^\[[0-9a-f]+\]\s+(?:(%\d+)\s+=\s+)?(\S+)\s*(.*?)(?:\s+\(uses: (\d+)\))?$')
out = []
for l in lines:
    m = pat.match(l)
    if not m:
        out.append(('raw', l)); continue
    dst, op, args, u = m.groups()
    args = [a.strip() for a in args.split(',')] if args else []
    out.append(('op', dst, op, args))
    if dst: defs[dst] = (op, args)
alias = {}
def res(a):
    while a in alias: a = alias[a]
    return a
for e in out:
    if e[0] == 'op' and e[2] == 'Identity' and e[1]:
        alias[e[1]] = e[3][0]
cnt = {}
for e in out:
    if e[0] == 'op':
        for a in e[3]:
            a = res(a)
            if a.startswith('%'): cnt[a] = cnt.get(a, 0) + 1
OPS = {'FPAdd32': '+', 'FPMul32': '*', 'IAdd32': '+', 'FPOrdLessThan32': '<', 'FPOrdGreaterThan32': '>',
       'FPOrdLessThanEqual32': '<=', 'FPOrdGreaterThanEqual32': '>=', 'SLessThan': '<s', 'SGreaterThanEqual': '>=s',
       'SLessThanEqual': '<=s', 'ShiftLeftLogical32': '<<', 'ShiftRightLogical32': '>>', 'BitwiseAnd32': '&',
       'BitwiseOr32': '|', 'IEqual': '==', 'INotEqual': '!=', 'LogicalAnd': '&&', 'LogicalOr': '||',
       'FPOrdEqual32': '==', 'FPUnordNotEqual32': '!=', 'ULessThan': '<u', 'UGreaterThanEqual': '>=u'}
TRANSPARENT = {'BitCastF32U32', 'BitCastU32F32'}
expr = {}
def fmt_imm(a):
    if a.startswith('#'):
        v = a[1:]
        try:
            iv = int(v)
            if iv > 0x10000 or iv < -0x10000:
                import struct
                f = struct.unpack('<f', struct.pack('<I', iv & 0xffffffff))[0]
                return f'{f:g}f'
        except ValueError: pass
        return v
    return a
def e_of(a):
    a = res(a)
    if a.startswith('%') and a in expr and cnt.get(a, 0) <= 1: return expr[a]
    return fmt_imm(a)
def build(dst, op, args):
    A = [e_of(x) for x in args]
    if op in TRANSPARENT: return A[0]
    if op == 'GetCbufF32' or op == 'GetCbufU32':
        b = args[0][1:]
        if args[1].startswith('#'):
            off = int(args[1][1:]); return f'c{b}[{off//16}].{"xyzw"[(off%16)//4]}'
        return f'c{b}[{A[1]}]'
    if op == 'GetCbufU32x2': return f'c{args[0][1:]}u2[{A[1]}]'
    if op == 'GetAttribute': return args[0].replace('Generic', 'a')
    if op == 'CompositeExtractU32x2': return f'{A[0]}.{"xy"[int(args[1][1:])]}'
    if op == 'FPFma32': return f'({A[0]}*{A[1]} + {A[2]})'
    if op == 'FPNeg32': return f'-{A[0]}'
    if op in OPS and len(A) == 2: return f'({A[0]} {OPS[op]} {A[1]})'
    if op in ('SelectU32', 'SelectF32'): return f'({A[0]} ? {A[1]} : {A[2]})'
    short = op.replace('32', '')
    return f'{short}({", ".join(A)})'
for e in out:
    if e[0] == 'raw':
        print(e[1]); continue
    _, dst, op, args = e
    if op == 'Identity': continue
    if dst is None:
        print('   ', op, ' '.join(e_of(a) for a in args)); continue
    x = build(dst, op, args)
    expr[dst] = x
    if cnt.get(dst, 0) != 1 or op in ('Phi', 'ConditionRef') or op.startswith('Get') and False:
        print(f'{dst:7s}= {x}')
