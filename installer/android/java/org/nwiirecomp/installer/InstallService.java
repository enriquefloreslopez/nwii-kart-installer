package org.nwiirecomp.installer;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.res.AssetManager;
import android.net.Uri;
import android.os.BatteryManager;
import android.os.Build;
import android.os.IBinder;
import android.os.ParcelFileDescriptor;
import android.os.PowerManager;
import android.os.StatFs;
import android.provider.DocumentsContract;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.LinkedHashMap;
import java.util.Map;

/** Runs the whole install in its own process (":install") as a foreground
 *  service with a partial wake lock. Every step leaves a done-<step> marker in
 *  files/install, and the compile step resumes per object, so a restart (by
 *  the system: START_STICKY, or by the user) continues where it stopped. */
public class InstallService extends Service {
    private static final String TAG = "nwii-installer";
    private static final String CHANNEL = "install";
    private static final int NOTIFY_ID = 1;

    private Thread worker, monitor;
    private PowerManager.WakeLock wakeLock;
    private volatile boolean running, paused;
    private volatile int stepIndex;
    private volatile long stepStart, installStart;
    private volatile String state = "running", error = "";

    @Override
    public IBinder onBind(Intent intent) {
        // The activity binds with BIND_IMPORTANT while visible: Huawei keeps a
        // foreground-service process in the background cpuset (little cores
        // only), and clang inherits it; the binding lifts it to the client's.
        return new android.os.Binder();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        startForeground(NOTIFY_ID, notification(getString(R.string.notif_running), 0, 0));
        if (intent != null && "cancel".equals(intent.getAction())) {
            paused = true;
            Native.cancel();
            if (worker == null || !worker.isAlive()) { stopForeground(true); stopSelf(); }
            return START_NOT_STICKY;
        }
        if (worker == null || !worker.isAlive()) {
            if (!Install.source(this).exists()) { stopSelf(); return START_NOT_STICKY; }
            running = true;
            PowerManager pm = (PowerManager) getSystemService(POWER_SERVICE);
            wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "nwii:install");
            wakeLock.acquire();
            paused = false;
            worker = new Thread(this::runInstall, "nwii-install");
            monitor = new Thread(this::monitorLoop, "nwii-monitor");
            worker.start();
            monitor.start();
        }
        return START_STICKY;
    }

    @Override
    public void onDestroy() {
        running = false;
        Native.cancel();
        if (wakeLock != null && wakeLock.isHeld()) wakeLock.release();
        super.onDestroy();
    }

    // ------------------------------------------------------------ steps
    private void runInstall() {
        Native.resetCancel();
        installStart = System.currentTimeMillis();
        Install.appendReport(this, "== start " + new java.util.Date() + " free " + Install.gb(freeBytes()));
        try {
            Map<String, String> src = Install.readKv(Install.source(this));
            for (stepIndex = 0; stepIndex < Install.STEPS.length; stepIndex++) {
                String step = Install.STEPS[stepIndex];
                File done = new File(Install.work(this), "done-" + step);
                // prepare always runs: the toolchain links into the APK's lib dir,
                // which moves with every APK update.
                if (done.exists() && !"prepare".equals(step)) continue;
                if (paused) throw new IOException("paused");
                stepStart = System.currentTimeMillis();
                String err = runStep(step, src);
                long secs = (System.currentTimeMillis() - stepStart) / 1000;
                Install.appendReport(this, step + " " + secs + " s" + (err == null ? "" : " ERROR " + err)
                        + " | free " + Install.gb(freeBytes()));
                if (err != null) throw new IOException(err);
                if (!"cleanup".equals(step) && !"prepare".equals(step)) Install.writeText(done, "");
            }
            state = "done";
            Install.appendReport(this, "== done in " + (System.currentTimeMillis() - installStart) / 1000 + " s");
            writeStatus();
            getSystemService(NotificationManager.class).notify(NOTIFY_ID + 1,
                    notification(getString(R.string.notif_done), 0, 0));
        } catch (Throwable t) {
            Log.e(TAG, "install failed", t);
            state = paused ? "paused" : "error";
            error = t.getMessage() == null ? t.toString() : t.getMessage();
            writeStatus();
            if (!paused)
                getSystemService(NotificationManager.class).notify(NOTIFY_ID + 1,
                        notification(getString(R.string.notif_error), 0, 0));
        } finally {
            running = false;
            if (wakeLock != null && wakeLock.isHeld()) wakeLock.release();
            stopForeground(true);
            stopSelf();
        }
    }

    private String runStep(String step, Map<String, String> src) throws IOException {
        File files = Install.files(this), work = Install.work(this), assets = Install.assets(this);
        File recipe = new File(assets, "recipe/device.toml");
        File export = new File(work, "export");
        String libDir = getApplicationInfo().nativeLibraryDir;
        switch (step) {
            case "prepare": {
                copyAssets();
                // The toolchain's soname links point into the APK's lib dir, which
                // changes with every APK update: always (re)run, it is quick.
                return Native.tcInstall(getApplicationInfo().sourceDir, libDir, Install.toolchain(this).getPath());
            }
            case "extract": {
                ParcelFileDescriptor img = null, keys = null;
                try {
                    String image = src.get("image"), k = src.containsKey("keys") ? src.get("keys") : "";
                    if (image != null && image.startsWith("content:")) {
                        img = getContentResolver().openFileDescriptor(Uri.parse(image), "r");
                        image = "/proc/self/fd/" + img.getFd();
                    }
                    if (k.startsWith("content:")) {
                        keys = getContentResolver().openFileDescriptor(Uri.parse(k), "r");
                        k = "/proc/self/fd/" + keys.getFd();
                    }
                    return Native.extract(image, k, Install.game(this).getPath());
                } finally {
                    if (img != null) img.close();
                    if (keys != null) keys.close();
                }
            }
            case "translate": {
                // Recompile + postprocess as one unit: postprocess rewrites the
                // export in place, so an interrupted pass starts over.
                Install.deleteTree(export);
                String e = Native.recompile(recipe.getPath(), Install.game(this).getPath(), export.getPath());
                if (e != null) return e;
                return Native.postprocess(export.getPath(), recipe.getPath(), 4);
            }
            case "texpack": {
                String e = Native.texpack(Install.game(this).getPath(), new File(files, "textures").getPath(),
                        new File(assets, "recipe/rmce01-texpack.toml").getPath(), 4);
                if (e != null) return e;
                return Native.overrides(Install.game(this).getPath(), new File(files, "overrides").getPath());
            }
            case "compile": {
                File out = new File(work, "libgame.so");
                for (int attempt = 0; ; attempt++) {
                    String[] err = new String[1];
                    int rc = Native.build(Install.toolchain(this).getPath(), libDir, export.getPath(),
                            new File(work, "obj").getPath(), out.getPath(), "-O2",
                            new File(assets, "recipe/mkwii-n29.profdata").getPath(),
                            new File(assets, "recipe/symbol-order.txt").getPath(), 400, 85, err);
                    if (rc == 0) return null;
                    // Low memory / too hot: the driver stopped cleanly; wait and resume.
                    if ((rc == 5 || rc == 6) && attempt < 20 && running) {
                        Install.appendReport(this, "compile paused (" + rc + "): " + err[0]);
                        sleep(120_000);
                        continue;
                    }
                    return "compile (" + rc + "): " + err[0];
                }
            }
            case "verify": {
                File out = new File(work, "libgame.so");
                if (!out.exists()) {
                    // Verified earlier and already moved into place.
                    return Install.libgame(this).exists() ? null : "libgame.so missing";
                }
                String e = Native.verify(out.getPath());
                if (e != null) return e;
                if (!out.renameTo(Install.libgame(this))) return "cannot move libgame.so";
                return null;
            }
            case "cleanup":
                return cleanup(src);
        }
        return "unknown step " + step;
    }

    private String cleanup(Map<String, String> src) throws IOException {
        long before = freeBytes();
        // The user's disc image goes once everything is verified (keys.bin stays: it is theirs).
        String image = src.get("image");
        if (image != null) {
            if (image.startsWith("content:")) {
                try {
                    DocumentsContract.deleteDocument(getContentResolver(), Uri.parse(image));
                } catch (Exception e) {
                    Install.appendReport(this, "cannot delete image: " + e);
                }
            } else if (!new File(image).delete() && new File(image).exists()) {
                Install.appendReport(this, "cannot delete image " + image);
            }
        }
        Install.writeText(Install.installedMarker(this), "ok\n");
        Install.deleteTree(Install.toolchain(this));
        Install.deleteTree(new File(Install.files(this), "game.partial"));
        // Last: the status/source files live in work/.
        Install.deleteTree(Install.work(this));
        Install.appendReport(this, "cleanup freed " + Install.gb(freeBytes() - before));
        return null;
    }

    /** assets/nwii-inst -> files/install/assets (skipped when VERSION matches),
     *  then device.toml: the recipe with this device's paths. */
    private void copyAssets() throws IOException {
        File dst = Install.assets(this);
        AssetManager am = getAssets();
        String version;
        try (InputStream in = am.open("nwii-inst/VERSION")) {
            byte[] b = new byte[64];
            int n = in.read(b);
            version = new String(b, 0, Math.max(n, 0)).trim();
        }
        File vf = new File(dst, "VERSION");
        if (!version.equals(String.valueOf(Install.readText(vf)).trim())) {
            Install.deleteTree(dst);
            copyAssetTree(am, "nwii-inst", dst);
        }
        File recipe = new File(dst, "recipe/rmce01.toml");
        String toml = Install.readText(recipe);
        if (toml == null) throw new IOException("recipe missing");
        StringBuilder b = new StringBuilder();
        for (String line : toml.split("\n")) {
            if (line.startsWith("runtime_source_dir")) line = "runtime_source_dir = \"" + new File(dst, "runtime").getPath() + "\"";
            else if (line.startsWith("sdk_sigdb")) line = "sdk_sigdb = \"\"";
            b.append(line).append('\n');
        }
        Install.writeText(new File(dst, "recipe/device.toml"), b.toString());
    }

    private void copyAssetTree(AssetManager am, String path, File dst) throws IOException {
        String[] list = am.list(path);
        if (list == null || list.length == 0) {
            dst.getParentFile().mkdirs();
            try (InputStream in = am.open(path); OutputStream out = new FileOutputStream(dst)) {
                byte[] buf = new byte[1 << 16];
                for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
            }
            return;
        }
        dst.mkdirs();
        for (String name : list) copyAssetTree(am, path + "/" + name, new File(dst, name));
    }

    // ------------------------------------------------------------ status
    private void monitorLoop() {
        int tick = 0;
        while (running) {
            if (tick % 5 == 0) Native.setTemperature(temperature());
            writeStatus();
            if (tick % 5 == 0) updateNotification();
            tick++;
            sleep(1000);
        }
    }

    /** Apps cannot read /sys/class/thermal on this Huawei: battery temperature,
     *  forced over the driver's 85 C limit when the battery is hot or the
     *  system reports severe throttling. */
    private int temperature() {
        Intent b = registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
        int t = b == null ? -1 : b.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -10) / 10;
        PowerManager pm = (PowerManager) getSystemService(POWER_SERVICE);
        int status = Build.VERSION.SDK_INT >= 29 ? pm.getCurrentThermalStatus() : 0;
        if (status >= PowerManager.THERMAL_STATUS_SEVERE || t >= 50) return 90;
        return t;
    }

    private String[] progressFields() {
        String p = Native.progress();
        String[] f = (p == null ? "" : p).split("\t", -1);
        return f.length >= 4 ? f : new String[] {"", "0", "0", ""};
    }

    private void writeStatus() {
        try {
            String[] p = progressFields();
            Map<String, String> m = new LinkedHashMap<>();
            m.put("state", state);
            m.put("step", Install.STEPS[Math.min(stepIndex, Install.STEPS.length - 1)]);
            m.put("index", String.valueOf(stepIndex));
            m.put("stage", p[0]);
            m.put("done", p[1]);
            m.put("total", p[2]);
            m.put("msg", p[3]);
            m.put("stepSeconds", String.valueOf((System.currentTimeMillis() - stepStart) / 1000));
            m.put("seconds", String.valueOf((System.currentTimeMillis() - installStart) / 1000));
            m.put("error", error);
            m.put("time", String.valueOf(System.currentTimeMillis()));
            if (Install.work(this).exists()) Install.writeKv(Install.status(this), m);
            else Install.writeKv(new File(Install.files(this), "install-status.txt"), m);
        } catch (IOException ignored) {
        }
    }

    private void updateNotification() {
        String[] p = progressFields();
        long done = parse(p[1]), total = parse(p[2]);
        int max = 1000, cur = total > 0 ? (int) (done * max / total) : 0;
        String title = getString(R.string.notif_running) + " (" + (stepIndex + 1) + "/" + Install.STEPS.length + ")";
        getSystemService(NotificationManager.class).notify(NOTIFY_ID, notification(title, cur, total > 0 ? max : 0));
    }

    private Notification notification(String title, int progress, int max) {
        NotificationManager nm = getSystemService(NotificationManager.class);
        if (nm.getNotificationChannel(CHANNEL) == null)
            nm.createNotificationChannel(new NotificationChannel(CHANNEL, getString(R.string.notif_channel),
                    NotificationManager.IMPORTANCE_LOW));
        PendingIntent open = PendingIntent.getActivity(this, 0, new Intent(this, InstallerActivity.class),
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        Notification.Builder b = new Notification.Builder(this, CHANNEL)
                .setSmallIcon(android.R.drawable.stat_sys_download)
                .setContentTitle(title)
                .setContentIntent(open)
                .setOnlyAlertOnce(true);
        if (max > 0) b.setProgress(max, progress, false);
        return b.build();
    }

    private long freeBytes() {
        StatFs s = new StatFs(getFilesDir().getPath());
        return s.getAvailableBytes();
    }

    static long parse(String s) {
        try {
            return Long.parseLong(s);
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    private static void sleep(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException ignored) {
        }
    }

    static void start(Context c) {
        c.startForegroundService(new Intent(c, InstallService.class));
    }
}
