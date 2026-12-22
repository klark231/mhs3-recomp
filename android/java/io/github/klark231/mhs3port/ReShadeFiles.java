package io.github.klark231.mhs3port;

import android.content.ContentResolver;
import android.net.Uri;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

// Settings → Graphics → ReShade: the shader packs and presets the runtime reads (runtime/src/nnsdk/nvn/reshade).
// <data>/reshade/library/<pack>/: a pack's .zip unpacked as it is (its folders kept: a preset may name an effect by its
// path in the pack, and effects find their includes and textures anywhere in the library). <data>/reshade/presets/:
// the presets (.ini). The runtime writes what it ran, or why not, to <data>/reshade/status.txt.
final class ReShadeFiles {
    private ReShadeFiles() {}

    static volatile String lastPreset;  // a preset the last pack brought along (selected by the caller), or null

    static File root(File data) {
        return new File(data, "reshade");
    }

    static File library(File data) {
        return new File(root(data), "library");
    }

    static File presets(File data) {
        return new File(root(data), "presets");
    }

    static List<String> packs(File data) {
        return names(library(data), true, null);
    }

    static List<String> presetNames(File data) {
        return names(presets(data), false, ".ini");
    }

    private static List<String> names(File dir, boolean dirs, String suffix) {
        List<String> out = new ArrayList<>();
        File[] kids = dir.listFiles();
        if (kids == null) return out;
        for (File k : kids) {
            if (k.getName().startsWith(".")) continue;
            if (dirs ? k.isDirectory() : k.isFile() && k.getName().toLowerCase(Locale.ROOT).endsWith(suffix)) out.add(k.getName());
        }
        out.sort(String.CASE_INSENSITIVE_ORDER);
        return out;
    }

    static String status(File data) {
        File f = new File(root(data), "status.txt");
        try {
            return f.isFile() ? new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8).trim() : null;
        } catch (IOException e) {
            return null;
        }
    }

    static boolean deletePack(File data, String name) {
        File d = new File(library(data), name);
        return d.isDirectory() && deleteTree(d);
    }

    static boolean deletePreset(File data, String name) {
        return new File(presets(data), name).delete();
    }

    // A shader pack's .zip into the library, in a folder named after the zip. A single preset at the zip's root is
    // copied to the presets too (lastPreset). Returns what was added.
    static synchronized String importPack(ContentResolver cr, Uri uri, File data) throws IOException {
        lastPreset = null;
        String filename = ModFiles.displayName(cr, uri);
        if (filename != null && !filename.toLowerCase(Locale.ROOT).endsWith(".zip"))
            throw new IOException("only .zip archives (unpack a 7z or RAR and zip it)");
        File lib = library(data);
        Files.createDirectories(lib.toPath());
        File work = Files.createTempDirectory(lib.toPath(), ".import-").toFile();
        int effects = 0, files = 0;
        List<String> rootPresets = new ArrayList<>();
        try {
            try (InputStream s = cr.openInputStream(uri)) {
                if (s == null) throw new IOException("can't open it");
                try (ZipInputStream z = new ZipInputStream(s)) {
                    for (ZipEntry e; (e = z.getNextEntry()) != null; ) {
                        if (e.isDirectory()) continue;
                        String path = e.getName().replace('\\', '/');
                        while (path.startsWith("/")) path = path.substring(1);
                        if (path.contains("../") || path.isEmpty()) throw new IOException("the archive has a path that leaves its folder");
                        File out = new File(work, path);
                        Files.createDirectories(out.getParentFile().toPath());
                        Files.copy(z, out.toPath(), StandardCopyOption.REPLACE_EXISTING);
                        String low = path.toLowerCase(Locale.ROOT);
                        files++;
                        if (low.endsWith(".fx")) effects++;
                        if (low.endsWith(".ini") && !path.contains("/")) rootPresets.add(path);
                    }
                }
            }
            if (effects == 0 && rootPresets.isEmpty()) throw new IOException("no ReShade effect (.fx) or preset (.ini) in it");
            String name = folderName(filename, "Pack");
            File dest = new File(lib, name);
            for (int i = 2; dest.exists(); i++) dest = new File(lib, name + " (" + i + ")");
            if (!work.renameTo(dest)) throw new IOException("can't make " + dest.getName());
            work = null;
            StringBuilder m = new StringBuilder(dest.getName()).append(": ").append(effects).append(" effect(s), ")
                    .append(files).append(" file(s)");
            if (rootPresets.size() == 1) {
                File preset = new File(dest, rootPresets.get(0));
                File to = new File(presets(data), preset.getName());
                Files.createDirectories(to.getParentFile().toPath());
                Files.copy(preset.toPath(), to.toPath(), StandardCopyOption.REPLACE_EXISTING);
                lastPreset = to.getName();
                m.append(", and its preset ").append(to.getName());
            }
            return m.toString();
        } finally {
            if (work != null) deleteTree(work);
        }
    }

    // A preset (.ini) into the presets. Returns its name.
    static synchronized String importPreset(ContentResolver cr, Uri uri, File data) throws IOException {
        String filename = ModFiles.displayName(cr, uri);
        String name = folderName(filename, "Preset") + ".ini";
        File dir = presets(data);
        Files.createDirectories(dir.toPath());
        File to = new File(dir, name);
        try (InputStream s = cr.openInputStream(uri)) {
            if (s == null) throw new IOException("can't open it");
            byte[] bytes = readAll(s, 1 << 20);
            String text = new String(bytes, StandardCharsets.UTF_8);
            if (!text.contains("Techniques")) throw new IOException("not a ReShade preset (no Techniques= line)");
            Files.write(to.toPath(), bytes);
        }
        return name;
    }

    private static byte[] readAll(InputStream in, int limit) throws IOException {
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
        byte[] buf = new byte[16384];
        for (int n; (n = in.read(buf)) > 0; ) {
            out.write(buf, 0, n);
            if (out.size() > limit) throw new IOException("too big for a preset");
        }
        return out.toByteArray();
    }

    private static String folderName(String file, String fallback) {
        String n = file != null ? file : fallback;
        int dot = n.lastIndexOf('.');
        if (dot > 0) n = n.substring(0, dot);
        n = n.replaceAll("[\\\\/:*?\"<>|]", "_").trim();
        while (n.startsWith(".")) n = n.substring(1);
        return n.isEmpty() ? fallback : n;
    }

    private static boolean deleteTree(File f) {
        File[] kids = f.listFiles();
        if (kids != null)
            for (File k : kids) deleteTree(k);
        return f.delete();
    }
}
