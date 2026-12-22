package io.github.klark231.mhs3port;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

// 7z extraction for mods shared as .7z: LZMA and LZMA2 (what 7-Zip uses for everything but programs), stored files,
// solid blocks, a compressed header. No encryption, BCJ/delta filters or other methods: those say so.
final class SevenZip {
    private SevenZip() {}

    static boolean is7z(byte[] h) {
        return h.length >= 6 && h[0] == '7' && h[1] == 'z' && (h[2] & 0xFF) == 0xBC && (h[3] & 0xFF) == 0xAF
                && h[4] == 0x27 && h[5] == 0x1C;
    }

    /** Extracts a .7z into dest; returns the files written */
    static List<File> extract(File archive, File dest) throws IOException {
        byte[] d = Files.readAllBytes(archive.toPath());
        if (d.length < 32 || !is7z(d)) throw new IOException("not a 7z archive");
        long next = le64(d, 12), nextSize = le64(d, 20);
        if (32 + next + nextSize > d.length || nextSize <= 0) throw new IOException("the 7z archive is cut short");
        Reader r = new Reader(Arrays.copyOfRange(d, (int) (32 + next), (int) (32 + next + nextSize)));
        int t = r.u8();
        if (t == 0x17) {  // the header is itself packed: unpack it first
            Streams s = streams(r);
            byte[] h = unpackFolder(d, s, 0);
            r = new Reader(h);
            t = r.u8();
        }
        if (t != 0x01) throw new IOException("unsupported 7z header");
        Streams s = null;
        t = r.u8();
        if (t == 0x02) {  // archive properties
            for (long p; (p = r.num()) != 0; ) r.skip(r.num());
            t = r.u8();
        }
        if (t == 0x03) {  // additional streams: unused by 7-Zip
            streams(r);
            t = r.u8();
        }
        if (t == 0x04) {
            s = streams(r);
            t = r.u8();
        }
        List<String> names = new ArrayList<>();
        boolean[] empty = null, emptyFile = null;
        int nf = 0;
        if (t == 0x05) {
            nf = (int) r.num();
            for (int p; (p = r.u8()) != 0; ) {
                long size = r.num();
                Reader b = new Reader(r.bytes((int) size));
                if (p == 14) empty = b.bits(nf);
                else if (p == 15) emptyFile = b.bits(count(empty));
                else if (p == 17) {
                    if (b.u8() != 0) throw new IOException("unsupported 7z names");
                    String all = new String(b.rest(), StandardCharsets.UTF_16LE);
                    int at = 0;
                    for (int i = 0; i < nf; i++) {
                        int z = all.indexOf('\0', at);
                        if (z < 0) z = all.length();
                        names.add(all.substring(at, z));
                        at = z + 1;
                    }
                }
            }
        }
        if (names.size() != nf) throw new IOException("the 7z archive has no file names");
        List<File> written = new ArrayList<>();
        int stream = 0, emptyIndex = 0;
        // unpack folder by folder, cutting each into its files
        int folder = -1;
        byte[] unpacked = null;
        int inFolder = 0, at = 0;
        for (int i = 0; i < nf; i++) {
            File out = safeJoin(dest, names.get(i));
            if (empty != null && empty[i]) {
                boolean isFile = emptyFile != null && emptyFile[emptyIndex];
                emptyIndex++;
                if (isFile) {
                    Files.createDirectories(out.getParentFile().toPath());
                    Files.write(out.toPath(), new byte[0]);
                    written.add(out);
                } else {
                    Files.createDirectories(out.toPath());
                }
                continue;
            }
            if (s == null) throw new IOException("the 7z archive has no data");
            while (unpacked == null || inFolder >= s.perFolder[folder]) {
                folder++;
                if (folder >= s.folders.size()) throw new IOException("the 7z archive is cut short");
                unpacked = s.perFolder[folder] == 0 ? null : unpackFolder(d, s, folder);
                inFolder = 0;
                at = 0;
                if (unpacked == null) continue;
            }
            long size = s.sizes.get(stream++);
            if (at + size > unpacked.length) throw new IOException("the 7z archive is damaged");
            Files.createDirectories(out.getParentFile().toPath());
            try (java.io.OutputStream o = Files.newOutputStream(out.toPath())) {
                o.write(unpacked, at, (int) size);
            }
            written.add(out);
            at += size;
            inFolder++;
        }
        return written;
    }

    private static int count(boolean[] b) {
        int n = 0;
        if (b != null) for (boolean x : b) if (x) n++;
        return n;
    }

    // ---- structure ----

    static final class Coder {
        byte[] id, props;
    }

    static final class Folder {
        final List<Coder> coders = new ArrayList<>();
        long[] unpackSizes;
    }

    static final class Streams {
        long packPos;
        long[] packSizes = new long[0];
        final List<Folder> folders = new ArrayList<>();
        int[] perFolder;
        final List<Long> sizes = new ArrayList<>();  // each file's size, in folder order
    }

    private static Streams streams(Reader r) throws IOException {
        Streams s = new Streams();
        for (int t; (t = r.u8()) != 0; ) {
            if (t == 6) {
                s.packPos = r.num();
                int n = (int) r.num();
                s.packSizes = new long[n];
                for (int p; (p = r.u8()) != 0; ) {
                    if (p == 9) for (int i = 0; i < n; i++) s.packSizes[i] = r.num();
                    else if (p == 10) crcs(r, n);
                    else throw new IOException("unsupported 7z pack info");
                }
            } else if (t == 7) {
                if (r.u8() != 11) throw new IOException("unsupported 7z folders");
                int n = (int) r.num();
                if (r.u8() != 0) throw new IOException("unsupported 7z folders");
                int[] outs = new int[n];
                for (int i = 0; i < n; i++) outs[i] = folder(r, s);
                if (r.u8() != 12) throw new IOException("unsupported 7z folders");
                for (int i = 0; i < n; i++) {
                    long[] u = new long[outs[i]];
                    for (int k = 0; k < u.length; k++) u[k] = r.num();
                    s.folders.get(i).unpackSizes = u;
                }
                for (int p; (p = r.u8()) != 0; ) {
                    if (p == 10) crcs(r, n);
                    else throw new IOException("unsupported 7z folders");
                }
            } else if (t == 8) {
                int n = s.folders.size();
                s.perFolder = new int[n];
                Arrays.fill(s.perFolder, 1);
                int p = r.u8();
                if (p == 13) {
                    for (int i = 0; i < n; i++) s.perFolder[i] = (int) r.num();
                    p = r.u8();
                }
                for (int i = 0; i < n; i++) {
                    int k = s.perFolder[i];
                    if (k == 0) continue;
                    long total = s.folders.get(i).unpackSizes[0], sum = 0;
                    if (p == 9) for (int j = 0; j < k - 1; j++) {
                        long v = r.num();
                        s.sizes.add(v);
                        sum += v;
                    }
                    s.sizes.add(total - sum);
                }
                if (p == 9) p = r.u8();
                while (p != 0) {
                    if (p == 10) {
                        int k = 0;
                        for (int i = 0; i < n; i++) k += s.perFolder[i];
                        crcs(r, k);
                    } else throw new IOException("unsupported 7z streams");
                    p = r.u8();
                }
            } else throw new IOException("unsupported 7z streams");
        }
        if (s.perFolder == null) {  // no substreams: a file per folder
            s.perFolder = new int[s.folders.size()];
            Arrays.fill(s.perFolder, 1);
            for (Folder f : s.folders) s.sizes.add(f.unpackSizes[0]);
        }
        return s;
    }

    private static int folder(Reader r, Streams s) throws IOException {
        Folder f = new Folder();
        int nc = (int) r.num(), outs = 0, ins = 0;
        for (int i = 0; i < nc; i++) {
            int flags = r.u8();
            Coder c = new Coder();
            c.id = r.bytes(flags & 15);
            int ni = 1, no = 1;
            if ((flags & 0x10) != 0) {
                ni = (int) r.num();
                no = (int) r.num();
            }
            c.props = (flags & 0x20) != 0 ? r.bytes((int) r.num()) : new byte[0];
            if ((flags & 0x80) != 0) throw new IOException("unsupported 7z coder");
            f.coders.add(c);
            ins += ni;
            outs += no;
        }
        for (int i = 0; i < outs - 1; i++) {
            r.num();
            r.num();
        }
        int packed = ins - (outs - 1);
        if (packed > 1) for (int i = 0; i < packed; i++) r.num();
        s.folders.add(f);
        return outs;
    }

    private static void crcs(Reader r, int n) throws IOException {
        int all = r.u8();
        boolean[] def = all != 0 ? null : r.bits(n);
        for (int i = 0; i < n; i++) if (def == null || def[i]) r.skip(4);
    }

    private static byte[] unpackFolder(byte[] d, Streams s, int index) throws IOException {
        long pos = 32 + s.packPos;
        for (int i = 0; i < index; i++) pos += s.packSizes[i];
        Folder f = s.folders.get(index);
        if (f.coders.size() != 1) throw new IOException("7z archives with filters (BCJ, delta) aren't supported: zip it instead");
        Coder c = f.coders.get(0);
        long size = f.unpackSizes[0];
        if (size > Integer.MAX_VALUE - 64) throw new IOException("a block of the 7z archive is too big");
        if (pos + s.packSizes[index] > d.length) throw new IOException("the 7z archive is cut short");
        int from = (int) pos, len = (int) s.packSizes[index];
        if (c.id.length == 1 && c.id[0] == 0) return Arrays.copyOfRange(d, from, from + (int) size);
        if (c.id.length == 3 && c.id[0] == 3 && c.id[1] == 1 && c.id[2] == 1) {
            if (c.props.length < 5) throw new IOException("the 7z archive is damaged");
            Lzma l = new Lzma(d, from, from + len, (int) size, dict(c.props, 1));
            l.props(c.props[0] & 0xFF);
            l.reset(true);
            l.range(from, from + len);
            l.decode((int) size);
            return l.out;
        }
        if (c.id.length == 1 && c.id[0] == 0x21) return lzma2(d, from, from + len, (int) size, c.props.length > 0 ? c.props[0] : 0);
        throw new IOException("this 7z compression method isn't supported: zip it instead");
    }

    private static int dict(byte[] p, int at) {
        return (p[at] & 0xFF) | (p[at + 1] & 0xFF) << 8 | (p[at + 2] & 0xFF) << 16 | (p[at + 3] & 0xFF) << 24;
    }

    private static byte[] lzma2(byte[] d, int from, int end, int size, int prop) throws IOException {
        int dictSize = prop >= 40 ? -1 : (2 | (prop & 1)) << (prop / 2 + 11);
        Lzma l = new Lzma(d, from, end, size, dictSize);
        int p = from;
        boolean needProps = true;
        while (true) {
            if (p >= end) throw new IOException("the 7z archive is cut short");
            int ctl = d[p++] & 0xFF;
            if (ctl == 0) break;
            if (ctl < 0x80) {  // stored chunk (1: with a dictionary reset)
                int n = ((d[p] & 0xFF) << 8 | (d[p + 1] & 0xFF)) + 1;
                p += 2;
                l.copy(d, p, n);
                p += n;
                continue;
            }
            int un = (((ctl & 0x1F) << 16) | (d[p] & 0xFF) << 8 | (d[p + 1] & 0xFF)) + 1;
            int pk = ((d[p + 2] & 0xFF) << 8 | (d[p + 3] & 0xFF)) + 1;
            p += 4;
            int mode = (ctl >> 5) & 3;
            if (mode >= 2) {
                l.props(d[p++] & 0xFF);
                needProps = false;
            } else if (needProps) throw new IOException("the 7z archive is damaged");
            l.reset(mode >= 1);
            l.range(p, p + pk);
            l.decode(un);
            p += pk;
        }
        return l.out;
    }

    // ---- LZMA ----

    static final class Lzma {
        final byte[] in, out;
        int pos, inEnd, outPos;
        int range, code;
        int lc, lp, pb;
        int state, rep0, rep1, rep2, rep3;
        short[] literal, isMatch = new short[192], isRep = new short[12], isRepG0 = new short[12],
                isRepG1 = new short[12], isRepG2 = new short[12], isRep0Long = new short[192], posSlot = new short[256],
                posSpecial = new short[114], align = new short[16];
        final Len len = new Len(), repLen = new Len();

        Lzma(byte[] in, int from, int end, int size, int dictSize) {
            this.in = in;
            this.pos = from;
            this.inEnd = end;
            this.out = new byte[size];
        }

        void props(int p) throws IOException {
            if (p >= 9 * 5 * 5) throw new IOException("the 7z archive is damaged");
            lc = p % 9;
            p /= 9;
            lp = p % 5;
            pb = p / 5;
            literal = new short[0x300 << (lc + lp)];
        }

        void reset(boolean probs) {
            if (probs) {
                for (short[] a : new short[][] {literal, isMatch, isRep, isRepG0, isRepG1, isRepG2, isRep0Long, posSlot,
                        posSpecial, align}) Arrays.fill(a, (short) 1024);
                len.reset();
                repLen.reset();
                state = 0;
                rep0 = rep1 = rep2 = rep3 = 0;
            }
        }

        void range(int from, int end) throws IOException {
            pos = from;
            inEnd = end;
            if (end - from < 5) throw new IOException("the 7z archive is cut short");
            pos++;  // always 0
            code = 0;
            range = -1;
            for (int i = 0; i < 4; i++) code = code << 8 | (in[pos++] & 0xFF);
        }

        void copy(byte[] src, int at, int n) throws IOException {
            if (outPos + n > out.length) throw new IOException("the 7z archive is damaged");
            System.arraycopy(src, at, out, outPos, n);
            outPos += n;
        }

        private void normalize() {
            if ((range & 0xFF000000) == 0) {
                range <<= 8;
                code = code << 8 | (pos < inEnd ? in[pos++] & 0xFF : 0);
            }
        }

        int bit(short[] p, int i) {
            int b = (range >>> 11) * p[i];
            if (Integer.compareUnsigned(code, b) < 0) {
                range = b;
                p[i] += (2048 - p[i]) >>> 5;
                normalize();
                return 0;
            }
            range -= b;
            code -= b;
            p[i] -= p[i] >>> 5;
            normalize();
            return 1;
        }

        int direct(int n) {
            int v = 0;
            for (int i = 0; i < n; i++) {
                range >>>= 1;
                int t = (code - range) >>> 31;  // 1 if code < range
                code -= range & (t - 1);
                v = (v << 1) | (1 - t);
                normalize();
            }
            return v;
        }

        int tree(short[] p, int base, int bits) {
            int m = 1;
            for (int i = 0; i < bits; i++) m = (m << 1) | bit(p, base + m);
            return m - (1 << bits);
        }

        int reverse(short[] p, int base, int bits) {
            int m = 1, v = 0;
            for (int i = 0; i < bits; i++) {
                int b = bit(p, base + m);
                m = (m << 1) | b;
                v |= b << i;
            }
            return v;
        }

        final class Len {
            final short[] choice = new short[2], low = new short[16 << 3], mid = new short[16 << 3], high = new short[256];

            void reset() {
                Arrays.fill(choice, (short) 1024);
                Arrays.fill(low, (short) 1024);
                Arrays.fill(mid, (short) 1024);
                Arrays.fill(high, (short) 1024);
            }

            int decode(int posState) {
                if (bit(choice, 0) == 0) return tree(low, posState << 3, 3);
                if (bit(choice, 1) == 0) return 8 + tree(mid, posState << 3, 3);
                return 16 + tree(high, 0, 8);
            }
        }

        void decode(int n) throws IOException {
            int end = outPos + n;
            if (end > out.length) throw new IOException("the 7z archive is damaged");
            int pbMask = (1 << pb) - 1, lpMask = (1 << lp) - 1;
            while (outPos < end) {
                int ps = outPos & pbMask;
                if (bit(isMatch, (state << 4) + ps) == 0) {
                    int prev = outPos > 0 ? out[outPos - 1] & 0xFF : 0;
                    int base = 0x300 * (((outPos & lpMask) << lc) + (prev >>> (8 - lc)));
                    int sym = 1;
                    if (state >= 7) {
                        int match = out[outPos - rep0 - 1] & 0xFF;
                        do {
                            int mb = (match >>> 7) & 1;
                            match <<= 1;
                            int b = bit(literal, base + ((1 + mb) << 8) + sym);
                            sym = (sym << 1) | b;
                            if (mb != b) break;
                        } while (sym < 0x100);
                    }
                    while (sym < 0x100) sym = (sym << 1) | bit(literal, base + sym);
                    out[outPos++] = (byte) sym;
                    state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
                    continue;
                }
                int length;
                if (bit(isRep, state) != 0) {
                    if (outPos == 0) throw new IOException("the 7z archive is damaged");
                    if (bit(isRepG0, state) == 0) {
                        if (bit(isRep0Long, (state << 4) + ps) == 0) {
                            state = state < 7 ? 9 : 11;
                            out[outPos] = out[outPos - rep0 - 1];
                            outPos++;
                            continue;
                        }
                    } else {
                        int dist;
                        if (bit(isRepG1, state) == 0) dist = rep1;
                        else {
                            if (bit(isRepG2, state) == 0) dist = rep2;
                            else {
                                dist = rep3;
                                rep3 = rep2;
                            }
                            rep2 = rep1;
                        }
                        rep1 = rep0;
                        rep0 = dist;
                    }
                    length = repLen.decode(ps);
                    state = state < 7 ? 8 : 11;
                } else {
                    rep3 = rep2;
                    rep2 = rep1;
                    rep1 = rep0;
                    length = len.decode(ps);
                    state = state < 7 ? 7 : 10;
                    int lenState = Math.min(length, 3);
                    int slot = tree(posSlot, lenState << 6, 6);
                    if (slot < 4) rep0 = slot;
                    else {
                        int bits = (slot >>> 1) - 1;
                        int dist = (2 | (slot & 1)) << bits;
                        if (slot < 14) dist += reverse(posSpecial, dist - slot - 1, bits);
                        else {
                            dist += direct(bits - 4) << 4;
                            dist += reverse(align, 0, 4);
                        }
                        rep0 = dist;
                    }
                    if (rep0 == -1) break;  // end marker
                }
                length += 2;
                if (rep0 >= outPos || rep0 < 0) throw new IOException("the 7z archive is damaged");
                int src = outPos - rep0 - 1;
                int m = Math.min(length, end - outPos);
                for (int i = 0; i < m; i++) out[outPos++] = out[src++];
            }
        }
    }

    // ---- bytes ----

    private static final class Reader {
        final byte[] b;
        int p;

        Reader(byte[] b) { this.b = b; }

        int u8() throws IOException {
            if (p >= b.length) throw new IOException("the 7z header is cut short");
            return b[p++] & 0xFF;
        }

        long num() throws IOException {
            int first = u8();
            int mask = 0x80;
            long v = 0;
            for (int i = 0; i < 8; i++) {
                if ((first & mask) == 0) return v | ((long) (first & (mask - 1)) << (8 * i));
                v |= (long) u8() << (8 * i);
                mask >>>= 1;
            }
            return v;
        }

        byte[] bytes(int n) throws IOException {
            if (n < 0 || p + n > b.length) throw new IOException("the 7z header is cut short");
            byte[] r = Arrays.copyOfRange(b, p, p + n);
            p += n;
            return r;
        }

        void skip(long n) throws IOException {
            if (n < 0 || p + n > b.length) throw new IOException("the 7z header is cut short");
            p += (int) n;
        }

        byte[] rest() { return Arrays.copyOfRange(b, p, b.length); }

        boolean[] bits(int n) throws IOException {
            boolean[] r = new boolean[n];
            int cur = 0, mask = 0;
            for (int i = 0; i < n; i++) {
                if (mask == 0) {
                    cur = u8();
                    mask = 0x80;
                }
                r[i] = (cur & mask) != 0;
                mask >>>= 1;
            }
            return r;
        }
    }

    private static long le64(byte[] d, int i) {
        long v = 0;
        for (int k = 7; k >= 0; k--) v = v << 8 | (d[i + k] & 0xFF);
        return v;
    }

    private static File safeJoin(File dest, String name) throws IOException {
        String n = name.replace('\\', '/');
        while (n.startsWith("/")) n = n.substring(1);
        StringBuilder clean = new StringBuilder();
        for (String part : n.split("/")) {
            if (part.isEmpty() || part.equals(".")) continue;
            if (part.equals("..")) throw new IOException("the archive has a path that leaves its folder: " + name);
            if (clean.length() > 0) clean.append('/');
            clean.append(part);
        }
        File root = dest.getCanonicalFile();
        File target = clean.length() == 0 ? root : new File(root, clean.toString()).getCanonicalFile();
        if (!target.equals(root) && !target.getPath().startsWith(root.getPath() + File.separator))
            throw new IOException("the archive has a path that leaves its folder: " + name);
        return target;
    }
}
