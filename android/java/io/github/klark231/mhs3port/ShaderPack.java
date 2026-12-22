package io.github.klark231.mhs3port;

import android.content.ContentResolver;
import android.net.Uri;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.HashSet;
import java.util.Locale;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

// The shader pack and the caches it goes with (runtime/src/nnsdk/nvn/program.cpp, record_shader and warmup_loop):
// <data>/mhs3_shaders.pack is the game's shaders in MH Rise's pack format ("RSPK", version 1 and the count, then
// per shader its print (8 bytes), stage (4: 5 is compute), code size (4), the 0x880-byte control section and the code).
// The runtime adds each shader the game uses (Persona 3 Reload keeps its shaders inside its Unreal packages, in a form
// no tool reads yet, so there is no pack made from the game files).
// Settings → Performance → Shader pack:
//  - import a .pack, or a zip with one (merged into the one here, each shader once) and, in a zip this exported, the
//    translated shaders (spirv.bin) and the pipeline lists (pipelines_estado.bin, pipelines_recientes.bin), which
//    replace these. A spirv.bin from another build of the runtime is emptied by it at the next start (the pack then
//    builds it again in the background); the pipeline lists work with any.
//  - export all of that as one zip, to keep or give to another phone.
final class ShaderPack {
    private ShaderPack() {}

    static final String NAME = "mhs3_shaders.pack", DONE = "spirv_warm.done";
    // A pack with every shader of the game (none can be made from P3R's files yet); the warm-up reads it after NAME
    static final String GAME = "mhs3_shaders_game.pack";
    // What an export carries besides the pack. Not pipelines.bin: that is the driver's own cache, of no use to another.
    static final String[] CACHES = {"spirv.bin", "pipelines_estado.bin", "pipelines_recientes.bin"};
    private static final int CONTROL = 0x880;

    static final class Info {
        int shaders, computes;
        long bytes;
    }

    // What a pack holds; null if it isn't a whole pack this runtime reads
    static Info read(File pack) {
        try (RandomAccessFile f = new RandomAccessFile(pack, "r")) {
            long length = f.length();
            byte[] head = new byte[16];
            if (length < 12) return null;
            f.readFully(head, 0, 12);
            ByteBuffer b = ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN);
            if (!new String(head, 0, 4, StandardCharsets.US_ASCII).equals("RSPK") || b.getInt(4) != 1) return null;
            long count = b.getInt(8) & 0xFFFFFFFFL;
            Info info = new Info();
            long at = 12;
            for (long k = 0; k < count; k++) {
                if (at + 16 > length) return null;
                f.seek(at);
                f.readFully(head);
                int stage = b.getInt(8);
                long size = b.getInt(12) & 0xFFFFFFFFL;
                at += 16 + CONTROL + size;
                if (stage < 0 || stage > 5 || at > length) return null;
                info.shaders++;
                if (stage == 5) info.computes++;
            }
            info.bytes = length;
            // (the runtime may be appending one right now: what's past the count is that one)
            return info;
        } catch (IOException e) {
            return null;
        }
    }

    static Info installed(File data) {
        File pack = new File(data, NAME);
        return pack.isFile() ? read(pack) : null;
    }

    // How many of the pack's shaders earlier sessions already built
    static long done(File data) {
        return new File(data, DONE).length() / 8;
    }

    static String describe(Info i) {
        return String.format(Locale.ROOT, "%d shaders (%.1f MB)", i.shaders, i.bytes / 1048576.0);
    }

    // The prints in a pack
    private static Set<Long> prints(File pack) throws IOException {
        Set<Long> out = new HashSet<>();
        try (RandomAccessFile f = new RandomAccessFile(pack, "r")) {
            byte[] head = new byte[16];
            ByteBuffer b = ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN);
            f.readFully(head, 0, 12);
            long count = b.getInt(8) & 0xFFFFFFFFL, at = 12;
            for (long k = 0; k < count; k++) {
                f.seek(at);
                f.readFully(head);
                out.add(b.getLong(0));
                at += 16 + CONTROL + (b.getInt(12) & 0xFFFFFFFFL);
            }
        }
        return out;
    }

    // `from`'s shaders that `into` lacks, added to it (the count in its header goes up); how many
    private static int merge(File from, File into) throws IOException {
        if (!into.isFile()) {
            Files.copy(from.toPath(), into.toPath(), StandardCopyOption.REPLACE_EXISTING);
            Info i = read(into);
            return i != null ? i.shaders : 0;
        }
        Set<Long> have = prints(into);
        int added = 0;
        try (RandomAccessFile in = new RandomAccessFile(from, "r"); RandomAccessFile out = new RandomAccessFile(into, "rw")) {
            byte[] head = new byte[16];
            ByteBuffer b = ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN);
            in.readFully(head, 0, 12);
            long count = b.getInt(8) & 0xFFFFFFFFL, at = 12;
            byte[] countBytes = new byte[4];
            out.seek(8);
            out.readFully(countBytes);
            long total = ByteBuffer.wrap(countBytes).order(ByteOrder.LITTLE_ENDIAN).getInt(0) & 0xFFFFFFFFL;
            long end = 12;  // the end of `into`'s own shaders
            for (long k = 0; k < total; k++) {
                out.seek(end + 12);
                out.readFully(countBytes);
                end += 16 + CONTROL + (ByteBuffer.wrap(countBytes).order(ByteOrder.LITTLE_ENDIAN).getInt(0) & 0xFFFFFFFFL);
            }
            out.setLength(end);
            for (long k = 0; k < count; k++) {
                in.seek(at);
                in.readFully(head);
                long size = b.getInt(12) & 0xFFFFFFFFL;
                int length = (int) (16 + CONTROL + size);
                if (have.add(b.getLong(0))) {
                    byte[] entry = new byte[length];
                    in.seek(at);
                    in.readFully(entry);
                    out.seek(end);
                    out.write(entry);
                    end += length;
                    added++;
                    total++;
                }
                at += length;
            }
            ByteBuffer c = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN).putInt(0, (int) total);
            out.seek(8);
            out.write(c.array());
        }
        return added;
    }

    // The picked file: a .pack, or a zip with one and maybe the caches
    static String install(ContentResolver cr, Uri uri, File data) throws IOException {
        File temp = new File(data, NAME + ".import");
        int caches = 0;
        boolean havePack = false;
        try (InputStream raw = cr.openInputStream(uri)) {
            if (raw == null) throw new IOException("can't open the file");
            InputStream in = new BufferedInputStream(raw);
            in.mark(4);
            byte[] magic = new byte[4];
            int n = in.read(magic);
            in.reset();
            if (n == 4 && magic[0] == 'P' && magic[1] == 'K') {
                ZipInputStream zip = new ZipInputStream(in);
                ZipEntry e;
                while ((e = zip.getNextEntry()) != null) {
                    if (e.isDirectory()) continue;
                    String name = new File(e.getName()).getName();
                    if (name.toLowerCase(Locale.ROOT).endsWith(".pack")) {
                        Files.copy(zip, temp.toPath(), StandardCopyOption.REPLACE_EXISTING);
                        havePack = true;
                        continue;
                    }
                    for (String cache : CACHES) {
                        if (!cache.equals(name)) continue;
                        File part = new File(data, cache + ".import");
                        Files.copy(zip, part.toPath(), StandardCopyOption.REPLACE_EXISTING);
                        Files.move(part.toPath(), new File(data, cache).toPath(), StandardCopyOption.REPLACE_EXISTING);
                        caches++;
                    }
                }
            } else {
                Files.copy(in, temp.toPath(), StandardCopyOption.REPLACE_EXISTING);
                havePack = true;
            }
        }
        String out = "";
        if (havePack) {
            Info info = read(temp);
            if (info == null) {
                temp.delete();
                if (caches == 0) throw new IOException("not a shader pack");
            } else {
                int added = merge(temp, new File(data, NAME));
                temp.delete();
                if (added > 0) new File(data, DONE).delete();  // (the warm-up looks at the pack again)
                out = String.format(Locale.ROOT, "%d new shaders in the pack", added);
            }
        }
        if (caches > 0) out += (out.isEmpty() ? "" : ", ") + caches + " caches replaced";
        if (out.isEmpty()) throw new IOException("nothing for the shader pack in that zip");
        return out + ". Used from the next start.";
    }

    // The pack and the caches, as one zip
    static String export(ContentResolver cr, Uri uri, File data) throws IOException {
        int files = 0;
        long bytes = 0;
        try (OutputStream raw = cr.openOutputStream(uri)) {
            if (raw == null) throw new IOException("can't write there");
            ZipOutputStream zip = new ZipOutputStream(new BufferedOutputStream(raw));
            String[] names = new String[CACHES.length + 1];
            names[0] = NAME;
            System.arraycopy(CACHES, 0, names, 1, CACHES.length);
            byte[] buf = new byte[1 << 16];
            for (String name : names) {
                File f = new File(data, name);
                if (!f.isFile()) continue;
                zip.putNextEntry(new ZipEntry(name));
                try (InputStream in = new FileInputStream(f)) {
                    for (int n; (n = in.read(buf)) > 0; ) zip.write(buf, 0, n);
                }
                zip.closeEntry();
                files++;
                bytes += f.length();
            }
            zip.finish();
            zip.flush();
        }
        if (files == 0) throw new IOException("nothing to export yet: play a little first");
        return String.format(Locale.ROOT, "%d files exported (%.1f MB)", files, bytes / 1048576.0);
    }

    static boolean remove(File data) {
        new File(data, DONE).delete();
        boolean game = new File(data, GAME).delete();
        return new File(data, NAME).delete() || game;
    }
}
