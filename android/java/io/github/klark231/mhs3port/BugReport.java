package io.github.klark231.mhs3port;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.util.Locale;
import java.util.function.Consumer;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

// Frame captures and the report zip, shared by Debug → Bug report and the floating capture button.
final class BugReport {
    static final String DUMPS = "/storage/emulated/0/NieR-volcados";  // where the runtime saves captured frames
    static final String ZIP = "/storage/emulated/0/Download/mhs3-report.zip";

    private BugReport() {}

    // Asks the runtime for the next frame (it deletes <data>/trazar once it's done). The pictures of the last
    // KEEP_CAPTURES captures stay, so a report can carry several (each one's files start with f<frame>_; the log has
    // the trace of every one); older ones, and the other files of earlier captures, are cleared first.
    static final int KEEP_CAPTURES = 3;

    static void capture(File folder) {
        trimCaptures(new File(DUMPS), KEEP_CAPTURES - 1);
        trigger(folder, "trazar", "completa");
    }

    private static long frameOf(String name) {
        java.util.regex.Matcher m = java.util.regex.Pattern.compile("^f(\\d+)_").matcher(name);
        return m.find() ? Long.parseLong(m.group(1)) : -1;
    }

    // (by when each capture was written, not its frame number: the numbers start again with each run of the game)
    private static void trimCaptures(File dir, int keep) {
        File[] files = dir.listFiles();
        if (files == null) return;
        java.util.Map<Long, Long> newest = new java.util.HashMap<>();  // frame -> its newest file's time
        for (File f : files)
            if (f.isFile() && frameOf(f.getName()) >= 0) newest.merge(frameOf(f.getName()), f.lastModified(), Math::max);
        java.util.List<Long> frames = new java.util.ArrayList<>(newest.keySet());
        frames.sort((a, b) -> Long.compare(newest.get(b), newest.get(a)));
        java.util.Set<Long> kept = new java.util.HashSet<>(frames.subList(0, Math.min(keep, frames.size())));
        for (File f : files) {
            if (f.isFile() && kept.contains(frameOf(f.getName()))) continue;
            if (f.isDirectory()) clearDir(f);
            f.delete();
        }
    }

    // One-shot requests the runtime picks up and deletes (a capture, a GPU profile): plain files, not settings.
    static boolean trigger(File folder, String name, String content) {
        if (folder == null) return false;
        try {
            Files.write(new File(folder, name).toPath(), content.getBytes());
            return true;
        } catch (IOException ignored) {
            return false;
        }
    }

    // Zips log.txt, the settings and the captured frame on a thread of its own; done gets the line to show the user,
    // on that thread.
    static void save(File folder, Consumer<String> done) {
        save(folder, false, done);
    }

    static void save(File folder, boolean chinese, Consumer<String> done) {
        new Thread(() -> {
            File out = new File(ZIP);
            String result;
            try (ZipOutputStream zip = new ZipOutputStream(new FileOutputStream(out))) {
                for (String name : new String[] {"log.txt", "log_1.txt", Ini.NAME, "game_settings.txt", "rutas.txt", "integer_textures.txt"})
                    if (folder != null) add(zip, new File(folder, name), name);
                // The Switch 2 shaders the game bound (the runtime's dump_nvn2): what the shader translator is worked on with
                File[] shaders = folder != null ? new File(folder, "switch2_shaders").listFiles() : null;
                if (shaders != null)
                    for (File f : shaders)
                        if (f.isFile()) add(zip, f, "switch2_shaders/" + f.getName());
                File[] dumps = new File(DUMPS).listFiles();
                if (dumps != null)
                    for (File f : dumps)
                        if (f.isFile()) add(zip, f, "frame/" + f.getName());
                result = String.format(Locale.ROOT, chinese ? "报告已保存到 Download/mhs3-report.zip（%.1f MB）。" : "Report saved: Download/mhs3-report.zip (%.1f MB).",
                        out.length() / 1048576.0);
            } catch (IOException e) {
                result = (chinese ? "无法保存报告：" : "Couldn't save the report: ") + e.getMessage();
            }
            done.accept(result);
        }, "Report").start();
    }

    private static void add(ZipOutputStream zip, File f, String name) throws IOException {
        if (!f.isFile()) return;
        zip.putNextEntry(new ZipEntry(name));
        Files.copy(f.toPath(), zip);
        zip.closeEntry();
    }

    private static void clearDir(File dir) {
        File[] files = dir.listFiles();
        if (files == null) return;
        for (File f : files) {
            if (f.isDirectory()) clearDir(f);
            f.delete();
        }
    }
}
