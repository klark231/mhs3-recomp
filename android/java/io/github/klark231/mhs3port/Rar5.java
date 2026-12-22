package io.github.klark231.mhs3port;

// RAR5 extraction (from the MHR Port Tool), for mods shared as .rar: stored and compressed files, filters, no
// encryption or volumes.

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;
import java.util.zip.CRC32;

/**
 * A RAR5 extractor with no dependencies (as Silver KA's, in Java): stored and compressed files (methods 1-5: LZ +
 * Huffman, the DELTA / E8 / E8E9 / ARM filters), solid archives, UTF-8 names, CRC32 checked. Not supported: encrypted
 * or multi-volume archives, RAR 4 and older, RAR 7's compression version 1.
 */
final class Rar5 {
    /** what went wrong, in words (a RuntimeException: the decoder throws it from deep inside) */
    static final class RarException extends RuntimeException {
        RarException(String key, Object... args) {
            super(String.format(java.util.Locale.ROOT, MESSAGES.getOrDefault(key, key), args));
        }
    }

    private static final java.util.Map<String, String> MESSAGES = new java.util.HashMap<>();

    static {
        MESSAGES.put("err_rar_old", "old RAR (version 4) isn't supported: save it again as RAR5 or ZIP");
        MESSAGES.put("err_rar_encrypted", "encrypted RAR archives aren't supported");
        MESSAGES.put("err_rar_multivolume", "multi-volume RAR archives aren't supported");
        MESSAGES.put("err_rar_version", "RAR compression version %s isn't supported");
        MESSAGES.put("err_rar_truncated", "the RAR archive is cut short");
        MESSAGES.put("err_rar_bad_data", "the RAR archive is damaged");
        MESSAGES.put("err_rar_too_big", "a file in the RAR archive is too big");
        MESSAGES.put("err_rar_crc", "checksum mismatch for %s");
        MESSAGES.put("err_unsafe_path", "the archive has a path that leaves its folder: %s");
    }

    private Rar5() {}

    static final byte[] SIG5 = {'R', 'a', 'r', '!', 0x1A, 0x07, 0x01, 0x00};
    static final int NC = 306, DC = 64, LDC = 16, RC = 44, BC = 20;

    public static boolean isRar5(byte[] head) {
        if (head.length < 8) return false;
        for (int i = 0; i < 8; i++) if (head[i] != SIG5[i]) return false;
        return true;
    }

    // ---- utils ----

    private static long[] vint(byte[] b, int p) {
        long r = 0;
        int s = 0;
        while (true) {
            if (p >= b.length) throw new RarException("err_rar_truncated");
            int c = b[p++] & 0xFF;
            if (s < 63) r |= (long) (c & 0x7F) << s;
            s += 7;
            if ((c & 0x80) == 0) return new long[] {r, p};
        }
    }

    /** Canonical Huffman, 15-bit lookup: entry = (symbol << 4) | length. */
    static int[] buildTable(int[] lens, int from, int n) {
        int[] count = new int[16];
        for (int i = 0; i < n; i++) if (lens[from + i] != 0) count[lens[from + i]]++;
        int[] next = new int[17];
        int code = 0;
        for (int bits = 1; bits < 16; bits++) {
            code = bits > 1 ? (code + count[bits - 1]) << 1 : 0;
            next[bits] = code;
        }
        int[] tbl = new int[32768];
        for (int sym = 0; sym < n; sym++) {
            int l = lens[from + sym];
            if (l == 0) continue;
            int c = next[l]++;
            int a = c << (15 - l), b = (c + 1) << (15 - l);
            if (b > 32768) throw new RarException("err_rar_bad_data");
            java.util.Arrays.fill(tbl, a, b, (sym << 4) | l);
        }
        return tbl;
    }

    /** The output (and, in solid archives, the history the next file's copies reach back into). */
    static final class Out {
        byte[] b = new byte[1 << 16];
        int n;

        void put(int v) {
            if (n == b.length) grow(n + 1);
            b[n++] = (byte) v;
        }

        void grow(int need) {
            int size = b.length;
            while (size < need) size = size < (1 << 30) ? size * 2 : Integer.MAX_VALUE - 8;
            b = java.util.Arrays.copyOf(b, size);
        }

        void copy(int length, long dist) {
            if (dist > n || dist <= 0) throw new RarException("err_rar_bad_data");
            if (n + length > b.length) grow(n + length);
            int s = (int) (n - dist);
            if (dist >= length) {
                System.arraycopy(b, s, b, n, length);
            } else {
                for (int i = 0; i < length; i++) b[n + i] = b[s + i];
            }
            n += length;
        }
    }

    /** MSB-first bits of a byte array (32 zero bytes after it, as the decoder may peek past the end). */
    static final class Bits {
        final byte[] d;
        long pos;  // in bits

        Bits(byte[] d, long pos) {
            this.d = d;
            this.pos = pos;
        }

        int peek(int n) {  // n <= 16
            int p = (int) (pos >>> 3);
            int v = (d[p] & 0xFF) << 16 | (d[p + 1] & 0xFF) << 8 | (d[p + 2] & 0xFF);
            v = (v << (int) (pos & 7)) & 0xFFFFFF;
            return v >>> (24 - n);
        }

        int get(int n) {
            int v = peek(n);
            pos += n;
            return v;
        }

        int getBig(int n) {  // n up to 32, in pieces
            int v = 0;
            while (n > 0) {
                int k = Math.min(n, 16);
                v = (v << k) | get(k);
                n -= k;
            }
            return v;
        }
    }

    static final class Unpacker {
        final Out hist = new Out();
        long[] old = {0, 0, 0, 0};
        int lastLen;
        int[][] tabs;

        void reset() {
            old = new long[] {0, 0, 0, 0};
            lastLen = 0;
            tabs = null;
        }

        byte[] unpack(byte[] packed, long usizeL, boolean solid) {
            if (!solid) {
                hist.n = 0;
                reset();
            }
            if (usizeL > Integer.MAX_VALUE - 64) throw new RarException("err_rar_too_big");
            final int usize = (int) usizeL;
            final Out out = hist;
            final int base = out.n;
            final byte[] data = java.util.Arrays.copyOf(packed, packed.length + 32);
            final int ndata = packed.length;
            int posByte = 0;
            List<long[]> filters = new ArrayList<>();
            long[] old = this.old;
            int lastLen = this.lastLen;
            int[][] tabs = this.tabs;
            final long target = (long) base + usize;

            while (true) {
                if (posByte + 3 > ndata) throw new RarException("err_rar_truncated");
                int flags = data[posByte] & 0xFF, chk = data[posByte + 1] & 0xFF;
                int nbytes = ((flags >> 3) & 3) + 1;
                if (nbytes == 4) throw new RarException("err_rar_bad_data");
                long bsize = 0;
                for (int i = 0; i < nbytes; i++) bsize |= (long) (data[posByte + 2 + i] & 0xFF) << (8 * i);
                int x = 0x5A ^ flags;
                for (int i = 0; i < nbytes; i++) x ^= (int) ((bsize >> (8 * i)) & 0xFF);
                if (x != chk) throw new RarException("err_rar_bad_data");
                int bitsize = (flags & 7) + 1;
                boolean lastBlock = (flags & 0x40) != 0, tablePresent = (flags & 0x80) != 0;
                int bstart = posByte + 2 + nbytes;
                long endBit = (bstart + bsize - 1) * 8 + bitsize;
                if (bstart + bsize > ndata) throw new RarException("err_rar_truncated");
                Bits in = new Bits(data, (long) bstart * 8);

                if (tablePresent) {
                    int[] bl = new int[BC];
                    for (int i = 0; i < BC; ) {
                        int n = in.get(4);
                        if (n == 15) {
                            int z = in.get(4);
                            if (z == 0) {
                                bl[i++] = 15;
                            } else {
                                z += 2;
                                while (z > 0 && i < BC) {
                                    bl[i++] = 0;
                                    z--;
                                }
                            }
                        } else {
                            bl[i++] = n;
                        }
                    }
                    int[] bd = buildTable(bl, 0, BC);
                    int total = NC + DC + LDC + RC;
                    int[] lens = new int[total];
                    for (int i = 0; i < total; ) {
                        int e = bd[in.peek(15)];
                        int ln = e & 15;
                        if (ln == 0) throw new RarException("err_rar_bad_data");
                        in.pos += ln;
                        int num = e >> 4;
                        if (num < 16) {
                            lens[i++] = num;
                        } else if (num < 18) {
                            int n = num == 16 ? in.get(3) + 3 : in.get(7) + 11;
                            if (i == 0) throw new RarException("err_rar_bad_data");
                            int v = lens[i - 1];
                            while (n > 0 && i < total) {
                                lens[i++] = v;
                                n--;
                            }
                        } else {
                            int n = num == 18 ? in.get(3) + 3 : in.get(7) + 11;
                            while (n > 0 && i < total) {
                                lens[i++] = 0;
                                n--;
                            }
                        }
                    }
                    tabs = new int[][] {buildTable(lens, 0, NC), buildTable(lens, NC, DC), buildTable(lens, NC + DC, LDC),
                        buildTable(lens, NC + DC + LDC, RC)};
                }
                if (tabs == null) throw new RarException("err_rar_bad_data");
                int[] ld = tabs[0], dd = tabs[1], ldd = tabs[2], rd = tabs[3];

                while (in.pos < endBit) {
                    int e = ld[in.peek(15)];
                    int ln = e & 15;
                    if (ln == 0) throw new RarException("err_rar_bad_data");
                    in.pos += ln;
                    int sym = e >> 4;
                    if (sym < 256) {
                        out.put(sym);
                        continue;
                    }
                    if (sym == 256) {  // a filter
                        long[] vals = new long[2];
                        for (int v = 0; v < 2; v++) {
                            int k = in.get(2) + 1;
                            long val = 0;
                            for (int j = 0; j < k; j++) val += (long) in.get(8) << (8 * j);
                            vals[v] = val;
                        }
                        int ftype = in.get(3);
                        int ch = 0;
                        if (ftype == 0) ch = in.get(5) + 1;
                        filters.add(new long[] {out.n + vals[0], vals[1], ftype, ch});
                        continue;
                    }
                    if (sym == 257) {
                        if (lastLen != 0) out.copy(lastLen, old[0]);
                        continue;
                    }
                    if (sym < 262) {
                        int idx = sym - 258;
                        long dist = old[idx];
                        for (int k = idx; k > 0; k--) old[k] = old[k - 1];
                        old[0] = dist;
                        int e2 = rd[in.peek(15)];
                        int ln2 = e2 & 15;
                        if (ln2 == 0) throw new RarException("err_rar_bad_data");
                        in.pos += ln2;
                        int length = slotLen(e2 >> 4, in);
                        lastLen = length;
                        out.copy(length, dist);
                        continue;
                    }
                    int length = slotLen(sym - 262, in);
                    int e3 = dd[in.peek(15)];
                    int ln3 = e3 & 15;
                    if (ln3 == 0) throw new RarException("err_rar_bad_data");
                    in.pos += ln3;
                    int ds = e3 >> 4;
                    long dist;
                    int dbits;
                    if (ds < 4) {
                        dist = 1 + ds;
                        dbits = 0;
                    } else {
                        dbits = ds / 2 - 1;
                        dist = 1 + ((long) (2 | (ds & 1)) << dbits);
                    }
                    if (dbits > 0) {
                        if (dbits >= 4) {
                            if (dbits > 4) dist += (long) in.getBig(dbits - 4) << 4;
                            int e4 = ldd[in.peek(15)];
                            int ln4 = e4 & 15;
                            if (ln4 == 0) throw new RarException("err_rar_bad_data");
                            in.pos += ln4;
                            dist += e4 >> 4;
                        } else {
                            dist += in.get(dbits);
                        }
                    }
                    if (dist > 0x100) {
                        length++;
                        if (dist > 0x2000) {
                            length++;
                            if (dist > 0x40000) length++;
                        }
                    }
                    old[3] = old[2];
                    old[2] = old[1];
                    old[1] = old[0];
                    old[0] = dist;
                    lastLen = length;
                    out.copy(length, dist);
                    if (out.n > target + 0x10000) throw new RarException("err_rar_bad_data");
                }
                if (lastBlock || out.n >= target) break;
                posByte = (int) (bstart + bsize);
            }

            this.old = old;
            this.lastLen = lastLen;
            this.tabs = tabs;
            if (out.n - base < usize) throw new RarException("err_rar_bad_data");
            byte[] result = java.util.Arrays.copyOfRange(out.b, base, base + usize);
            for (long[] f : filters) {
                long s = f[0] - base, length = f[1];
                if (length <= 0 || s < 0 || s + length > result.length) continue;
                filter(result, (int) s, (int) length, (int) f[2], (int) f[3]);
            }
            if (!solid) out.n = 0;
            else if (out.n > base + usize) out.n = base + usize;
            return result;
        }
    }

    static int slotLen(int slot, Bits in) {
        if (slot < 8) return 2 + slot;
        int lb = slot / 4 - 1;
        int length = 2 + ((4 | (slot & 3)) << lb);
        return length + in.getBig(lb);
    }

    // ---- filters (on the file's decoded bytes, at its offset in the file) ----

    static void filter(byte[] a, int s, int n, int ftype, int ch) {
        switch (ftype) {
            case 0: {  // DELTA
                byte[] dst = new byte[n];
                int src = s;
                for (int c = 0; c < ch; c++) {
                    int prev = 0;
                    for (int p = c; p < n; p += ch) {
                        prev = (prev - a[src++]) & 0xFF;
                        dst[p] = (byte) prev;
                    }
                }
                System.arraycopy(dst, 0, a, s, n);
                return;
            }
            case 1: case 2: {  // E8, E8E9
                int cmp2 = ftype == 2 ? 0xE9 : 0xE8;
                final long fs = 0x1000000L;
                int cur = 0;
                while (cur + 4 < n) {
                    int b = a[s + cur] & 0xFF;
                    cur++;
                    if (b == 0xE8 || b == cmp2) {
                        long off = (cur + (long) s) % fs;
                        long addr = le32(a, s + cur);
                        if ((addr & 0x80000000L) != 0) {
                            if (((addr + off) & 0x80000000L) == 0) put32(a, s + cur, (addr + fs) & 0xFFFFFFFFL);
                        } else {
                            if (((addr - fs) & 0x80000000L) != 0) put32(a, s + cur, (addr - off) & 0xFFFFFFFFL);
                        }
                        cur += 4;
                    }
                }
                return;
            }
            case 3: {  // ARM
                for (int cur = 0; cur < n - 3; cur += 4) {
                    if ((a[s + cur + 3] & 0xFF) == 0xEB) {
                        long off = (a[s + cur] & 0xFF) | (a[s + cur + 1] & 0xFF) << 8 | (a[s + cur + 2] & 0xFF) << 16;
                        off = (off - ((long) s + cur) / 4) & 0xFFFFFF;
                        a[s + cur] = (byte) off;
                        a[s + cur + 1] = (byte) (off >> 8);
                        a[s + cur + 2] = (byte) (off >> 16);
                    }
                }
                return;
            }
            default:
                throw new RarException("err_rar_bad_data");
        }
    }

    private static long le32(byte[] a, int p) {
        return (a[p] & 0xFFL) | (a[p + 1] & 0xFFL) << 8 | (a[p + 2] & 0xFFL) << 16 | (a[p + 3] & 0xFFL) << 24;
    }

    private static void put32(byte[] a, int p, long v) {
        a[p] = (byte) v;
        a[p + 1] = (byte) (v >> 8);
        a[p + 2] = (byte) (v >> 16);
        a[p + 3] = (byte) (v >> 24);
    }

    // ---- the archive ----

    /** dest/name, refusing names that climb out of dest */
    private static File safeJoin(File dest, String name) throws IOException {
        String n = name.replace('\\', '/');
        while (n.startsWith("/")) n = n.substring(1);
        StringBuilder clean = new StringBuilder();
        for (String part : n.split("/")) {
            if (part.isEmpty() || part.equals(".")) continue;
            if (part.equals("..")) throw new RarException("err_unsafe_path", name);
            if (clean.length() > 0) clean.append('/');
            clean.append(part);
        }
        File root = dest.getCanonicalFile();
        File target = clean.length() == 0 ? root : new File(root, clean.toString()).getCanonicalFile();
        if (!target.equals(root) && !target.getPath().startsWith(root.getPath() + File.separator))
            throw new RarException("err_unsafe_path", name);
        return target;
    }

    /** Extracts a RAR5 archive into dest. Returns the files written. */
    public static List<File> extract(File archive, File dest) throws IOException {
        byte[] raw = Files.readAllBytes(archive.toPath());
        if (!isRar5(raw)) throw new RarException("err_rar_old");
        Unpacker up = new Unpacker();
        List<File> written = new ArrayList<>();
        int pos = 8, n = raw.length;
        while (pos + 7 <= n) {
            int hstart = pos + 4;
            long[] v = vint(raw, hstart);
            long hsz = v[0];
            int p = (int) v[1];
            int hend = (int) (p + hsz);
            v = vint(raw, p); long htype = v[0]; p = (int) v[1];
            v = vint(raw, p); long hflags = v[0]; p = (int) v[1];
            long extra = 0, dsize = 0;
            if ((hflags & 1) != 0) { v = vint(raw, p); extra = v[0]; p = (int) v[1]; }
            if ((hflags & 2) != 0) { v = vint(raw, p); dsize = v[0]; p = (int) v[1]; }
            if (htype == 4) throw new RarException("err_rar_encrypted");
            if (htype == 5) break;
            if ((hflags & 0x18) != 0) throw new RarException("err_rar_multivolume");
            if (htype == 1) {
                v = vint(raw, p);
                if ((v[0] & 1) != 0) throw new RarException("err_rar_multivolume");
            } else if (htype == 2) {
                v = vint(raw, p); long ff = v[0]; p = (int) v[1];
                v = vint(raw, p); long usize = v[0]; p = (int) v[1];
                v = vint(raw, p); p = (int) v[1];  // attributes
                if ((ff & 2) != 0) p += 4;
                Long crc = null;
                if ((ff & 4) != 0) { crc = le32(raw, p); p += 4; }
                v = vint(raw, p); long comp = v[0]; p = (int) v[1];
                v = vint(raw, p); p = (int) v[1];  // host OS
                v = vint(raw, p); int nl = (int) v[0]; p = (int) v[1];
                String name = new String(raw, p, nl, StandardCharsets.UTF_8);
                boolean skip = false;
                if (extra != 0) {  // the extra area at the end of the header
                    int q = (int) (hend - extra);
                    while (q < hend) {
                        long[] sz = vint(raw, q);
                        long[] t = vint(raw, (int) sz[1]);
                        if (t[0] == 1) throw new RarException("err_rar_encrypted");
                        if (t[0] == 5) skip = true;  // a symlink / redirect
                        q = (int) (sz[1] + sz[0]);
                    }
                }
                int dataStart = hend;
                int dataEnd = (int) Math.min((long) hend + dsize, n);
                File target = safeJoin(dest, name);
                if ((ff & 1) != 0) {
                    target.mkdirs();
                } else if (!skip) {
                    int version = (int) (comp & 0x3F), method = (int) ((comp >> 7) & 7);
                    boolean solid = (comp & 0x40) != 0;
                    byte[] data;
                    if (method == 0) {
                        data = java.util.Arrays.copyOfRange(raw, dataStart, (int) Math.min(dataEnd, (long) dataStart + usize));
                    } else {
                        if (version != 0) throw new RarException("err_rar_version", version);
                        data = up.unpack(java.util.Arrays.copyOfRange(raw, dataStart, dataEnd), usize, solid);
                    }
                    if (crc != null) {
                        CRC32 c = new CRC32();
                        c.update(data);
                        if (c.getValue() != crc) throw new RarException("err_rar_crc", name);
                    }
                    File parent = target.getParentFile();
                    if (parent != null) parent.mkdirs();
                    try (OutputStream o = new FileOutputStream(target)) {
                        o.write(data);
                    }
                    written.add(target);
                }
            }
            pos = (int) (hend + dsize);
        }
        return written;
    }
}
