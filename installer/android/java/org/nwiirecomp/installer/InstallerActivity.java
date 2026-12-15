package org.nwiirecomp.installer;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.StatFs;
import android.provider.DocumentsContract;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** Launcher. Installed: goes straight into the game. Otherwise the guided
 *  installer: where to copy the image, Buscar (scan + validate), Instalar
 *  (InstallService), progress, errors and resume. */
public class InstallerActivity extends Activity {
    private static final int REQ_PERM = 1, REQ_TREE = 2;
    private static final int BG = 0xFF101418, CARD = 0xFF1B222A, ACCENT = 0xFFE53935, OK = 0xFF43A047,
            BAD = 0xFFEF5350, TEXT = 0xFFECEFF1, DIM = 0xFF90A4AE;

    /** A file found by Buscar. */
    private static final class Found {
        String name, path;  // path: file path or content:// URI
        long size;
        boolean keys, valid;
        String status = "";
    }

    private final Handler ui = new Handler(Looper.getMainLooper());
    private LinearLayout setupView, progressView, list, installBar;
    private TextView folderText, summaryText, spaceText, stepText, detailText, timeText, errorText;
    private ProgressBar bar;
    private Button installBtn, retryBtn, cancelBtn, changeBtn;
    private Uri tree;  // folder picked with "Abrir carpeta" (SAF), or null
    private final List<Found> found = new ArrayList<>();
    private Found selected, keysFile;
    private boolean polling;

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        if (Install.installed(this)) {
            launchGame();
            return;
        }
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        buildUi();
        String t = getPreferences(MODE_PRIVATE).getString("tree", null);
        if (t != null) tree = Uri.parse(t);
        if (checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE) != PackageManager.PERMISSION_GRANTED)
            requestPermissions(new String[] {Manifest.permission.READ_EXTERNAL_STORAGE,
                    Manifest.permission.WRITE_EXTERNAL_STORAGE}, REQ_PERM);
        else
            Install.publicFolder().mkdirs();
        refreshMode();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (setupView == null) return;
        if (Install.installed(this)) { launchGame(); return; }
        refreshMode();
    }

    private final android.content.ServiceConnection boost = new android.content.ServiceConnection() {
        @Override public void onServiceConnected(android.content.ComponentName n, android.os.IBinder b) {}
        @Override public void onServiceDisconnected(android.content.ComponentName n) {}
    };
    private boolean bound;

    /** While this screen is visible the service runs with its priority (big
     *  cores): see InstallService.onBind. No BIND_AUTO_CREATE: only a running
     *  install is bound. */
    @Override
    protected void onStart() {
        super.onStart();
        if (setupView != null)
            bound = bindService(new Intent(this, InstallService.class), boost, BIND_IMPORTANT | BIND_ABOVE_CLIENT);
    }

    @Override
    protected void onStop() {
        if (bound) unbindService(boost);
        bound = false;
        super.onStop();
    }

    @Override
    protected void onPause() {
        super.onPause();
        polling = false;
    }

    @Override
    public void onRequestPermissionsResult(int req, String[] perms, int[] res) {
        if (req == REQ_PERM && res.length > 0 && res[0] == PackageManager.PERMISSION_GRANTED)
            Install.publicFolder().mkdirs();
        updateFolderText();
    }

    @Override
    protected void onActivityResult(int req, int res, Intent data) {
        if (req == REQ_TREE && res == RESULT_OK && data != null && data.getData() != null) {
            tree = data.getData();
            getContentResolver().takePersistableUriPermission(tree,
                    Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
            getPreferences(MODE_PRIVATE).edit().putString("tree", tree.toString()).apply();
            updateFolderText();
            scan();
        }
    }

    private void launchGame() {
        Intent i = new Intent(this, SDLActivity.class);
        i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
        startActivity(i);
        overridePendingTransition(0, 0);
        finish();
    }

    // ------------------------------------------------------------ UI
    private int dp(float v) {
        return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }

    private TextView text(String s, float sp, int color, boolean bold) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(color);
        if (bold) t.setTypeface(Typeface.DEFAULT_BOLD);
        return t;
    }

    private Button button(String s, int color) {
        Button b = new Button(this);
        b.setText(s);
        b.setAllCaps(false);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        b.setTextColor(Color.WHITE);
        GradientDrawable g = new GradientDrawable();
        g.setColor(color);
        g.setCornerRadius(dp(10));
        b.setBackground(g);
        b.setPadding(dp(24), dp(12), dp(24), dp(12));
        return b;
    }

    private Button smallButton(String s, int color) {
        Button b = button(s, color);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        b.setPadding(dp(12), dp(6), dp(12), dp(6));
        return b;
    }

    private void showAboutDialog() {
        StringBuilder sb = new StringBuilder();
        sb.append(getString(R.string.app_name)).append("\n");
        try {
            PackageInfo pi = getPackageManager().getPackageInfo(getPackageName(), 0);
            sb.append(getString(R.string.about_version, pi.versionName)).append("\n\n");
        } catch (PackageManager.NameNotFoundException ignored) {
        }
        sb.append(getString(R.string.about_disclaimer)).append("\n\n");
        sb.append(getString(R.string.about_credit)).append("\n\n");
        appendAsset(sb, "nwii-inst/LICENSE", getString(R.string.about_license_title));
        appendAsset(sb, "nwii-tc/THIRD_PARTY.txt", getString(R.string.about_third_party_title));
        TextView tv = new TextView(this);
        tv.setText(sb.toString());
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        tv.setTypeface(Typeface.MONOSPACE);
        tv.setPadding(dp(16), dp(16), dp(16), dp(16));
        tv.setTextIsSelectable(true);
        ScrollView sv = new ScrollView(this);
        sv.addView(tv);
        new AlertDialog.Builder(this)
                .setTitle(R.string.about_title)
                .setView(sv)
                .setPositiveButton(android.R.string.ok, null)
                .show();
    }

    private void appendAsset(StringBuilder sb, String path, String title) {
        try (InputStream in = getAssets().open(path)) {
            java.io.ByteArrayOutputStream bo = new java.io.ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) bo.write(buf, 0, n);
            String content = new String(bo.toByteArray(), "UTF-8").trim();
            if (!content.isEmpty()) sb.append(title).append("\n").append(content).append("\n\n");
        } catch (IOException ignored) {
        }
    }

    private LinearLayout card() {
        LinearLayout l = new LinearLayout(this);
        l.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable g = new GradientDrawable();
        g.setColor(CARD);
        g.setCornerRadius(dp(12));
        l.setBackground(g);
        l.setPadding(dp(20), dp(16), dp(20), dp(16));
        return l;
    }

    private LinearLayout.LayoutParams lp(int top) {
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        p.topMargin = dp(top);
        return p;
    }

    private void buildUi() {
        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(BG);
        scroll.setFillViewport(true);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(32), dp(24), dp(32), dp(24));
        scroll.addView(root);

        TextView title = text(getString(R.string.app_name), 28, TEXT, true);
        LinearLayout topBar = new LinearLayout(this);
        topBar.setOrientation(LinearLayout.HORIZONTAL);
        topBar.setGravity(Gravity.CENTER_VERTICAL);
        topBar.addView(title, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1));
        Button aboutBtn = smallButton(getString(R.string.about), 0xFF607D8B);
        aboutBtn.setOnClickListener(v -> showAboutDialog());
        topBar.addView(aboutBtn);
        root.addView(topBar);
        root.addView(text(getString(R.string.subtitle), 15, DIM, false), lp(4));

        // ---- setup
        setupView = new LinearLayout(this);
        setupView.setOrientation(LinearLayout.VERTICAL);
        root.addView(setupView, lp(16));

        LinearLayout step1 = card();
        step1.addView(text(getString(R.string.step1), 17, TEXT, true));
        folderText = text("", 16, 0xFFFFD54F, false);
        folderText.setTypeface(Typeface.MONOSPACE);
        folderText.setTextIsSelectable(true);
        step1.addView(folderText, lp(8));
        step1.addView(text(getString(R.string.step1_hint), 14, DIM, false), lp(8));
        setupView.addView(step1, lp(0));

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        Button scanBtn = button(getString(R.string.scan), 0xFF1E88E5);
        scanBtn.setOnClickListener(v -> scan());
        Button pickBtn = button(getString(R.string.pick_folder), 0x00000000);
        ((GradientDrawable) pickBtn.getBackground()).setStroke(dp(2), 0xFF607D8B);
        pickBtn.setTextColor(0xFFB0BEC5);
        pickBtn.setOnClickListener(v -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION
                    | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
            startActivityForResult(i, REQ_TREE);
        });
        LinearLayout.LayoutParams bp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1);
        row.addView(scanBtn, bp);
        LinearLayout.LayoutParams bp2 = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1);
        bp2.leftMargin = dp(12);
        row.addView(pickBtn, bp2);
        setupView.addView(row, lp(12));

        LinearLayout step2 = card();
        step2.addView(text(getString(R.string.step2), 17, TEXT, true));
        summaryText = text("", 14, DIM, false);
        step2.addView(summaryText, lp(2));
        list = new LinearLayout(this);
        list.setOrientation(LinearLayout.VERTICAL);
        step2.addView(list, lp(6));
        spaceText = text("", 14, DIM, false);
        step2.addView(spaceText, lp(8));
        setupView.addView(step2, lp(12));

        installBar = new LinearLayout(this);
        installBar.setOrientation(LinearLayout.VERTICAL);
        installBar.setBackgroundColor(0xFF0B0F12);
        installBar.setPadding(dp(32), dp(10), dp(32), dp(12));
        installBtn = button(getString(R.string.install), OK);
        installBtn.setOnClickListener(v -> startInstall());
        installBar.addView(installBtn, lp(0));
        installBar.addView(text(getString(R.string.install_hint), 13, DIM, false), lp(6));

        // ---- progress
        progressView = card();
        progressView.setVisibility(View.GONE);
        stepText = text("", 20, TEXT, true);
        progressView.addView(stepText);
        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        progressView.addView(bar, lp(12));
        detailText = text("", 14, DIM, false);
        progressView.addView(detailText, lp(8));
        timeText = text("", 14, DIM, false);
        progressView.addView(timeText, lp(4));
        progressView.addView(text(getString(R.string.progress_hint), 14, DIM, false), lp(12));
        errorText = text("", 15, BAD, false);
        errorText.setVisibility(View.GONE);
        progressView.addView(errorText, lp(12));
        retryBtn = button(getString(R.string.resume), OK);
        retryBtn.setVisibility(View.GONE);
        retryBtn.setOnClickListener(v -> {
            InstallService.start(this);
            retryBtn.setVisibility(View.GONE);
            errorText.setVisibility(View.GONE);
            startPolling();
        });
        progressView.addView(retryBtn, lp(12));
        cancelBtn = button(getString(R.string.pause), 0xFF455A64);
        cancelBtn.setOnClickListener(v -> {
            Intent i = new Intent(this, InstallService.class).setAction("cancel");
            startForegroundService(i);
        });
        progressView.addView(cancelBtn, lp(12));
        changeBtn = button(getString(R.string.change_image), 0xFF455A64);
        changeBtn.setVisibility(View.GONE);
        changeBtn.setOnClickListener(v -> {
            // Keeps what is done (extracted game, objects); only the image choice goes.
            Install.source(this).delete();
            Install.status(this).delete();
            polling = false;
            refreshMode();
        });
        progressView.addView(changeBtn, lp(12));
        root.addView(progressView, lp(16));

        LinearLayout screen = new LinearLayout(this);
        screen.setOrientation(LinearLayout.VERTICAL);
        screen.setBackgroundColor(BG);
        screen.addView(scroll, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1));
        screen.addView(installBar, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT));
        setContentView(screen);
        updateFolderText();
        setInstallEnabled(false);
    }

    private void updateFolderText() {
        if (folderText == null) return;
        if (tree != null) folderText.setText(getString(R.string.picked_folder) + " " + tree.getLastPathSegment());
        else folderText.setText(shortPath(Install.publicFolder().getPath()));
    }

    private static String shortPath(String p) {
        return p.replaceFirst("^/storage/emulated/0/", "Memoria interna/");
    }

    private void setInstallEnabled(boolean on) {
        installBtn.setEnabled(on);
        installBtn.setAlpha(on ? 1f : 0.4f);
    }

    // ------------------------------------------------------------ mode
    /** Setup screen, or progress if an install is running / was interrupted. */
    private void refreshMode() {
        boolean started = Install.source(this).exists();
        setupView.setVisibility(started ? View.GONE : View.VISIBLE);
        installBar.setVisibility(started ? View.GONE : View.VISIBLE);
        progressView.setVisibility(started ? View.VISIBLE : View.GONE);
        if (started) {
            startPolling();
        } else {
            updateSpace();
            if (found.isEmpty()) scan();
        }
    }

    private void updateSpace() {
        long free = new StatFs(getFilesDir().getPath()).getAvailableBytes();
        spaceText.setText(String.format(Locale.getDefault(), getString(R.string.space), Install.gb(free),
                Install.gb(Install.NEED_BYTES)));
        spaceText.setTextColor(free < Install.NEED_BYTES ? BAD : DIM);
    }

    // ------------------------------------------------------------ scan
    private void scan() {
        found.clear();
        selected = keysFile = null;
        list.removeAllViews();
        summaryText.setText("");
        setInstallEnabled(false);
        if (tree != null) scanTree();
        // A picked folder without any image (e.g. Download itself) must not hide
        // the default Download/nWiiKart.
        if (found.isEmpty()) scanFolder();
        for (Found f : found) if (f.keys) keysFile = f;
        if (found.isEmpty()) {
            list.addView(text(getString(R.string.nothing_found), 15, DIM, false));
            return;
        }
        renderList();
        new Thread(this::validateAll, "nwii-probe").start();
    }

    private void scanFolder() {
        File[] files = Install.publicFolder().listFiles();
        if (files == null) return;
        for (File f : files) add(f.getName(), f.getPath(), f.length());
    }

    private void scanTree() {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree,
                DocumentsContract.getTreeDocumentId(tree));
        try (Cursor c = getContentResolver().query(children, new String[] {
                DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                DocumentsContract.Document.COLUMN_SIZE}, null, null, null)) {
            while (c != null && c.moveToNext()) {
                Uri doc = DocumentsContract.buildDocumentUriUsingTree(tree, c.getString(0));
                add(c.getString(1), doc.toString(), c.getLong(2));
            }
        } catch (Exception e) {
            list.addView(text(getString(R.string.folder_error) + " " + e.getMessage(), 15, BAD, false));
        }
    }

    private void add(String name, String path, long size) {
        String n = name.toLowerCase(Locale.ROOT);
        Found f = new Found();
        f.name = name;
        f.path = path;
        f.size = size;
        if (n.equals("keys.bin")) {
            f.keys = true;
            f.status = getString(R.string.keys_found);
        } else if (n.endsWith(".rvz") || n.endsWith(".iso")) {
            f.status = getString(R.string.checking);
        } else if (n.endsWith(".wbfs") || n.endsWith(".wia") || n.endsWith(".gcz") || n.endsWith(".ciso")) {
            f.status = getString(R.string.unsupported_format);
        } else {
            return;
        }
        found.add(f);
    }

    private void validateAll() {
        String want = expectedDolSha();
        for (Found f : found) {
            if (f.keys || !f.status.equals(getString(R.string.checking))) continue;
            boolean iso = f.name.toLowerCase(Locale.ROOT).endsWith(".iso");
            if (iso && keysFile == null) {
                f.status = getString(R.string.need_keys);
            } else {
                f.status = validate(f, iso, want);
            }
            ui.post(this::renderList);
        }
        ui.post(() -> {
            for (Found f : found) if (f.valid && selected == null) selected = f;
            renderList();
        });
    }

    private String validate(Found f, boolean iso, String wantSha) {
        ParcelFileDescriptor img = null, keys = null;
        try {
            String image = f.path, k = "";
            if (image.startsWith("content:")) {
                img = getContentResolver().openFileDescriptor(Uri.parse(image), "r");
                image = "/proc/self/fd/" + img.getFd();
            }
            if (iso) {
                k = keysFile.path;
                if (k.startsWith("content:")) {
                    keys = getContentResolver().openFileDescriptor(Uri.parse(k), "r");
                    k = "/proc/self/fd/" + keys.getFd();
                }
            }
            String[] r = Native.probe(image, k);
            if (r[0].isEmpty()) return getString(R.string.bad_image) + " (" + r[1] + ")";
            if (!Install.GAME_ID.equals(r[0])) return String.format(getString(R.string.wrong_game), r[0]);
            if (wantSha != null && !wantSha.equals(r[2])) return getString(R.string.wrong_revision);
            f.valid = true;
            return getString(R.string.valid);
        } catch (Exception e) {
            return getString(R.string.bad_image) + " (" + e.getMessage() + ")";
        } finally {
            try {
                if (img != null) img.close();
                if (keys != null) keys.close();
            } catch (IOException ignored) {
            }
        }
    }

    /** SHA-256 of main.dol from the recipe's [verify] table. */
    private String expectedDolSha() {
        try (InputStream in = getAssets().open("nwii-inst/recipe/rmce01.toml")) {
            byte[] buf = new byte[1 << 16];
            int n = in.read(buf);
            Matcher m = Pattern.compile("\"sys/main\\.dol\"\\s*=\\s*\"([0-9a-f]{64})\"")
                    .matcher(new String(buf, 0, Math.max(n, 0), "UTF-8"));
            return m.find() ? m.group(1) : null;
        } catch (IOException e) {
            return null;
        }
    }

    private void renderList() {
        list.removeAllViews();
        for (Found f : found) {
            LinearLayout r = new LinearLayout(this);
            r.setOrientation(LinearLayout.VERTICAL);
            r.setPadding(dp(12), dp(10), dp(12), dp(10));
            GradientDrawable g = new GradientDrawable();
            g.setCornerRadius(dp(8));
            g.setColor(f == selected ? 0xFF263238 : 0x00000000);
            if (f == selected) g.setStroke(dp(2), OK);
            r.setBackground(g);
            r.addView(text(f.name + "   " + Install.gb(f.size), 16, TEXT, true));
            int color = f.valid ? OK : f.keys ? DIM : f.status.equals(getString(R.string.checking)) ? DIM : BAD;
            r.addView(text(f.status, 14, color, false));
            if (f.valid) r.setOnClickListener(v -> { selected = f; renderList(); });
            list.addView(r, lp(4));
        }
        int images = 0, valid = 0;
        for (Found f : found) if (!f.keys) { images++; if (f.valid) valid++; }
        summaryText.setText(String.format(getString(R.string.summary), valid, images));
        long free = new StatFs(getFilesDir().getPath()).getAvailableBytes();
        setInstallEnabled(selected != null && free >= Install.NEED_BYTES);
        updateSpace();
    }

    // ------------------------------------------------------------ install
    private void startInstall() {
        if (selected == null) return;
        Map<String, String> m = new LinkedHashMap<>();
        m.put("image", selected.path);
        m.put("name", selected.name);
        if (selected.name.toLowerCase(Locale.ROOT).endsWith(".iso") && keysFile != null) m.put("keys", keysFile.path);
        try {
            Install.writeKv(Install.source(this), m);
        } catch (IOException e) {
            errorText.setText(e.getMessage());
            return;
        }
        Install.report(this).delete();
        InstallService.start(this);
        refreshMode();
    }

    private void startPolling() {
        if (polling) return;
        polling = true;
        ui.post(new Runnable() {
            @Override
            public void run() {
                if (!polling) return;
                pollStatus();
                ui.postDelayed(this, 700);
            }
        });
    }

    private void pollStatus() {
        if (Install.installed(this)) {
            polling = false;
            launchGame();
            return;
        }
        Map<String, String> s = Install.readKv(Install.status(this));
        long age = System.currentTimeMillis() - InstallService.parse(s.get("time"));
        String state = s.containsKey("state") ? s.get("state") : "";
        int index = (int) InstallService.parse(s.get("index"));
        String step = s.containsKey("step") ? s.get("step") : "prepare";
        boolean alive = "running".equals(state) && age < 6000;
        stepText.setText(String.format(getString(R.string.step_of), index + 1, Install.STEPS.length, stepLabel(step)));
        long done = InstallService.parse(s.get("done")), total = InstallService.parse(s.get("total"));
        bar.setIndeterminate(total <= 0 && alive);
        if (total > 0) bar.setProgress((int) (done * 1000 / total));
        detailText.setText(detail(step, s.get("stage"), done, total, s.get("msg")));
        timeText.setText(String.format(getString(R.string.elapsed), Install.hms(InstallService.parse(s.get("seconds")))));
        cancelBtn.setVisibility(alive ? View.VISIBLE : View.GONE);
        changeBtn.setVisibility(alive ? View.GONE : View.VISIBLE);
        if ("error".equals(state)) {
            errorText.setText(getString(R.string.failed) + "\n" + s.get("error"));
            errorText.setVisibility(View.VISIBLE);
            retryBtn.setText(R.string.retry);
            retryBtn.setVisibility(View.VISIBLE);
        } else if (!alive) {
            errorText.setText(R.string.interrupted);
            errorText.setVisibility(View.VISIBLE);
            retryBtn.setText(R.string.resume);
            retryBtn.setVisibility(View.VISIBLE);
        } else {
            errorText.setVisibility(View.GONE);
            retryBtn.setVisibility(View.GONE);
        }
    }

    private String stepLabel(String step) {
        // Not getIdentifier(): it misses with a renamed package (rename-manifest-package).
        switch (step) {
            case "prepare": return getString(R.string.step_prepare);
            case "extract": return getString(R.string.step_extract);
            case "translate": return getString(R.string.step_translate);
            case "texpack": return getString(R.string.step_texpack);
            case "compile": return getString(R.string.step_compile);
            case "verify": return getString(R.string.step_verify);
            case "cleanup": return getString(R.string.step_cleanup);
            default: return step;
        }
    }

    private String detail(String step, String stage, long done, long total, String msg) {
        if (msg == null) msg = "";
        if ("compile".equals(step) && msg.contains("|")) {
            // event|source|MemAvailable MB|SwapFree MB|temp C|seconds
            String[] f = msg.split("\\|", -1);
            String t = f.length > 4 && !f[4].equals("-1") ? "  ·  " + f[4] + " °C" : "";
            return String.format(getString(R.string.compile_detail), done, total, f.length > 1 ? f[1] : "", t);
        }
        if ("extract".equals(step) && total > 0)
            return String.format(Locale.getDefault(), "%s / %s", Install.gb(done), Install.gb(total));
        String s = (stage == null ? "" : stage) + (total > 0 ? " " + done + "/" + total : "");
        return (s + "  " + msg).trim();
    }
}
