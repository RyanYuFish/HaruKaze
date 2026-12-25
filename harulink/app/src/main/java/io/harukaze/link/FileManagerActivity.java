package io.harukaze.link;

import android.content.Intent;
import android.content.res.Configuration;
import android.database.Cursor;
import android.graphics.Color;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.OpenableColumns;
import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.appcompat.app.AppCompatActivity;
import androidx.core.graphics.Insets;
import androidx.core.view.ViewCompat;
import androidx.core.view.WindowCompat;
import androidx.core.view.WindowInsetsCompat;
import androidx.core.view.WindowInsetsControllerCompat;
import androidx.recyclerview.widget.LinearLayoutManager;
import androidx.recyclerview.widget.RecyclerView;

import com.google.android.material.bottomsheet.BottomSheetDialog;
import com.google.android.material.button.MaterialButton;
import com.google.android.material.color.MaterialColors;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.textfield.TextInputEditText;
import com.google.android.material.textfield.TextInputLayout;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/** Material You HaruKaze file manager over the public 10088 HKTP/1 channel only. */
public final class FileManagerActivity extends AppCompatActivity {
    private static final int REQ_DOWNLOAD = 11;
    private static final int REQ_UPLOAD = 12;

    private final Handler main = new Handler(Looper.getMainLooper());
    private final FileAdapter adapter = new FileAdapter();
    private String host;
    private String currentRel = "";
    private String pendingDownloadPath;
    private AuthKey.Key authKey;

    private TextInputEditText pathEdit;
    private TextView statusText;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        WindowCompat.setDecorFitsSystemWindows(getWindow(), false);
        getWindow().setStatusBarColor(Color.TRANSPARENT);
        getWindow().setNavigationBarColor(Color.TRANSPARENT);
        boolean night = (getResources().getConfiguration().uiMode
                & Configuration.UI_MODE_NIGHT_MASK) == Configuration.UI_MODE_NIGHT_YES;
        WindowInsetsControllerCompat ctrl = WindowCompat.getInsetsController(
                getWindow(), getWindow().getDecorView());
        ctrl.setAppearanceLightStatusBars(!night);
        ctrl.setAppearanceLightNavigationBars(!night);

        setContentView(R.layout.activity_file_manager);
        View root = findViewById(R.id.root_fm);
        final int top = root.getPaddingTop();
        final int bottom = root.getPaddingBottom();
        ViewCompat.setOnApplyWindowInsetsListener(root, (v, insets) -> {
            Insets bars = insets.getInsets(WindowInsetsCompat.Type.systemBars()
                    | WindowInsetsCompat.Type.displayCutout()
                    | WindowInsetsCompat.Type.ime());
            v.setPadding(v.getPaddingLeft(), top + bars.top,
                    v.getPaddingRight(), bottom + bars.bottom);
            return insets;
        });
        ViewCompat.requestApplyInsets(root);

        host = getIntent().getStringExtra("host");
        if (host == null || host.isEmpty()) {
            toast("缺少车机地址");
            finish();
            return;
        }

        TextView subtitle = findViewById(R.id.tv_fm_subtitle);
        subtitle.setText(host + " · 10088 / HaruKaze");
        pathEdit = findViewById(R.id.et_fm_path);
        statusText = findViewById(R.id.tv_fm_status);
        pathEdit.setText(HaruKazeClient.HARUKAZE_ROOT_ABS);

        RecyclerView rv = findViewById(R.id.rv_fm_list);
        rv.setLayoutManager(new LinearLayoutManager(this));
        rv.setAdapter(adapter);

        findViewById(R.id.btn_back).setOnClickListener(v -> finish());
        findViewById(R.id.btn_fm_refresh).setOnClickListener(v -> navigate(currentPathText()));
        findViewById(R.id.btn_fm_open).setOnClickListener(v -> navigate(currentPathText()));
        findViewById(R.id.btn_fm_up).setOnClickListener(v -> navigateParent());
        findViewById(R.id.btn_fm_mkdir).setOnClickListener(v -> promptMkdir());
        findViewById(R.id.btn_fm_upload).setOnClickListener(v -> uploadHere());

        navigate(HaruKazeClient.HARUKAZE_ROOT_ABS);
    }

    private String currentPathText() {
        return pathEdit.getText() == null ? HaruKazeClient.HARUKAZE_ROOT_ABS : pathEdit.getText().toString();
    }

    private void navigate(String input) {
        runTask(() -> {
            try {
                String rel = HaruKazeClient.normalizeRemoteDir(input);
                List<HaruKazeClient.FileEntry> entries = HaruKazeClient.listDir(
                        host, HaruKazeClient.DEFAULT_PORT, rel,
                        message -> signer().sign(message), this::log);
                main.post(() -> {
                    currentRel = rel;
                    pathEdit.setText(HaruKazeClient.absPath(rel));
                    adapter.submit(entries);
                    log(entries.size() + " 项 · " + HaruKazeClient.absPath(rel));
                });
            } catch (IOException e) {
                log("✗ 列目录失败：" + e.getMessage());
            }
        });
    }

    private void navigateParent() {
        int slash = currentRel.lastIndexOf('/');
        navigate(slash < 0 ? HaruKazeClient.HARUKAZE_ROOT_ABS : currentRel.substring(0, slash));
    }

    private void showItemSheet(HaruKazeClient.FileEntry entry) {
        String rel = join(currentRel, entry.name);
        String abs = absDisplay(rel);
        BottomSheetDialog sheet = new BottomSheetDialog(this);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackgroundResource(R.drawable.bg_sheet_surface);
        int pad = dp(20);
        box.setPadding(pad, dp(12), pad, dp(24));

        View handle = new View(this);
        LinearLayout.LayoutParams hlp = new LinearLayout.LayoutParams(dp(36), dp(4));
        hlp.gravity = android.view.Gravity.CENTER_HORIZONTAL;
        hlp.bottomMargin = dp(14);
        handle.setLayoutParams(hlp);
        handle.setBackgroundResource(R.drawable.bg_drag_handle);
        box.addView(handle);

        TextView title = new TextView(this);
        title.setText(entry.name);
        title.setTypeface(android.graphics.Typeface.MONOSPACE, android.graphics.Typeface.BOLD);
        title.setTextSize(16f);
        title.setTextColor(MaterialColors.getColor(title, com.google.android.material.R.attr.colorOnSurface));
        box.addView(title);

        TextView sub = new TextView(this);
        sub.setText(abs + (entry.dir ? "/" : " · " + formatSize(entry.size)));
        sub.setTypeface(android.graphics.Typeface.MONOSPACE);
        sub.setTextSize(11.5f);
        sub.setTextColor(MaterialColors.getColor(sub, com.google.android.material.R.attr.colorOnSurfaceVariant));
        sub.setPadding(0, dp(4), 0, dp(14));
        box.addView(sub);

        if (entry.dir) {
            box.addView(tonalBtn("进入目录", R.drawable.ic_folder, v -> {
                sheet.dismiss();
                navigate(rel);
            }));
        } else {
            box.addView(tonalBtn("下载到本地", R.drawable.ic_download, v -> {
                sheet.dismiss();
                pendingDownloadPath = rel;
                Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT)
                        .addCategory(Intent.CATEGORY_OPENABLE)
                        .setType("*/*")
                        .putExtra(Intent.EXTRA_TITLE, entry.name);
                try { startActivityForResult(intent, REQ_DOWNLOAD); }
                catch (Exception e) { toast("无法打开保存器：" + e.getMessage()); }
            }));
        }

        MaterialButton del = new MaterialButton(this, null,
                com.google.android.material.R.attr.materialButtonOutlinedStyle);
        LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        dlp.topMargin = dp(8);
        del.setLayoutParams(dlp);
        del.setText(entry.dir ? "删除目录" : "删除文件");
        del.setIconResource(R.drawable.ic_delete_log);
        del.setOnClickListener(v -> {
            sheet.dismiss();
            confirmDelete(entry, rel, abs);
        });
        box.addView(del);

        sheet.setContentView(box);
        sheet.show();
    }

    private MaterialButton tonalBtn(String text, int iconRes, View.OnClickListener click) {
        MaterialButton b = new MaterialButton(this, null,
                com.google.android.material.R.attr.materialButtonStyle);
        b.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        b.setText(text);
        b.setIconResource(iconRes);
        b.setBackgroundTintList(android.content.res.ColorStateList.valueOf(
                MaterialColors.getColor(b, com.google.android.material.R.attr.colorSecondaryContainer)));
        int fg = MaterialColors.getColor(b, com.google.android.material.R.attr.colorOnSecondaryContainer);
        b.setTextColor(fg);
        b.setIconTint(android.content.res.ColorStateList.valueOf(fg));
        b.setOnClickListener(click);
        return b;
    }

    private void promptMkdir() {
        TextInputLayout til = new TextInputLayout(this, null,
                com.google.android.material.R.attr.textInputOutlinedStyle);
        til.setHint("新文件夹名");
        TextInputEditText et = new TextInputEditText(til.getContext());
        et.setSingleLine(true);
        til.addView(et);
        FrameLayout wrap = new FrameLayout(this);
        wrap.setPadding(dp(20), dp(12), dp(20), dp(4));
        wrap.addView(til);
        new MaterialAlertDialogBuilder(this)
                .setTitle("新建文件夹")
                .setView(wrap)
                .setPositiveButton("创建", (d, w) -> {
                    String raw = et.getText() == null ? "" : et.getText().toString().trim();
                    if (raw.isEmpty()) { toast("请输入文件夹名"); return; }
                    String target = join(currentRel, raw);
                    runTask(() -> {
                        try {
                            HaruKazeClient.mkdir(host, HaruKazeClient.DEFAULT_PORT, target,
                                    message -> signer().sign(message), this::log);
                            navigate(HaruKazeClient.absPath(currentRel));
                        } catch (IOException e) {
                            log("✗ 新建失败：" + e.getMessage());
                        }
                    });
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void confirmDelete(HaruKazeClient.FileEntry entry, String remote, String abs) {
        new MaterialAlertDialogBuilder(this)
                .setTitle("确认删除")
                .setMessage((entry.dir ? "目录 " : "文件 ") + abs + "？")
                .setPositiveButton("删除", (d, w) -> runTask(() -> {
                    try {
                        HaruKazeClient.deletePath(host, HaruKazeClient.DEFAULT_PORT, remote,
                                message -> signer().sign(message), this::log);
                        navigate(HaruKazeClient.absPath(currentRel));
                    } catch (IOException e) {
                        log("✗ 删除失败：" + e.getMessage());
                    }
                }))
                .setNegativeButton("取消", null)
                .show();
    }

    private void uploadHere() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT)
                .addCategory(Intent.CATEGORY_OPENABLE)
                .setType("*/*")
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        try { startActivityForResult(intent, REQ_UPLOAD); }
        catch (Exception e) { toast("无法打开文件选择器：" + e.getMessage()); }
    }

    @Override
    protected void onActivityResult(int req, int result, Intent data) {
        super.onActivityResult(req, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        Uri uri = data.getData();
        if (req == REQ_DOWNLOAD) {
            String remote = pendingDownloadPath;
            runTask(() -> {
                try (OutputStream out = getContentResolver().openOutputStream(uri)) {
                    if (out == null) throw new IOException("无法写入选定文件");
                    HaruKazeClient.FileResult res = HaruKazeClient.fetchFile(
                            host, HaruKazeClient.DEFAULT_PORT, remote, out,
                            message -> signer().sign(message), null, this::log);
                    log("下载完成：" + res.path + " · " + res.transferred + " B");
                } catch (IOException e) {
                    log("✗ 下载失败：" + e.getMessage());
                }
            });
            return;
        }
        if (req == REQ_UPLOAD) {
            String name = displayName(uri);
            runTask(() -> {
                try {
                    File local = copyToCache(uri, name, HaruKazeClient.MAX_FILE_BYTES);
                    HaruKazeClient.FileResult res = HaruKazeClient.putFile(
                            host, HaruKazeClient.DEFAULT_PORT, join(currentRel, name), local,
                            message -> signer().sign(message), null, this::log);
                    log("上传完成：" + res.path + " · " + res.transferred + " B");
                    navigate(HaruKazeClient.absPath(currentRel));
                } catch (IOException e) {
                    log("✗ 上传失败：" + e.getMessage());
                }
            });
        }
    }

    private HaruKazeClient.Signer signer() throws IOException {
        if (authKey == null) authKey = AuthStore.load(this);
        return AuthStore.signer(this, authKey);
    }

    private File copyToCache(Uri uri, String name, long max) throws IOException {
        File out = new File(getCacheDir(), "upload-" + System.nanoTime() + "-" + name);
        try (InputStream in = getContentResolver().openInputStream(uri);
             FileOutputStream fos = new FileOutputStream(out)) {
            if (in == null) throw new IOException("无法读取选定文件");
            byte[] buf = new byte[16384];
            long total = 0;
            int n;
            while ((n = in.read(buf)) > 0) {
                total += n;
                if (total > max) throw new IOException("文件超过 " + max + " B 限制");
                fos.write(buf, 0, n);
            }
        }
        return out;
    }

    private String displayName(Uri uri) {
        try (Cursor c = getContentResolver().query(
                uri, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst() && c.getString(0) != null && !c.getString(0).isEmpty()) {
                return c.getString(0);
            }
        } catch (Exception ignored) { }
        String path = uri.getLastPathSegment();
        if (path == null) return "upload.bin";
        int slash = path.lastIndexOf('/');
        return slash >= 0 ? path.substring(slash + 1) : path;
    }

    private static String join(String dir, String name) {
        return dir == null || dir.isEmpty() ? name : dir + "/" + name;
    }

    private static String absDisplay(String rel) {
        return rel == null || rel.isEmpty()
                ? HaruKazeClient.HARUKAZE_ROOT_ABS
                : HaruKazeClient.HARUKAZE_ROOT_ABS + rel;
    }

    private static String formatSize(long bytes) {
        if (bytes < 1024) return bytes + " B";
        if (bytes < 1024 * 1024) return String.format(Locale.ROOT, "%.1f KiB", bytes / 1024.0);
        return String.format(Locale.ROOT, "%.2f MiB", bytes / (1024.0 * 1024.0));
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    private void runTask(Runnable task) {
        new Thread(() -> {
            try { task.run(); }
            catch (Exception e) { log("✗ " + (e.getMessage() == null ? e.toString() : e.getMessage())); }
        }, "harulink-file").start();
    }

    private void log(String line) {
        main.post(() -> statusText.setText(line));
    }

    private void toast(String msg) {
        main.post(() -> Toast.makeText(this, msg, Toast.LENGTH_LONG).show());
    }

    @Override
    protected void onDestroy() {
        if (authKey != null) {
            authKey.destroy();
            authKey = null;
        }
        super.onDestroy();
    }

    private final class FileAdapter extends RecyclerView.Adapter<FileVH> {
        private final List<HaruKazeClient.FileEntry> items = new ArrayList<>();

        void submit(List<HaruKazeClient.FileEntry> next) {
            items.clear();
            items.addAll(next);
            notifyDataSetChanged();
        }

        @NonNull
        @Override
        public FileVH onCreateViewHolder(@NonNull ViewGroup parent, int viewType) {
            View v = LayoutInflater.from(parent.getContext())
                    .inflate(R.layout.item_remote_file, parent, false);
            return new FileVH(v);
        }

        @Override
        public void onBindViewHolder(@NonNull FileVH h, int position) {
            HaruKazeClient.FileEntry entry = items.get(position);
            h.name.setText(entry.dir ? entry.name + "/" : entry.name);
            h.meta.setText(entry.dir ? "目录" : formatSize(entry.size));
            h.icon.setImageResource(entry.dir ? R.drawable.ic_folder : R.drawable.ic_file_doc);
            int bgAttr = entry.dir
                    ? com.google.android.material.R.attr.colorPrimaryContainer
                    : com.google.android.material.R.attr.colorSecondaryContainer;
            int fgAttr = entry.dir
                    ? com.google.android.material.R.attr.colorOnPrimaryContainer
                    : com.google.android.material.R.attr.colorOnSecondaryContainer;
            h.iconBox.getBackground().mutate().setTint(MaterialColors.getColor(h.iconBox, bgAttr));
            h.icon.setImageTintList(android.content.res.ColorStateList.valueOf(
                    MaterialColors.getColor(h.icon, fgAttr)));
            h.itemView.setOnClickListener(v -> {
                if (entry.dir) navigate(join(currentRel, entry.name));
                else showItemSheet(entry);
            });
            h.more.setOnClickListener(v -> showItemSheet(entry));
        }

        @Override
        public int getItemCount() {
            return items.size();
        }
    }

    private static final class FileVH extends RecyclerView.ViewHolder {
        final FrameLayout iconBox;
        final ImageView icon;
        final TextView name;
        final TextView meta;
        final MaterialButton more;

        FileVH(View v) {
            super(v);
            iconBox = v.findViewById(R.id.fm_icon_box);
            icon = v.findViewById(R.id.fm_icon);
            name = v.findViewById(R.id.fm_name);
            meta = v.findViewById(R.id.fm_meta);
            more = v.findViewById(R.id.fm_more);
        }
    }
}
