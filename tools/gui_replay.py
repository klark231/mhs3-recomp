#!/usr/bin/env python3
"""Replays a MH Stories 3 GUI capture (NieR-volcados/f<frame>_gui.bin, written with <data>/captura_gui) offline.

    python3 tools/gui_replay.py f601_gui.bin out.png [--src replay|record|submit|kept:N] [--base now|orig|rebase]
                                [--rects] [--list]

--src: where the indices and vertices come from: as the replay read them (default), as the staging held them when each
       draw was recorded, the whole staging at submission, or the frame kept at the N-th newest allocator reset (kept:0).
--base: the draw's base vertex as replayed (now), as the game passed it (orig), or orig lowered by the smallest index.
The vertex shader is f3e6dd31b181fb36's: clip = [x y z 1] * W(ubo0 vec4 8..11) * V(vec4 0..3) * P(vec4 4..7), row vectors.
"""
import io
import struct
import sys

import numpy as np
from PIL import Image, ImageDraw


def blocks(body, at, n):
    out = []
    for _ in range(n):
        k = struct.unpack_from('<I', body, at)[0]
        at += 4
        out.append(body[at:at + k])
        at += k
    return out, at


def parse(path):
    data = open(path, 'rb').read()
    assert data[:8] == b'MHS3GUI1', 'not a GUI capture'
    at = 8
    draws, stagings, textures = [], [], {}
    bufs = {}
    while at + 8 <= len(data):
        typ, n = struct.unpack_from('<II', data, at)
        body = data[at + 8:at + 8 + n]
        at += 8 + n
        if typ == 1:
            h = struct.unpack_from('<IiiiiQQIQQ4f5i3IQ', body, 0)
            hsize = struct.calcsize('<IiiiiQQIQQ4f5i3IQ')
            names = ['seq', 'prim', 'count', 'base_now', 'base_rec', 'iaddr', 'vbaddr', 'stride', 'vs', 'ps', 'vpx', 'vpy',
                     'vpw', 'vph', 'scx', 'scy', 'scw', 'sch', 'scon', 'rtw', 'rth', 'rtfmt', 'tex']
            d = dict(zip(names, h))
            bl, _ = blocks(body, hsize, 6)
            d['idx'], d['vtx'], d['ubo_vs'], d['ubo_ps'], d['idx_rec'], d['vtx_rec'] = bl
            draws.append(d)
        elif typ == 2:
            kind, key = struct.unpack_from('<IQ', body, 0)
            bl, _ = blocks(body, 12, 3)
            stagings.append({'kind': kind, 'key': key, 'v': bl[0], 'i': bl[1], 'c': bl[2]})
        elif typ == 4:
            bufs['gv'], bufs['gi'] = struct.unpack_from('<QQ', body, 0)
        elif typ == 5:  # 0.26z19: the game's copies of the GUI batches in one allocator frame
            epoch, = struct.unpack_from('<Q', body, 0)
            k, recs = 8, []
            while k + 128 <= len(body):
                h = struct.unpack_from('<16Q', body, k)
                size = h[0] >> 32
                n = min(size, 0x10000)
                recs.append({'kind': h[0] & 0xffffffff, 'size': size, 'dest': h[1], 'src': h[2], 'S': h[3:10],
                             'off68': h[10], 'off70': h[11], 'x18': h[12], 'vbase': h[13], 'ibase': h[14], 'epoch': h[15],
                             'bytes': body[k + 128:k + 128 + n]})
                k += 128 + n
            bufs.setdefault('ring', {})[epoch] = recs
        elif typ == 3:
            key, w, h, fmt, bpb, bw, bh = struct.unpack_from('<Q6I', body, 0)
            bl, _ = blocks(body, 32, 1)
            textures[key] = {'w': w, 'h': h, 'fmt': fmt, 'bpb': bpb, 'bw': bw, 'bh': bh, 'data': bl[0]}
    return draws, stagings, textures, bufs


def dds(data, w, h, fourcc, dxgi=None):
    flags = 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000
    pf = struct.pack('<II4sIIIII', 32, 0x4, fourcc, 0, 0, 0, 0, 0)
    hdr = struct.pack('<4sIIIIIII44x', b'DDS ', 124, flags, h, w, len(data), 0, 1) + pf + struct.pack('<IIIII', 0x1000, 0, 0, 0, 0)
    if dxgi is not None:
        hdr += struct.pack('<IIIII', dxgi, 3, 0, 1, 0)
    return hdr + data


def decode_texture(t):
    w, h, fmt, data = t['w'], t['h'], t['fmt'], t['data']
    try:
        if fmt in (0x42, 0x46):  # BC1
            im = Image.open(io.BytesIO(dds(data, w, h, b'DXT1')))
        elif fmt in (0x4d, 0x4e):  # BC7
            im = Image.open(io.BytesIO(dds(data, w, h, b'DX10', 98)))
        elif t['bpb'] == 4 and t['bw'] == 1:
            im = Image.frombytes('RGBA', (w, h), data[:w * h * 4])
        elif t['bpb'] == 1 and t['bw'] == 1:  # R8: a coverage mask (glyph cache, GUI masks): white with that alpha
            a = np.frombuffer(data[:w * h], dtype=np.uint8).reshape(h, w).astype(np.float32) / 255.0
            out = np.ones((h, w, 4), dtype=np.float32)
            out[..., 3] = a
            return out
        else:
            return None
        im.load()
        return np.asarray(im.convert('RGBA'), dtype=np.float32) / 255.0
    except Exception as e:  # noqa: BLE001
        print('texture', hex(fmt), w, h, e, file=sys.stderr)
        return None


def matrix(ubo, first):
    f = np.frombuffer(ubo[:288], dtype='<f4') if len(ubo) >= 288 else None
    if f is None:
        return None
    return f[first * 4:(first + 4) * 4].reshape(4, 4).astype(np.float64)


def half(b):
    return np.frombuffer(b, dtype='<f2').astype(np.float32)


def triangles(idx, prim):
    out = []
    if prim == 5:  # triangle strip with restart
        strip = []
        for v in list(idx) + [0xffff]:
            if v == 0xffff:
                for k in range(len(strip) - 2):
                    a, b, c = strip[k], strip[k + 1], strip[k + 2]
                    out.append((a, b, c) if k % 2 == 0 else (b, a, c))
                strip = []
            else:
                strip.append(v)
    elif prim == 4:
        out = [tuple(idx[k:k + 3]) for k in range(0, len(idx) - 2, 3) if 0xffff not in idx[k:k + 3]]
    return out


def raster(canvas, p, uv, col, tex, vcol=None):
    """Fills a triangle (screen points p[3], uv[3]) into canvas (H, W, 4 float) with tex (or flat col), alpha over."""
    H, W = canvas.shape[:2]
    x0, y0 = int(max(0, np.floor(p[:, 0].min()))), int(max(0, np.floor(p[:, 1].min())))
    x1, y1 = int(min(W - 1, np.ceil(p[:, 0].max()))), int(min(H - 1, np.ceil(p[:, 1].max())))
    if x1 < x0 or y1 < y0:
        return
    ys, xs = np.mgrid[y0:y1 + 1, x0:x1 + 1].astype(np.float32) + 0.5
    (ax, ay), (bx, by), (cx, cy) = p
    den = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy)
    if abs(den) < 1e-9:
        return
    l0 = ((by - cy) * (xs - cx) + (cx - bx) * (ys - cy)) / den
    l1 = ((cy - ay) * (xs - cx) + (ax - cx) * (ys - cy)) / den
    l2 = 1 - l0 - l1
    inside = (l0 >= 0) & (l1 >= 0) & (l2 >= 0)
    if not inside.any():
        return
    if tex is not None:
        u = (l0 * uv[0, 0] + l1 * uv[1, 0] + l2 * uv[2, 0]) * tex.shape[1]
        v = (l0 * uv[0, 1] + l1 * uv[1, 1] + l2 * uv[2, 1]) * tex.shape[0]
        ui = np.clip(u.astype(np.int64), 0, tex.shape[1] - 1)
        vi = np.clip(v.astype(np.int64), 0, tex.shape[0] - 1)
        src = tex[vi, ui]
        if vcol is not None:
            src = src * np.asarray(vcol, dtype=np.float32)
    else:
        src = np.broadcast_to(np.array(col, dtype=np.float32), ys.shape + (4,))
    region = canvas[y0:y1 + 1, x0:x1 + 1]
    a = (src[..., 3:4] * inside[..., None])
    region[..., :3] = src[..., :3] * a + region[..., :3] * (1 - a)
    region[..., 3:4] = np.maximum(region[..., 3:4], a)


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return
    path, out = args[0], args[1]
    src = args[args.index('--src') + 1] if '--src' in args else 'replay'
    base_rule = args[args.index('--base') + 1] if '--base' in args else 'now'
    rects = '--rects' in args
    draws, stagings, textures, bufs = parse(path)
    decoded = {k: decode_texture(t) for k, t in textures.items()}
    kept = [s for s in stagings if s['kind'] == 1]
    submit = [s for s in stagings if s['kind'] == 0]
    if src.startswith('ring'):
        # 0.26z21: the game's own packed copy of one allocator frame (type 5): each batch at its offset from the ring
        # bases (+0xa30 vertices, +0xa38 indices of the struct), the layout the draws' base vertices and offsets count in
        ring = bufs.get('ring', {})
        epochs = sorted(ring)
        e = epochs[int(src.split(':')[1])] if ':' in src else epochs[-1]
        R = ring[e]
        v, i = bytearray(0x100000), bytearray(0x40000)
        for r in R:
            a30, a38 = r['S'][4], r['S'][5]
            buf, at = (v, r['dest'] - a30) if r['kind'] == 1 else (i, r['dest'] - a38)
            if 0 <= at and at + len(r['bytes']) <= len(buf):
                buf[at:at + len(r['bytes'])] = r['bytes']
        submit = [{'v': bytes(v), 'i': bytes(i)}]
        src = 'submit'
        print('ring epoch', e, len(R), 'batches', file=sys.stderr)
    gi_base = bufs.get('gi') or (min(d['iaddr'] for d in draws) if draws else 0)
    W, H = 1920, 1080
    canvas = np.zeros((H, W, 4), dtype=np.float32)
    canvas[..., :3] = 0.08
    draw_img = Image.new('RGB', (W, H))
    dr = ImageDraw.Draw(draw_img)
    for d in draws:
        n = d['count']
        if src == 'replay':
            idx = np.frombuffer(d['idx'], dtype='<u2')
            if len(d['vtx']) < 4:
                continue
            vfirst = struct.unpack_from('<I', d['vtx'], 0)[0]
            vbytes = d['vtx'][4:]
        elif src == 'record':
            if not d['idx_rec'] or len(d['vtx_rec']) < 4:
                continue
            idx = np.frombuffer(d['idx_rec'], dtype='<u2')
            vfirst = struct.unpack_from('<I', d['vtx_rec'], 0)[0]
            vbytes = d['vtx_rec'][4:]
        else:
            st = submit[0] if src == 'submit' and submit else (kept[int(src.split(':')[1])] if src.startswith('kept:') and kept else None)
            if st is None:
                print('no such staging', file=sys.stderr)
                return
            off = d['iaddr'] - gi_base
            idx = np.frombuffer(st['i'][off:off + n * 2], dtype='<u2')
            vfirst, vbytes = 0, st['v']
        if '--canon' in args:
            # 0.26z18: the GPU layout the game's draws assume: quad q of the index stream at vertices 4q..4q+3 (the
            # draw's base vertex is 4 * its first quad), canonical indices; each quad's 80 bytes from the staging at
            # 80q + F, F the bytes of other allocations (the 24-byte quad...) before it: the smallest F at which the
            # draw's quads are rectangles.
            st = submit[0]
            vsrc = st['v']
            nq = n // 5
            q0 = (d['iaddr'] - gi_base) // 10

            def rect(o):
                if o < 0 or o + 80 > len(vsrc):
                    return False
                p = [struct.unpack_from('<3f', vsrc, o + 20 * k) for k in range(4)]
                if not np.isfinite(np.array(p)).all() or max(abs(c) for q in p for c in q) > 20000:
                    return False
                return (p[0][1] == p[1][1] and p[2][1] == p[3][1] and p[0][0] == p[2][0] and p[1][0] == p[3][0]
                        and p[0][2] == p[1][2] == p[2][2] == p[3][2])
            F = None
            for cand in range(0, 2048, 4):
                if all(rect(80 * (q0 + j) + cand) for j in range(min(nq, 6))):
                    F = cand
                    break
            d['shift'] = F
            if F is None or nq == 0:
                continue
            idx = np.array([v for j in range(nq) for v in (4 * j, 4 * j + 1, 4 * j + 2, 4 * j + 3, 0xffff)], dtype=np.uint16)
            vfirst = d['base_rec']
            vbytes = vsrc[80 * q0 + F:80 * (q0 + nq) + F]
            base_rule = 'orig'
        if len(idx) < n:
            continue
        base = d['base_now'] if base_rule == 'now' else d['base_rec']
        if '--canon' in args:
            base = d['base_rec']
        valid = idx[idx != 0xffff]
        if base_rule == 'rebase' and len(valid):
            base = d['base_rec'] - int(valid.min())
        stride = d['stride'] or 20
        nverts = len(vbytes) // stride
        Wm, Vm, Pm = matrix(d['ubo_vs'], 8), matrix(d['ubo_vs'], 0), matrix(d['ubo_vs'], 4)
        if Wm is None:
            continue
        M = Wm @ Vm @ Pm
        vpx, vpy, vpw, vph = d['vpx'], d['vpy'], d['vpw'], d['vph']
        sx, sy = W / max(d['rtw'], 1), H / max(d['rth'], 1)  # the render target to the 1920x1080 canvas
        tex = decoded.get(d['tex'])

        # --align: the batch's vertices may start 4..16 bytes past base * stride (a batch of another vertex size, e.g. a
        # 24-byte quad, before it in the staging): the smallest shift whose vertices all look like GUI vertices
        shift = 0
        if '--align' in args and '--canon' not in args:
            vi = [int(i) for i in idx[:n] if i != 0xffff]
            for cand in range(0, stride, 4):
                good = True
                for i in vi:
                    o = (base + i - vfirst) * stride + cand
                    if o < 0 or o + stride > len(vbytes):
                        good = False
                        break
                    x, y, z = struct.unpack_from('<3f', vbytes, o)
                    uu, vv = half(vbytes[o + 16:o + 20])
                    if not (np.isfinite([x, y, z, uu, vv]).all() and abs(z) < 1000 and abs(x) < 10000 and abs(y) < 10000
                            and abs(uu) < 64 and abs(vv) < 64):
                        good = False
                        break
                if good:
                    shift = cand
                    break
            d['shift'] = shift

        def vertex(i):
            k = base + int(i) - vfirst
            if k < 0 or k >= nverts:
                return None
            o = k * stride + shift
            raw = vbytes[o:o + stride]
            if len(raw) < stride:
                return None
            x, y, z = struct.unpack_from('<3f', raw, 0)
            u, v = half(raw[16:20]) if stride >= 20 else (0.0, 0.0)
            c = np.array([x, y, z, 1.0]) @ M
            if abs(c[3]) < 1e-9:
                return None
            ndc = c[:2] / c[3]
            px = (vpx + (ndc[0] * 0.5 + 0.5) * vpw) * sx
            py = (vpy + (0.5 - ndc[1] * 0.5) * vph) * sy  # (NDC y up)
            col = np.frombuffer(raw[12:16], dtype=np.uint8).astype(np.float32) / 255.0
            return (px, py, float(u), float(v), col)

        col = (((d['seq'] * 67) % 200 + 55) / 255, ((d['seq'] * 131) % 200 + 55) / 255, ((d['seq'] * 29) % 200 + 55) / 255, 0.5)
        for tri in triangles(idx[:n], d['prim']):
            vs = [vertex(i) for i in tri]
            if any(v is None for v in vs):
                continue
            p = np.array([[v[0], v[1]] for v in vs], dtype=np.float32)
            if np.abs(p).max() > 20000:
                continue
            uv = np.array([[v[2], v[3]] for v in vs], dtype=np.float32)
            vcol = np.mean([v[4] for v in vs], axis=0)
            if rects:
                dr.polygon([tuple(q) for q in p], outline=tuple(int(c * 255) for c in col[:3]))
            else:
                raster(canvas, p, uv, vcol if tex is None else col, tex, vcol)
        if '--list' in args:
            print(d['seq'], 'count', n, 'base now/rec', d['base_now'], d['base_rec'], 'idx', list(idx[:6]),
                  'T', np.round(Wm[3], 1).tolist(), 'tex', hex(d['tex']), 'shift', d.get('shift'))
    if rects:
        draw_img.save(out)
    else:
        Image.fromarray((np.clip(canvas[..., :3], 0, 1) * 255).astype(np.uint8)).save(out)
    print(len(draws), 'draws,', len(textures), 'textures,', len(stagings), 'stagings ->', out)


if __name__ == '__main__':
    main()
