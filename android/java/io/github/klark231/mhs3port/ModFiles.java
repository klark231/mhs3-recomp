package io.github.klark231.mhs3port;

import android.content.ContentResolver;
import android.database.Cursor;
import android.net.Uri;
import android.provider.OpenableColumns;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

// The mods folder, as Eden lays out a game's add-ons (as the MH Rise port's): <data>/mods/<name>/romfs/... (files that
// replace or add to the game's, runtime/src/nnsdk/fs.cpp) and <data>/mods/<name>/cheats/<build id>.txt (Atmosphere
// cheats, cheats.cpp). A folder whose name starts with '#' is turned off. Persona 3 Reload is an Unreal Engine 4 game:
// its files are .pak / .utoc / .ucas containers under xrd777/Content/Paks/ in the romfs, so a mod is either that tree
// (or a romfs/ folder with it) or loose containers, which go in xrd777/Content/Paks/~mods/, the folder Unreal mounts
// last (its files win over the game's).
final class ModFiles {
    private ModFiles() {}

    static final String GAME_DIR = "xrd777";
    static final String MODS_PAKS = GAME_DIR + "/Content/Paks/~mods";

    static final class Mod {
        String name;      // without the '#'
        File dir;
        boolean on;
        boolean romfs, cheats;
    }

    static final class Cheat {
        String name;
        boolean master;
        String key;  // its switch in mhs3.ini (cheat_<hash>), the same one cheats.cpp reads
    }

    static File modsDir(File data) {
        return new File(data, "mods");
    }

    static List<Mod> list(File data) {
        List<Mod> out = new ArrayList<>();
        File[] dirs = modsDir(data).listFiles(File::isDirectory);
        if (dirs == null) return out;
        Arrays.sort(dirs, (a, b) -> bare(a.getName()).compareToIgnoreCase(bare(b.getName())));
        for (File d : dirs) {
            if (d.getName().startsWith(".")) continue;
            Mod m = new Mod();
            m.dir = d;
            m.on = !d.getName().startsWith("#");
            m.name = bare(d.getName());
            m.romfs = new File(d, "romfs").isDirectory() || new File(d, "resource").isDirectory();
            m.cheats = new File(d, "cheats").isDirectory();
            out.add(m);
        }
        return out;
    }

    private static String bare(String name) {
        return name.startsWith("#") ? name.substring(1) : name;
    }

    // On or off: the folder gets or loses its '#'
    static synchronized boolean setOn(Mod m, boolean on) {
        File to = new File(m.dir.getParentFile(), (on ? "" : "#") + m.name);
        if (to.equals(m.dir)) return true;
        if (to.exists() || !m.dir.renameTo(to)) return false;
        m.dir = to;
        m.on = on;
        return true;
    }

    static synchronized boolean delete(Mod m) {
        return deleteTree(m.dir);
    }

    private static boolean deleteTree(File f) {
        File[] kids = f.listFiles();
        if (kids != null)
            for (File k : kids) deleteTree(k);
        return f.delete();
    }

    // main's build ID (the first 8 bytes of the module ID in its NSO header, +0x40), the name cheat files go by.
    // null if the game's exefs isn't where rutas.txt says.
    static String buildId(File data) {
        File main = new File(exefs(data), "main");
        try (RandomAccessFile f = new RandomAccessFile(main, "r")) {
            byte[] id = new byte[8];
            f.seek(0x40);
            f.readFully(id);
            StringBuilder b = new StringBuilder();
            for (byte x : id) b.append(String.format(Locale.ROOT, "%02X", x & 0xFF));
            return b.toString();
        } catch (IOException e) {
            return null;
        }
    }

    // The exefs folder: rutas.txt's exefs= line (the start screen writes it), else <data>/exefs
    private static File exefs(File data) {
        try {
            for (String line : Files.readAllLines(new File(data, "rutas.txt").toPath(), StandardCharsets.UTF_8)) {
                String l = line.trim();
                if (l.startsWith("exefs=")) return new File(l.substring(6).trim());
            }
        } catch (IOException ignored) {
            // (no rutas.txt: the default place)
        }
        return new File(data, "exefs");
    }

    // The cheat files of a mod for this build (the others are for another game version and don't run)
    static List<File> cheatFiles(Mod m, String buildId) {
        List<File> out = new ArrayList<>();
        File[] files = new File(m.dir, "cheats").listFiles();
        if (files == null || buildId == null) return out;
        Arrays.sort(files);
        for (File f : files) {
            String n = f.getName();
            if (n.toLowerCase(Locale.ROOT).endsWith(".txt") && n.length() >= 20 && n.substring(0, 16).equalsIgnoreCase(buildId))
                out.add(f);
        }
        return out;
    }

    // The mod's cheat files that are for another build
    static int otherBuilds(Mod m, String buildId) {
        File[] files = new File(m.dir, "cheats").listFiles((d, n) -> n.toLowerCase(Locale.ROOT).endsWith(".txt"));
        return files == null ? 0 : files.length - cheatFiles(m, buildId).size();
    }

    static List<Cheat> cheats(Mod m, File file) {
        List<Cheat> out = new ArrayList<>();
        try {
            for (String line : Files.readAllLines(file.toPath(), StandardCharsets.UTF_8)) {
                String l = line.trim();
                if (l.isEmpty() || (l.charAt(0) != '[' && l.charAt(0) != '{')) continue;
                int end = l.indexOf(l.charAt(0) == '[' ? ']' : '}');
                Cheat c = new Cheat();
                c.name = (end < 0 ? l.substring(1) : l.substring(1, end)).trim();
                c.master = l.charAt(0) == '{';
                c.key = key(m.name, c.name);
                out.add(c);
            }
        } catch (IOException ignored) {
            // (unreadable: no cheats)
        }
        return out;
    }

    // FNV-1a of "mod/name" in UTF-8, as cheats.cpp does
    static String key(String mod, String cheat) {
        int h = 0x811c9dc5;
        for (byte b : (mod + "/" + cheat).getBytes(StandardCharsets.UTF_8)) {
            h ^= b & 0xFF;
            h *= 0x01000193;
        }
        return String.format(Locale.ROOT, "cheat_%08x", h);
    }

    // ---- importing ------------------------------------------------------------------------------------------------------

    static String displayName(ContentResolver cr, Uri uri) {
        try (Cursor c = cr.query(uri, new String[] {OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst()) return c.getString(0);
        } catch (RuntimeException ignored) {
            // (no name: the caller makes one up)
        }
        return null;
    }

    private static String folderName(String file, String fallback) {
        String n = file != null ? file : fallback;
        int dot = n.lastIndexOf('.');
        if (dot > 0) n = n.substring(0, dot);
        n = n.replaceAll("[\\\\/:*?\"<>|]", "_").trim();
        while (n.startsWith("#") || n.startsWith(".")) n = n.substring(1);
        return n.isEmpty() ? fallback : n;
    }

    private static File freeDir(File data, String name) {
        File d = new File(modsDir(data), name);
        for (int i = 2; d.exists() || new File(modsDir(data), "#" + d.getName()).exists(); i++)
            d = new File(modsDir(data), name + " (" + i + ")");
        return d;
    }

    // A mod from a .zip, .rar (RAR5) or .7z, as Eden takes it: whatever is under a romfs/ folder (at any depth: the archive may
    // wrap the mod in a folder of its own, or a title ID folder), an xrd777/ tree on its own (put under romfs/), loose
    // Unreal containers (.pak, .utoc, .ucas, .sig: into ~mods/) and cheats/*.txt. Returns what was added; the folder made
    // is in lastImported.
    static volatile File lastImported;

    static synchronized String importZip(ContentResolver cr, Uri uri, File data) throws IOException {
        String filename = displayName(cr, uri);
        File mods = modsDir(data);
        Files.createDirectories(mods.toPath());
        File work = Files.createTempDirectory(mods.toPath(), ".import-").toFile();
        File rar = null, unpacked = null;
        Import in = new Import(work);
        try {
            byte[] head = new byte[8];
            int got;
            try (InputStream s = cr.openInputStream(uri)) {
                if (s == null) throw new IOException("can't open it");
                got = 0;
                for (int n; got < head.length && (n = s.read(head, got, head.length - got)) > 0; ) got += n;
            }
            boolean isRar = got >= 7 && head[0] == 'R' && head[1] == 'a' && head[2] == 'r' && head[3] == '!';
            if (isRar || (got >= 6 && SevenZip.is7z(head))) {
                // RAR and 7z: the decoders work on a file
                rar = new File(work.getParentFile(), work.getName() + ".archive");
                try (InputStream s = cr.openInputStream(uri)) {
                    if (s == null) throw new IOException("can't open it");
                    Files.copy(s, rar.toPath(), StandardCopyOption.REPLACE_EXISTING);
                }
                unpacked = new File(work.getParentFile(), work.getName() + ".files");
                try {
                    if (isRar) Rar5.extract(rar, unpacked);
                    else SevenZip.extract(rar, unpacked);
                } catch (Rar5.RarException e) {
                    throw new IOException(e.getMessage());
                } catch (OutOfMemoryError e) {
                    throw new IOException("the archive is too big to unpack here: unpack it and zip it, or copy its folder into mods/");
                }
                rar.delete();
                rar = null;
                addTree(unpacked, "", in);
            } else if (got >= 4 && head[0] == 'P' && head[1] == 'K') {
                try (InputStream s = cr.openInputStream(uri)) {
                    if (s == null) throw new IOException("can't open it");
                    try (ZipInputStream z = new ZipInputStream(s)) {
                        for (ZipEntry e; (e = z.getNextEntry()) != null; ) {
                            if (!e.isDirectory()) in.add(e.getName(), z);
                        }
                    }
                }
            } else {
                throw new IOException("only .zip, .rar (RAR5) and .7z archives");
            }
            if (in.files + in.cheats == 0)
                throw new IOException("nothing for the game in it (no romfs/, xrd777/, .pak / .utoc / .ucas or cheats/)");
            File dest = freeDir(data, folderName(filename, "Mod"));
            if (!work.renameTo(dest)) throw new IOException("can't make " + dest.getName());
            work = null;
            lastImported = dest;
            StringBuilder m = new StringBuilder(dest.getName()).append(": ");
            if (in.files > 0) m.append(in.files).append(" game file(s)");
            if (in.cheats > 0) m.append(in.files > 0 ? ", " : "").append(in.cheats).append(" cheat file(s)");
            if (in.paks > 0) m.append(" (").append(in.paks).append(" Unreal container(s) in ~mods)");
            return m.toString();
        } finally {
            if (work != null) deleteTree(work);
            if (rar != null) rar.delete();
            if (unpacked != null) deleteTree(unpacked);
        }
    }

    private static void addTree(File dir, String rel, Import in) throws IOException {
        File[] kids = dir.listFiles();
        if (kids == null) return;
        Arrays.sort(kids);
        for (File k : kids) {
            String r = rel.isEmpty() ? k.getName() : rel + "/" + k.getName();
            if (k.isDirectory()) addTree(k, r, in);
            else try (InputStream s = Files.newInputStream(k.toPath())) {
                in.add(r, s);
            }
        }
    }

    // Folders that hold the game's own files to put back, not the mod: "uninstall option/", "Backup/", "Original files/"
    private static final java.util.regex.Pattern NOT_THE_MOD =
            java.util.regex.Pattern.compile("(?i)(^|/)[^/]*(uninstall|backup|original|vanilla|default files)[^/]*/");

    // The files of one archive going into a mod folder
    private static final class Import {
        final File work;
        int files, cheats, paks;  // paks: loose containers put in ~mods/
        // where each file came from (how deep in the archive): two copies of one game file, the shallower one wins
        final java.util.Map<String, Integer> depth = new java.util.HashMap<>();

        Import(File work) { this.work = work; }

        void add(String name, InputStream s) throws IOException {
            String path = name.replace('\\', '/');
            if (path.contains("../")) throw new IOException("the archive has a path that leaves its folder");
            if (NOT_THE_MOD.matcher(path).find()) return;
            String target = place(path);
            if (target == null) return;
            int d = path.length() - path.replace("/", "").length();
            Integer had = depth.get(target.toLowerCase(Locale.ROOT));
            if (had != null && had <= d) return;
            File out = new File(work, target);
            Files.createDirectories(out.getParentFile().toPath());
            Files.copy(s, out.toPath(), StandardCopyOption.REPLACE_EXISTING);
            depth.put(target.toLowerCase(Locale.ROOT), d);
            if (had != null) return;  // the same file again, from a better place: counted already
            if (target.startsWith("cheats/")) cheats++;
            else files++;
            if (target.startsWith("romfs/" + MODS_PAKS + "/") && !path.toLowerCase(Locale.ROOT).contains(MODS_PAKS.toLowerCase(Locale.ROOT)))
                paks++;
        }
    }

    // Where an archive's file goes in the mod's folder; null if it isn't something the Switch game uses
    private static String place(String path) {
        String lower = path.toLowerCase(Locale.ROOT);
        int r = lower.indexOf("romfs/");
        if (r >= 0 && (r == 0 || lower.charAt(r - 1) == '/')) return "romfs/" + path.substring(r + 6);
        // The game's own tree, on its own: xrd777/...
        int g = lower.indexOf(GAME_DIR + "/");
        if (g >= 0 && (g == 0 || lower.charAt(g - 1) == '/')) return "romfs/" + path.substring(g);
        // A loose Unreal container (and its signature), wherever it is in the archive: into ~mods/
        if (lower.endsWith(".pak") || lower.endsWith(".utoc") || lower.endsWith(".ucas") || lower.endsWith(".sig"))
            return "romfs/" + MODS_PAKS + "/" + path.substring(path.lastIndexOf('/') + 1);
        int c = lower.indexOf("cheats/");
        if (c >= 0 && (c == 0 || lower.charAt(c - 1) == '/') && lower.endsWith(".txt")) return "cheats/" + path.substring(c + 7);
        return null;
    }

    // One cheat file (.txt), into a mod of its own name: mods/<name>/cheats/<build id>.txt. A file named after another
    // build ID is for another version of the game, and isn't taken.
    static String importCheats(ContentResolver cr, Uri uri, File data) throws IOException {
        String id = buildId(data);
        if (id == null) throw new IOException("can't read the game's build ID");
        String filename = displayName(cr, uri);
        String base = filename != null ? filename.replaceAll("(?i)\\.txt$", "") : "Cheats";
        if (base.matches("(?i)[0-9a-f]{16}") && !base.equalsIgnoreCase(id))
            throw new IOException("it's for build " + base.toUpperCase(Locale.ROOT) + ", and this game is " + id);
        byte[] bytes;
        try (InputStream s = cr.openInputStream(uri)) {
            if (s == null) throw new IOException("can't open it");
            java.io.ByteArrayOutputStream b = new java.io.ByteArrayOutputStream();
            byte[] buf = new byte[1 << 14];
            for (int n; (n = s.read(buf)) > 0; ) b.write(buf, 0, n);
            bytes = b.toByteArray();
        }
        String text = new String(bytes, StandardCharsets.UTF_8);
        if (!text.contains("[")) throw new IOException("no cheats in it ([name] lines)");
        File dest = freeDir(data, base.matches("(?i)[0-9a-f]{16}") ? "Cheats" : folderName(base, "Cheats"));
        File dir = new File(dest, "cheats");
        Files.createDirectories(dir.toPath());
        Files.write(new File(dir, id + ".txt").toPath(), bytes);
        return dest.getName();
    }

    // A cheat file written in the menu's editor: mods/<mod>/cheats/<build id>.txt, created with its folder if needed
    static File cheatFile(File data, String mod) {
        String id = buildId(data);
        return id == null ? null : new File(new File(new File(modsDir(data), mod), "cheats"), id + ".txt");
    }
}
