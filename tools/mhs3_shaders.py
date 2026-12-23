#!/usr/bin/env python3
# Every shader of an RE Engine game on Switch 2 (Monster Hunter Stories 3), straight from its RomFS PAKs, in the
# switch2_shaders format the translator tools read: <print>.ctl (the NVN2 control section, 0xd8 bytes) and
# <print>.code (the code area), print = FNV-1a 64 of the code area, the same fingerprint the runtime logs and dumps.
# Runs in Termux on the phone (python, plus a zstd module), so the 27 GB RomFS never has to leave it.
#
#   pkg install python && pip install zstandard
#   python tools/mhs3_shaders.py "<dump>/romfs" ~/storage/downloads/mhs3-all-shaders
#
# Writes mhs3-all-shaders-01.zip, -02.zip … of at most --part MB each (default 90), and index.tsv (print, stage, the SDF
# file's path hash, entry number, and the print of the entry's other stages: a vertex / pixel pair is one program).
#
# Format (Asterwake's dm/gfx/tools/shader_split.py, kpka_* and sdf_shaders):
# · PAK: 'KPKA', u8 version 4, u8 minor, u16 features, u32 count, u32 fingerprint, then count 0x30-byte entries
#   {u64 path hash, u64 offset, u64 stored, u64 length, u64 attributes, u64 checksum}. Attributes bits 0-3: 0 stored,
#   1 raw deflate, 2 zstd. Feature 0x20: a block table after the entries (u32 block length, u32 count, u64 per block:
#   offset in bits 0-41, stored length from bit 42; a block of the full length is stored, any other one zstd frame);
#   an entry with attribute 0x1000000 starts at the block its offset names. A path in a later PAK (by name) replaces it.
# · SDF ('SDF\0', u16 version 1, u16 entries): Switch 2 layout, 0x110-byte entries from +0x18, six u64 stage offsets
#   at entry +0x10 (vertex, hull, domain, geometry, pixel, compute); each points at a record whose lengths
#   {u32 control, u32 code} are at +8 and whose control section starts at +0x58 or +0x60 (whichever the file's
#   offsets fit; Switch 1 RE Engine games: 0x108-byte entries from +0x10, lengths at +0, control at +8).

import argparse
import os
import struct
import sys
import zipfile
import zlib

KPKA = b'KPKA'
BLOCKS = 0x20
IN_BLOCKS = 0x1000000
CTL_MAGIC = bytes.fromhex('34127698')
CTL_SIZE = 0xd8
STAGES = ['vertex', 'hull', 'domain', 'geometry', 'pixel', 'compute']
LAYOUTS = ((0x10, 0x108, 0, 8), (0x18, 0x110, 8, 0x58), (0x18, 0x110, 8, 0x60))


def zstd_backend():
    try:
        from compression import zstd  # Python 3.14
        return lambda raw, limit=None: zstd.ZstdDecompressor().decompress(raw, max_length=limit or -1)
    except ImportError:
        pass
    try:
        import zstandard
        def dec(raw, limit=None):
            obj = zstandard.ZstdDecompressor().decompressobj()
            if limit:
                out = bytearray()
                for k in range(0, len(raw), 1 << 16):
                    out += obj.decompress(raw[k:k + (1 << 16)])
                    if len(out) >= limit:
                        break
                return bytes(out[:limit])
            return obj.decompress(raw)
        return dec
    except ImportError:
        pass
    try:
        import pyzstd
        return lambda raw, limit=None: pyzstd.decompress(raw)[:limit] if limit else pyzstd.decompress(raw)
    except ImportError:
        pass
    # libzstd through ctypes (no module needed where the library is installed)
    import ctypes
    import ctypes.util
    name = ctypes.util.find_library('zstd') or 'libzstd.so.1'
    try:
        lib = ctypes.CDLL(name)
    except OSError:
        lib = None
    if lib:
        class Buf(ctypes.Structure):
            _fields_ = [('ptr', ctypes.c_void_p), ('size', ctypes.c_size_t), ('pos', ctypes.c_size_t)]
        lib.ZSTD_createDStream.restype = ctypes.c_void_p
        lib.ZSTD_freeDStream.argtypes = [ctypes.c_void_p]
        lib.ZSTD_initDStream.argtypes = [ctypes.c_void_p]
        lib.ZSTD_decompressStream.argtypes = [ctypes.c_void_p, ctypes.POINTER(Buf), ctypes.POINTER(Buf)]
        lib.ZSTD_decompressStream.restype = ctypes.c_size_t
        lib.ZSTD_isError.argtypes = [ctypes.c_size_t]
        def dec(raw, limit=None):
            ds = lib.ZSTD_createDStream()
            lib.ZSTD_initDStream(ds)
            src = ctypes.create_string_buffer(bytes(raw), len(raw))
            inb = Buf(ctypes.cast(src, ctypes.c_void_p), len(raw), 0)
            out = bytearray()
            chunk = ctypes.create_string_buffer(1 << 20)
            try:
                while True:
                    ob = Buf(ctypes.cast(chunk, ctypes.c_void_p), len(chunk), 0)
                    r = lib.ZSTD_decompressStream(ds, ctypes.byref(ob), ctypes.byref(inb))
                    if lib.ZSTD_isError(r):
                        raise ValueError('zstd error')
                    out += chunk.raw[:ob.pos]
                    if limit and len(out) >= limit:
                        return bytes(out[:limit])
                    if r == 0 or (inb.pos >= inb.size and ob.pos < ob.size):
                        return bytes(out)
            finally:
                lib.ZSTD_freeDStream(ds)
        return dec
    if True:
        def missing(raw, limit=None):
            sys.exit('the PAKs hold zstd data and this Python has no zstd module: pip install zstandard')
        return missing


ZSTD = None


def entries(path):
    with open(path, 'rb') as f:
        h = f.read(16)
        if h[:4] != KPKA:
            return None, None
        ver, feat, n = h[4], struct.unpack_from('<H', h, 6)[0], struct.unpack_from('<I', h, 8)[0]
        if ver != 4 or feat & ~BLOCKS:
            print(f'{path}: PAK version {ver}, features {feat:#x}: not known, skipped')
            return None, None
        table = f.read(0x30 * n)
        es = [e[:5] for e in struct.iter_unpack('<QQQQQQ', table)]
        blocks = None
        if feat & BLOCKS:
            bl, nb = struct.unpack('<II', f.read(8))
            raw = struct.unpack(f'<{nb}Q', f.read(8 * nb))
            blocks = (bl, [(b & ((1 << 42) - 1), b >> 42) for b in raw])
    return es, blocks


def entry_data(f, e, blocks, head=None):
    _, off, stored, size, attr = e
    want = min(head or size, size)
    if attr & IN_BLOCKS:
        if not blocks:
            return None
        bl, bs = blocks
        out = bytearray()
        i = off
        while len(out) < want and i < len(bs):
            boff, n = bs[i]
            f.seek(boff)
            raw = f.read(n)
            out += raw if n == bl else ZSTD(raw)
            i += 1
        return bytes(out[:want])
    f.seek(off)
    if attr & 0xf == 0:
        return f.read(want)
    raw = f.read(stored if not head else min(stored, max(4096, head * 4)))
    if attr & 0xf == 1:
        d = zlib.decompressobj(-15)
        if not head:
            return d.decompress(raw)
        out = d.decompress(raw, want)
        if len(out) < want and len(raw) < stored:
            f.seek(off)
            out = zlib.decompressobj(-15).decompress(f.read(stored), want)
        return out
    if attr & 0xf == 2:
        if head:
            # zstd gives nothing until a whole block (up to 128 KB) is in: a short read can decode to 0 bytes, which
            # filed most SDF files as something else before
            out = b''
            try:
                out = ZSTD(raw, head)
            except Exception:
                pass
            if len(out) < want and len(raw) < stored:
                f.seek(off)
                out = ZSTD(f.read(min(stored, 0x40000)), head)
                if len(out) < want and stored > 0x40000:
                    f.seek(off)
                    out = ZSTD(f.read(stored), head)
            return out
        return ZSTD(raw)
    return None


def fnv(b):
    h = 0xcbf29ce484222325
    for x in b:
        h = ((h ^ x) * 0x100000001b3) & 0xffffffffffffffff
    return h


def sdf_shaders(d):
    """[(entry, stage, ctl, code)]"""
    if len(d) < 8:
        return []
    ver, n = struct.unpack_from('<HH', d, 4)
    if ver != 1 or not n:
        return []

    def fits(lay):
        base, size, lens, at = lay
        if base + size * n > len(d):
            return False
        offs = [o for i in range(n) for o in struct.unpack_from('<6Q', d, base + size * i + 0x10) if o]
        return bool(offs) and all(o + at + 4 <= len(d) and d[o + at:o + at + 4] == CTL_MAGIC for o in offs)

    lay = [x for x in LAYOUTS if fits(x)]
    if len(lay) != 1:
        return []
    base, size, lens, at = lay[0]
    out = []
    for i in range(n):
        for st, o in zip(STAGES, struct.unpack_from('<6Q', d, base + size * i + 0x10)):
            if not o:
                continue
            nctl, ncode = struct.unpack_from('<II', d, o + lens)
            ctl = d[o + at:o + at + nctl]
            code = d[o + at + nctl:o + at + nctl + ncode]
            if len(ctl) < CTL_SIZE or ctl[4:8] != b'\xc9\0\0\0':
                continue  # not NVN2
            end = struct.unpack_from('<I', ctl, 0x44)[0]
            if end and end <= len(code):
                code = code[:end]
            out.append((i, st, ctl[:CTL_SIZE], code))
    return out


def carve(d):
    """NVN2 control sections anywhere in d, each followed by its code area (as in a BNSH or a pipeline cache)"""
    out = []
    k = d.find(CTL_MAGIC + b'\xc9\0\0\0')
    while k >= 0 and len(out) < 4096:
        ctl = d[k:k + CTL_SIZE]
        if len(ctl) == CTL_SIZE:
            end = struct.unpack_from('<I', ctl, 0x44)[0]
            own = struct.unpack_from('<I', ctl, 0x30)[0] or CTL_SIZE
            code = d[k + own:k + own + end]
            if 0 < end <= 0x200000 and len(code) == end:
                out.append((len(out), 'carved', ctl, code))
        k = d.find(CTL_MAGIC + b'\xc9\0\0\0', k + 4)
    return out


def main():
    global ZSTD
    ap = argparse.ArgumentParser()
    ap.add_argument('romfs')
    ap.add_argument('out')
    ap.add_argument('--part', type=int, default=90, help='MB per zip')
    ap.add_argument('--survey', action='store_true',
                    help='only count the entries by their first 4 bytes (and SDF versions and layouts) into survey.txt')
    ap.add_argument('--carve', action='store_true',
                    help='also look for NVN2 control sections inside every entry of up to 64 MB that is not SDF (slow)')
    a = ap.parse_args()
    ZSTD = zstd_backend()
    paks = sorted(os.path.join(r, n) for r, _, ns in os.walk(a.romfs) for n in ns if n.endswith('.pak'))
    if not paks:
        sys.exit(f'no .pak under {a.romfs}')
    view = {}
    pak_blocks = {}
    for p in paks:
        es, blocks = entries(p)
        if es is None:
            continue
        pak_blocks[p] = blocks
        for e in es:
            view[e[0]] = (p, e)
        print(f'{os.path.basename(p)}: {len(es)} entries{", block table" if blocks else ""}')
    os.makedirs(a.out, exist_ok=True)
    base = os.path.basename(os.path.normpath(a.out))
    seen = {}
    index = []
    part, zf, part_bytes = 0, None, 0
    sdf_files = 0
    magics = {}
    sdf_kinds = {}
    carved = 0
    by_pak = {}
    for h, (p, e) in view.items():
        by_pak.setdefault(p, []).append(e)
    for p, es in by_pak.items():
        es.sort(key=lambda e: e[1])
        with open(p, 'rb') as f:
            for k, e in enumerate(es):
                if e[3] < 0x18:
                    continue
                try:
                    head = entry_data(f, e, pak_blocks[p], 8)
                except Exception as ex:
                    print(f'  {e[0]:016x}: {ex}')
                    continue
                key = head[:4].hex() + ' ' + ''.join(chr(c) if 32 <= c < 127 else '.' for c in head[:4])
                m = magics.setdefault(key, [0, 0])
                m[0] += 1
                m[1] += e[3]
                is_sdf = head[:4] == b'SDF\0'
                if not is_sdf and not (a.carve and e[3] <= 64 << 20):
                    continue
                try:
                    d = entry_data(f, e, pak_blocks[p])
                except Exception as ex:
                    print(f'  {e[0]:016x}: {ex}')
                    continue
                if is_sdf:
                    sdf_files += 1
                    shaders = sdf_shaders(d)
                    kind = f'version {struct.unpack_from("<H", d, 4)[0]}, {"with" if shaders else "no"} NVN2 stages'
                    sdf_kinds[kind] = sdf_kinds.get(kind, 0) + 1
                    if a.survey:
                        continue
                else:
                    shaders = carve(d)
                    carved += len(shaders)
                prints = {}
                for i, st, ctl, code in shaders:
                    pr = fnv(code)
                    prints.setdefault(i, []).append((st, pr))
                    if pr in seen:
                        continue
                    seen[pr] = st
                    if zf is None or part_bytes > a.part << 20:
                        if zf:
                            zf.close()
                        part += 1
                        zf = zipfile.ZipFile(os.path.join(a.out, f'{base}-{part:02d}.zip'), 'w', zipfile.ZIP_DEFLATED)
                        part_bytes = 0
                    name = f'{pr:016x}'
                    zf.writestr(f'switch2_shaders/{name}.ctl', ctl)
                    zf.writestr(f'switch2_shaders/{name}.code', code)
                    part_bytes += len(code) // 3 + CTL_SIZE  # about what deflate leaves
                for i, sts in prints.items():
                    for st, pr in sts:
                        others = ','.join(f'{s}:{q:016x}' for s, q in sts if q != pr)
                        index.append(f'{pr:016x}\t{st}\t{e[0]:016x}\t{i}\t{others}\n')
                if is_sdf and sdf_files % 50 == 0:
                    print(f'  {sdf_files} SDF files, {len(seen)} shaders')
    if zf:
        zf.close()
    with open(os.path.join(a.out, 'survey.txt'), 'w') as f:
        f.write(f'{len(view)} entries; by first 4 bytes (count, MB):\n')
        for k, (n, b) in sorted(magics.items(), key=lambda x: -x[1][0]):
            f.write(f'{k}\t{n}\t{b / 1048576:.1f}\n')
        f.write('SDF files:\n')
        for k, n in sorted(sdf_kinds.items()):
            f.write(f'{k}\t{n}\n')
        f.write(f'carved shaders: {carved}\n')
    print(f'survey.txt in {a.out}')
    if a.survey:
        return
    with open(os.path.join(a.out, 'index.tsv'), 'w') as f:
        f.write('print\tstage\tsdf\tentry\tother stages\n')
        f.writelines(index)
    counts = {}
    for st in seen.values():
        counts[st] = counts.get(st, 0) + 1
    print(f'{sdf_files} SDF files, {len(seen)} different shaders: ' +
          ', '.join(f'{n} {s}' for s, n in sorted(counts.items(), key=lambda x: -x[1])))
    print(f'{part} zip(s) and index.tsv in {a.out}')


if __name__ == '__main__':
    main()
