#!/usr/bin/env python3
"""Dump every NVN2 shader of an RE Engine game's RomFS (Switch 2) into one zip, for offline translation tests.

Usage (Termux):
    python3 dump_re_shaders.py "<folder with the game's .pak files>" [output.zip]

It reads the KPKA archives (re_chunk_000.pak and its .patch_NNN.pak files; a later patch replaces the same path in an
earlier one), finds the SDF shader definitions and the OCIO colour pipelines in them, and writes each stage record as
<key>.code (code area) and <key>.ctl (NVN2 control section), plus index.tsv (key, stage, source). Nothing else of the
game goes into the zip.

zstd-compressed entries need one of: Python 3.14's compression.zstd, `pip install zstandard`, or the zstd command
(`pkg install zstd`, slower).

The archive and SDF/OCIO layouts follow nxnative's kpka.py (MIT License, Copyright (c) 2026 seedds).
"""
import hashlib
import mmap
import os
import re
import shutil
import struct
import subprocess
import sys
import zipfile
import zlib

KPKA = b'KPKA'
KPKA_BLOCKS = 0x20
KPKA_HASH_TABLE = 0x40
KPKA_IN_BLOCKS = 0x1000000
CTL_MAGIC = bytes.fromhex('34127698')
SDF_STAGES = ['vs', 'hs', 'ds', 'gs', 'ps', 'cs']
SDF_LAYOUTS = ((0x10, 0x108, 0, 8), (0x10, 0x110, 8, 0x58), (0x18, 0x110, 8, 0x58), (0x18, 0x110, 8, 0x60))
STAGE_NAMES = {0: 'vs', 1: 'ps', 2: 'gs', 3: 'hs', 4: 'ds', 5: 'cs', 6: 'ts', 7: 'ms', 8: 'rt'}


def zstd_decompressor():
    try:
        from compression import zstd  # Python 3.14
        return lambda data: zstd.decompress(data)
    except ImportError:
        pass
    try:
        import zstandard
        dctx = zstandard.ZstdDecompressor()
        return lambda data: dctx.decompressobj().decompress(data)
    except ImportError:
        pass
    if shutil.which('zstd'):
        return lambda data: subprocess.run(['zstd', '-dcq'], input=data, stdout=subprocess.PIPE, check=True).stdout
    return None


ZSTD = zstd_decompressor()
missing_zstd = 0


def read_entries(path):
    with open(path, 'rb') as f:
        h = f.read(16)
        if h[:4] != KPKA:
            return None, 0
        ver, feat, n = h[4], struct.unpack_from('<H', h, 6)[0], struct.unpack_from('<I', h, 8)[0]
        if ver != 4:
            print(f'{path}: PAK version {ver}, skipped', file=sys.stderr)
            return None, 0
        t = f.read(0x30 * n)
    return [e[:5] for e in struct.iter_unpack('<Qqqqqq', t)], feat


def read_blocks(path, feat, n):
    if not feat & KPKA_BLOCKS:
        return None
    with open(path, 'rb') as f:
        f.seek(16 + 0x30 * n)
        if feat & KPKA_HASH_TABLE:
            cnt, _ = struct.unpack('<II', f.read(8))
            f.seek(cnt * 16, 1)
        bl, nb = struct.unpack('<II', f.read(8))
        return bl, [(b & (1 << 42) - 1, b >> 42) for b in struct.unpack(f'<{nb}Q', f.read(8 * nb))]


def entry_data(d, e, blocks):
    global missing_zstd
    _, off, csz, usz, attr = e
    if attr & KPKA_IN_BLOCKS:
        if not blocks:
            return None
        bl, bs = blocks
        out, i = bytearray(), off
        while len(out) < usz and i < len(bs):
            boff, n = bs[i]
            raw = d[boff:boff + n]
            if n == bl:
                out += raw
            elif ZSTD:
                out += ZSTD(raw)
            else:
                missing_zstd += 1
                return None
            i += 1
        return bytes(out[:usz])
    raw = d[off:off + csz]
    kind = attr & 0xf
    if kind == 0:
        return raw
    if kind == 1:
        return zlib.decompressobj(-15).decompress(raw)
    if kind == 2:
        if not ZSTD:
            missing_zstd += 1
            return None
        return ZSTD(raw)
    return None


def nvn2_ctl(ctl):
    return len(ctl) >= 0x58 and ctl[:4] == CTL_MAGIC and ctl[4:8] == b'\xc9\0\0\0'


def sdf_layout(d, n):
    def fits(lay):
        base, size, lens, at = lay
        end = base + size * n
        if end > len(d):
            return False
        seen = False
        for i in range(n):
            offs = struct.unpack_from('<6Q', d, base + size * i + 0x10)
            for o in offs:
                if not o:
                    continue
                seen = True
                if o < end or o + at + 4 > len(d) or d[o + at:o + at + 4] != CTL_MAGIC:
                    return False
        return seen
    lays = [x for x in SDF_LAYOUTS if fits(x)]
    return lays[0] if lays else None


def sdf_shaders(d, label):
    ver, n = struct.unpack_from('<HH', d, 4)
    out = []
    if ver != 1 or not n:
        return out
    lay = sdf_layout(d, n)
    if not lay:
        print(f'{label}: SDF layout not known', file=sys.stderr)
        return out
    base, size, lens, at = lay
    for i in range(n):
        offs = struct.unpack_from('<6Q', d, base + size * i + 0x10)
        for slot, o in zip(SDF_STAGES, offs):
            if not o or o + lens + 8 > len(d):
                continue
            nctl, ncode = struct.unpack_from('<II', d, o + lens)
            ctl = d[o + at:o + at + nctl]
            code = d[o + at + nctl:o + at + nctl + ncode]
            if len(code) != ncode or not nvn2_ctl(ctl):
                continue
            out.append((f'{label}#SDF#{i}.{slot}', ctl, code))
    return out


def ocio_shaders(d, label):
    out = []
    for m in re.finditer(re.escape(CTL_MAGIC), d):
        c = m.start()
        for hl in (0x58, 0x60):
            if c < hl:
                continue
            nctl, ncode = struct.unpack_from('<II', d, c - hl + 8)
            ctl, code = d[c:c + nctl], d[c + nctl:c + nctl + ncode]
            if len(code) == ncode and nvn2_ctl(ctl) and struct.unpack_from('<I', ctl, 0x44)[0] == ncode:
                out.append((f'{label}#OCIO@{c:x}', ctl, code))
                break
    return out


def stage_of(ctl, code):
    if ctl[0x56] in (5, 6, 7, 8):
        return STAGE_NAMES[ctl[0x56]]
    return STAGE_NAMES.get(ctl[0x56], str(ctl[0x56]))


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(1)
    root = sys.argv[1]
    out_zip = sys.argv[2] if len(sys.argv) > 2 else os.path.expanduser('~/storage/downloads/re-shaders.zip')
    paks = []
    for dirpath, _, files in os.walk(root):
        for name in files:
            if name.endswith('.pak'):
                paks.append(os.path.join(dirpath, name))
    paks.sort(key=lambda p: os.path.basename(p))
    if not paks:
        print(f'no .pak files under {root}', file=sys.stderr)
        sys.exit(1)
    print(f'{len(paks)} PAK files; zstd: {"yes" if ZSTD else "NO (compressed entries skipped)"}')
    view = {}
    meta = {}
    for p in paks:
        entries, feat = read_entries(p)
        if entries is None:
            continue
        meta[p] = (feat, len(entries))
        for e in entries:
            view[e[0]] = (p, e)
    print(f'{len(view)} paths in the archive view')
    by_pak = {}
    for p, e in view.values():
        by_pak.setdefault(p, []).append(e)
    seen = set()
    stages = {}
    done = 0
    with zipfile.ZipFile(out_zip, 'w', zipfile.ZIP_DEFLATED) as z:
        index = ['key\tstage\tsource']
        for p, ents in by_pak.items():
            feat, n = meta[p]
            blocks = read_blocks(p, feat, n)
            with open(p, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as d:
                for e in sorted(ents, key=lambda x: x[1]):
                    done += 1
                    if done % 5000 == 0:
                        print(f'  {done}/{len(view)} entries, {len(seen)} shaders')
                    if e[3] < 0x10:
                        continue
                    try:
                        data = entry_data(d, e, blocks)
                    except Exception:
                        continue
                    if not data or len(data) < 16:
                        continue
                    label = f'{os.path.basename(p)}#{e[0]:016x}'
                    if data[:4] == b'SDF\0':
                        found = sdf_shaders(data, label)
                    elif data[:4] == b'OCIO':
                        found = ocio_shaders(data, label)
                    else:
                        continue
                    for src, ctl, code in found:
                        key = hashlib.sha1(bytes(ctl) + bytes(code)).hexdigest()[:16]
                        if key in seen:
                            continue
                        seen.add(key)
                        st = stage_of(ctl, code)
                        stages[st] = stages.get(st, 0) + 1
                        z.writestr(key + '.ctl', bytes(ctl))
                        z.writestr(key + '.code', bytes(code))
                        index.append(f'{key}\t{st}\t{src}')
        z.writestr('index.tsv', '\n'.join(index) + '\n')
    print(f'{len(seen)} shaders: ' + ', '.join(f'{k} {v}' for k, v in sorted(stages.items())))
    if missing_zstd:
        print(f'{missing_zstd} zstd entries skipped: install zstd (pkg install zstd) or zstandard (pip install zstandard)')
    print(f'written: {out_zip}')


if __name__ == '__main__':
    main()
