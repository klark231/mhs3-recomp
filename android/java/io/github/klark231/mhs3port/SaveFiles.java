package io.github.klark231.mhs3port;

import android.content.ContentResolver;
import android.database.Cursor;
import android.net.Uri;
import android.provider.DocumentsContract;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

// Settings → Saves (as the MH Rise port's): the game's save folder (<data>/save, runtime/src/nnsdk/fs.cpp), exported as a
// zip, replaced by one from a zip or a folder (backed up first), and backups restored. The port keeps the Switch's files
// as they are, so a save from the Switch (JKSV, Checkpoint), Eden or Yuzu goes in as it is. Files keep their path in
// the zip or folder, but for a wrapping save/ folder (as this menu exports it). (Persona 3 Reload's save layout on the
// Switch 2 isn't measured yet: nothing is assumed about its file names.)
final class SaveFiles {
    private static final int KEEP_BACKUPS = 10;

    private SaveFiles() {}

    static final class Zip {
        final String name;
        final byte[] bytes;
        final String message;

        Zip(String name, byte[] bytes, String message) {
            this.name = name;
            this.bytes = bytes;
            this.message = message;
        }
    }

    static File saveDir(File data) {
        return new File(data, "save");
    }

    static File backupsDir(File data) {
        return new File(data, "save_backups");
    }

    // ---- reading what was picked ----------------------------------------------------------------------------------------

    // The files of a save, by their path in it (without a leading save/). Every file, as the Switch's save folder holds
    // them, but for hidden ones, notes and the runtime's own.
    static final class Incoming {
        final Map<String, byte[]> files = new LinkedHashMap<>();

        void offer(String path, byte[] bytes) {
            String name = path.substring(path.lastIndexOf('/') + 1);
            if (!wanted(name)) return;
            files.put(savePath(path), bytes);
        }
    }

    static String savePath(String path) {
        while (path.startsWith("/")) path = path.substring(1);
        return path.regionMatches(true, 0, "save/", 0, 5) ? path.substring(5) : path;
    }

    static boolean wanted(String name) {
        String low = name.toLowerCase(Locale.ROOT);
        return !name.isEmpty() && !name.startsWith(".") && !low.endsWith(".tmp") && !low.endsWith(".txt")
                && !low.endsWith(".md") && !low.endsWith(".url") && !low.equals("desktop.ini") && !low.equals("thumbs.db");
    }

    static Incoming readZip(ContentResolver cr, Uri uri) throws IOException {
        Incoming in = new Incoming();
        try (InputStream s = cr.openInputStream(uri)) {
            if (s == null) throw new IOException("can't open it");
            try (ZipInputStream z = new ZipInputStream(s)) {
                for (ZipEntry e; (e = z.getNextEntry()) != null; )
                    if (!e.isDirectory()) in.offer(e.getName().replace('\\', '/'), readAll(z));
            }
        }
        if (in.files.isEmpty()) throw new IOException("no save files in it");
        return in;
    }

    static Incoming readFolder(ContentResolver cr, Uri tree) throws IOException {
        Incoming in = new Incoming();
        walk(cr, tree, DocumentsContract.getTreeDocumentId(tree), 0, in);
        if (in.files.isEmpty()) throw new IOException("no save files in that folder");
        return in;
    }

    private static void walk(ContentResolver cr, Uri tree, String doc, int depth, Incoming in) throws IOException {
        walk(cr, tree, doc, depth, "", in);
    }

    private static void walk(ContentResolver cr, Uri tree, String doc, int depth, String rel, Incoming in) throws IOException {
        Uri kids = DocumentsContract.buildChildDocumentsUriUsingTree(tree, doc);
        List<String[]> found = new ArrayList<>();
        try (Cursor c = cr.query(kids, new String[] {DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE}, null, null, null)) {
            while (c != null && c.moveToNext()) found.add(new String[] {c.getString(0), c.getString(1), c.getString(2)});
        } catch (RuntimeException e) {
            throw new IOException("can't read that folder");
        }
        for (String[] k : found) {
            if (DocumentsContract.Document.MIME_TYPE_DIR.equals(k[2])) {
                if (depth < 4) walk(cr, tree, k[0], depth + 1, rel + k[1] + "/", in);
            } else if (k[1] != null && wanted(k[1])) {
                try (InputStream s = cr.openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, k[0]))) {
                    if (s != null) in.offer(rel + k[1], readAll(s));
                }
            }
        }
    }

    // ---- import ---------------------------------------------------------------------------------------------------------

    // The picked save in place of this one (backed up first): every file as it is
    static String install(File data, Incoming in) throws IOException {
        if (in.files.isEmpty()) throw new IOException("no save files in it");
        String before = backup(data);
        File dir = saveDir(data);
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("can't write " + dir);
        for (Map.Entry<String, byte[]> f : in.files.entrySet()) {
            File to = new File(dir, f.getKey());
            File parent = to.getParentFile();
            if (parent != null && !parent.isDirectory() && !parent.mkdirs()) throw new IOException("can't write " + parent);
            writeFile(to, f.getValue());
        }
        clearPending(data);
        StringBuilder m = new StringBuilder().append(in.files.size()).append(" save file(s) imported.");
        if (before != null) m.append(" The save before is backed up as ").append(before).append('.');
        return m.toString();
    }

    // ---- export ---------------------------------------------------------------------------------------------------------

    static Zip exportSwitch(File data) throws IOException {
        Map<String, byte[]> files = current(data);
        return new Zip("mhs3-save " + stamp() + ".zip", zip(files, "save/"),
                "Save exported (" + files.size() + " files): for the Switch (JKSV, Checkpoint), Eden or Yuzu as it is.");
    }

    private static Map<String, byte[]> current(File data) throws IOException {
        Map<String, byte[]> out = new LinkedHashMap<>();
        for (Map.Entry<String, File> f : tree(saveDir(data)).entrySet())
            out.put(f.getKey(), Files.readAllBytes(f.getValue().toPath()));
        if (out.isEmpty()) throw new IOException("no save here yet");
        return out;
    }

    // Every file under a folder by its path in it ('/'), sorted, without the runtime's .tmp files
    static Map<String, File> tree(File dir) {
        Map<String, File> out = new java.util.TreeMap<>();
        tree(dir, "", out);
        return out;
    }

    private static void tree(File dir, String rel, Map<String, File> out) {
        File[] kids = dir.listFiles();
        if (kids == null) return;
        for (File k : kids) {
            if (k.isDirectory()) tree(k, rel + k.getName() + "/", out);
            else if (k.isFile() && !k.getName().endsWith(".tmp")) out.put(rel + k.getName(), k);
        }
    }

    // ---- backups --------------------------------------------------------------------------------------------------------

    static List<File> backups(File data) {
        List<File> out = new ArrayList<>();
        File[] dirs = backupsDir(data).listFiles(File::isDirectory);
        if (dirs == null) return out;
        Arrays.sort(dirs, (a, b) -> b.getName().compareTo(a.getName()));  // (newest first: the names are dates)
        out.addAll(Arrays.asList(dirs));
        return out;
    }

    // The save as it is now into a folder of its own; null if there's none. Only the last few are kept.
    static String backup(File data) throws IOException {
        Map<String, File> files = tree(saveDir(data));
        if (files.isEmpty()) return null;
        String name = stamp();
        File dir = new File(backupsDir(data), name);
        for (int i = 2; dir.exists(); i++) dir = new File(backupsDir(data), name + " (" + i + ")");
        if (!dir.mkdirs()) throw new IOException("can't write " + dir);
        for (Map.Entry<String, File> f : files.entrySet()) {
            File to = new File(dir, f.getKey());
            Files.createDirectories(to.getParentFile().toPath());
            Files.copy(f.getValue().toPath(), to.toPath());
        }
        List<File> all = backups(data);
        for (int i = KEEP_BACKUPS; i < all.size(); i++) Drivers.deleteTree(all.get(i));
        return dir.getName();
    }

    static String restore(File data, File backup) throws IOException {
        Map<String, File> files = tree(backup);
        if (files.isEmpty()) throw new IOException("that backup is empty");
        String before = backup(data);
        File dir = saveDir(data);
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("can't write " + dir);
        for (Map.Entry<String, File> f : files.entrySet()) {
            File to = new File(dir, f.getKey());
            Files.createDirectories(to.getParentFile().toPath());
            writeFile(to, Files.readAllBytes(f.getValue().toPath()));
        }
        clearPending(data);
        return "Save from " + backup.getName() + " restored." + (before != null ? " The one before is backed up as " + before + "." : "");
    }

    // The runtime keeps the last committed files in save.bak while the game writes (fs.cpp); a mark left there would make
    // it put those back over the save just put in place
    private static void clearPending(File data) {
        new File(new File(data, "save.bak"), ".pendiente").delete();
    }

    // What the menu says about the save that's here
    static String describe(File data, boolean chinese) {
        Map<String, File> files = tree(saveDir(data));
        if (files.isEmpty()) return chinese ? "还没有存档。" : "No save here yet.";
        long newest = 0;
        for (File f : files.values()) newest = Math.max(newest, f.lastModified());
        String date = new SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.ROOT).format(new Date(newest));
        return chinese ? "共 " + files.size() + " 个存档文件，上次写入于 " + date + "。"
                : "Save: " + files.size() + " file(s), last written " + date + ".";
    }

    // What an import or restore said, for the next start (the game closes right after it, see GameActivity.saveOver)
    static File pendingMessage(File data) {
        return new File(data, "save_imported.txt");
    }

    // ---- files ----------------------------------------------------------------------------------------------------------

    static void write(ContentResolver cr, Uri uri, byte[] bytes) throws IOException {
        try (OutputStream o = cr.openOutputStream(uri, "wt")) {
            if (o == null) throw new IOException("can't write there");
            o.write(bytes);
        }
    }

    // Written aside and renamed: never half a save file
    private static void writeFile(File f, byte[] bytes) throws IOException {
        File tmp = new File(f.getPath() + ".tmp");
        try (FileOutputStream o = new FileOutputStream(tmp)) {
            o.write(bytes);
            o.getFD().sync();
        }
        if (!tmp.renameTo(f)) {
            tmp.delete();
            throw new IOException("can't write " + f.getName());
        }
    }

    private static byte[] zip(Map<String, byte[]> files, String folder) throws IOException {
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        try (ZipOutputStream z = new ZipOutputStream(b)) {
            for (Map.Entry<String, byte[]> f : files.entrySet()) {
                z.putNextEntry(new ZipEntry(folder + f.getKey()));
                z.write(f.getValue());
                z.closeEntry();
            }
        }
        return b.toByteArray();
    }

    private static String stamp() {
        return new SimpleDateFormat("yyyy-MM-dd HH-mm-ss", Locale.ROOT).format(new Date());
    }

    private static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        byte[] buf = new byte[1 << 16];
        for (int n; (n = in.read(buf)) > 0; ) b.write(buf, 0, n);
        return b.toByteArray();
    }
}
