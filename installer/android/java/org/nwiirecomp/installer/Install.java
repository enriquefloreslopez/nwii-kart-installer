package org.nwiirecomp.installer;

import android.content.Context;
import android.os.Environment;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.Map;

/** Paths and small state files shared by the activity and the service (which
 *  runs in its own process: they talk through files only). */
final class Install {
    private Install() {}

    /** Public folder the user copies the image into (Download/<this>). */
    static final String FOLDER = "nWiiKart";
    static final String GAME_ID = "RMCE01";
    /** Free space the install needs on /data besides the image (game 2.7 GB,
     *  export 0.3, objects 0.15, toolchain 0.06, textures 0.2, libgame 0.08 + margin). */
    static final long NEED_BYTES = 3800L << 20;

    static final String[] STEPS = {"prepare", "extract", "translate", "texpack", "compile", "verify", "cleanup"};

    static File files(Context c) { return c.getFilesDir(); }
    static File game(Context c) { return new File(files(c), "game"); }
    static File libgame(Context c) { return new File(files(c), "libgame.so"); }
    static File installedMarker(Context c) { return new File(files(c), "installed.ok"); }
    static File work(Context c) { return new File(files(c), "install"); }
    static File toolchain(Context c) { return new File(files(c), "toolchain"); }
    static File assets(Context c) { return new File(work(c), "assets"); }
    static File source(Context c) { return new File(work(c), "source.txt"); }
    static File status(Context c) { return new File(work(c), "status.txt"); }
    static File report(Context c) { return new File(files(c), "install-log.txt"); }

    static File publicFolder() {
        return new File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), FOLDER);
    }

    static boolean installed(Context c) {
        return installedMarker(c).exists() && libgame(c).exists() && new File(game(c), "sys/main.dol").exists();
    }

    // ------------------------------------------------------------ key=value files
    static Map<String, String> readKv(File f) {
        Map<String, String> m = new HashMap<>();
        String s = readText(f);
        if (s == null) return m;
        for (String line : s.split("\n")) {
            int eq = line.indexOf('=');
            if (eq > 0) m.put(line.substring(0, eq), line.substring(eq + 1));
        }
        return m;
    }

    static void writeKv(File f, Map<String, String> m) throws IOException {
        StringBuilder b = new StringBuilder();
        for (Map.Entry<String, String> e : m.entrySet())
            b.append(e.getKey()).append('=').append(e.getValue().replace('\n', ' ')).append('\n');
        writeText(f, b.toString());
    }

    static String readText(File f) {
        try (InputStream in = new FileInputStream(f)) {
            byte[] buf = new byte[(int) Math.min(f.length(), 1 << 20)];
            int n = 0, r;
            while (n < buf.length && (r = in.read(buf, n, buf.length - n)) > 0) n += r;
            return new String(buf, 0, n, StandardCharsets.UTF_8);
        } catch (IOException e) {
            return null;
        }
    }

    /** Atomic: written to a temporary file, then renamed. */
    static void writeText(File f, String s) throws IOException {
        File parent = f.getParentFile();
        if (parent != null) parent.mkdirs();
        File tmp = new File(f.getPath() + ".tmp");
        try (FileOutputStream o = new FileOutputStream(tmp)) {
            o.write(s.getBytes(StandardCharsets.UTF_8));
            o.getFD().sync();
        }
        if (!tmp.renameTo(f)) throw new IOException("rename " + f);
    }

    static void appendReport(Context c, String line) {
        try (FileOutputStream o = new FileOutputStream(report(c), true)) {
            o.write((line + "\n").getBytes(StandardCharsets.UTF_8));
        } catch (IOException ignored) {
        }
    }

    static boolean deleteTree(File f) {
        if (f == null || !f.exists()) return true;
        // Do not follow symlinks (the toolchain links into the APK's lib dir).
        if (f.isDirectory() && !java.nio.file.Files.isSymbolicLink(f.toPath())) {
            File[] list = f.listFiles();
            if (list != null) for (File x : list) deleteTree(x);
        }
        return f.delete();
    }

    static long treeSize(File f) {
        if (f == null || !f.exists()) return 0;
        if (!f.isDirectory()) return f.length();
        long n = 0;
        File[] list = f.listFiles();
        if (list != null) for (File x : list) n += treeSize(x);
        return n;
    }

    static String gb(long bytes) {
        return String.format(java.util.Locale.US, "%.1f GB", bytes / 1073741824.0);
    }

    static String hms(long seconds) {
        long h = seconds / 3600, m = seconds / 60 % 60, s = seconds % 60;
        return h > 0 ? String.format(java.util.Locale.US, "%d h %02d min", h, m)
                     : String.format(java.util.Locale.US, "%d min %02d s", m, s);
    }
}
