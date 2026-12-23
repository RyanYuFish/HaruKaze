package io.harukaze.link;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.graphics.Color;
import android.net.Uri;
import android.os.Bundle;
import android.provider.OpenableColumns;
import android.os.Handler;
import android.os.Looper;
import android.view.View;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.EditText;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.List;

/** Graphical HaruKaze file manager over the 10088 HKTP/1 channel only. */
public final class FileManagerActivity extends Activity {
    private static final int REQ_DOWNLOAD = 11;
    private static final int REQ_UPLOAD = 12;

    private final Handler main = new Handler(Looper.getMainLooper());
    private String host;
    private String currentRel = "";
    private HaruKazeClient.FileEntry selected;
    private String pendingDownloadPath;
    private AuthKey.Key authKey;

    private EditText pathEdit;
    private TextView selectedText;
    private TextView logText;
    private ListView listView;
    private ArrayAdapter<HaruKazeClient.FileEntry> adapter;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        host = getIntent().getStringExtra("host");
        if (host == null || host.isEmpty()) {
            Toast.makeText(this, "缺少车机地址", Toast.LENGTH_LONG).show();
            finish();
            return;
        }
        buildUi();
        navigate(HaruKazeClient.HARUKAZE_ROOT_ABS);
    }

    private void buildUi() {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(12);
        root.setPadding(pad, pad, pad, pad);
        setContentView(root);

        TextView title = new TextView(this);
        title.setText("文件管理 · 10088 / HaruKaze");
        title.setTextSize(18);
        title.setTextColor(Color.rgb(27, 94, 32));
        root.addView(fullWidth(title));

        pathEdit = new EditText(this);
        pathEdit.setSingleLine(true);
        pathEdit.setText(HaruKazeClient.HARUKAZE_ROOT_ABS);
        pathEdit.setHint(HaruKazeClient.HARUKAZE_ROOT_ABS);
        root.addView(fullWidth(pathEdit));

        LinearLayout navRow = row();
        navRow.addView(button("打开", v -> navigate(pathEdit.getText().toString())));
        navRow.addView(button("上级", v -> navigateParent()));
        navRow.addView(button("刷新", v -> navigate(pathEdit.getText().toString())));
        root.addView(navRow);

        listView = new ListView(this);
        adapter = new ArrayAdapter<>(this, android.R.layout.simple_list_item_1);
        listView.setAdapter(adapter);
        listView.setOnItemClickListener((parent, view, position, id) -> {
            HaruKazeClient.FileEntry entry = adapter.getItem(position);
            if (entry == null) return;
            if (entry.dir) {
                navigate(join(currentRel, entry.name));
            } else {
                selected = entry;
                selectedText.setText("已选文件：" + entry.name + " · " + entry.size + " B");
            }
        });
        LinearLayout listWrap = new LinearLayout(this);
        listWrap.setLayoutParams(new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f));
        listWrap.addView(listView, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.MATCH_PARENT));
        root.addView(listWrap);

        selectedText = new TextView(this);
        selectedText.setText("已选文件：无（点击目录进入，点击文件选中）");
        selectedText.setTextSize(13);
        root.addView(fullWidth(selectedText));

        LinearLayout opRow = row();
        opRow.addView(button("下载选中", v -> downloadSelected()));
        opRow.addView(button("上传到此目录", v -> uploadHere()));
        root.addView(opRow);

        LinearLayout opRow2 = row();
        opRow2.addView(button("新建文件夹", v -> promptMkdir()));
        opRow2.addView(button("删除选中", v -> deleteSelected()));
        root.addView(opRow2);

        logText = new TextView(this);
        logText.setTextSize(11);
        logText.setTextColor(Color.rgb(80, 80, 80));
        logText.setBackgroundColor(Color.rgb(248, 248, 248));
        logText.setPadding(dp(6), dp(6), dp(6), dp(6));
        root.addView(fullWidth(logText));
        log("默认目录：" + HaruKazeClient.HARUKAZE_ROOT_ABS + "；可进入任意子目录上传认证文件。");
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
                    selected = null;
                    pathEdit.setText(HaruKazeClient.absPath(rel));
                    selectedText.setText("已选文件：无（点击目录进入，点击文件选中）");
                    adapter.clear();
                    adapter.addAll(entries);
                    adapter.notifyDataSetChanged();
                    log("当前目录：" + HaruKazeClient.absPath(rel));
                });
            } catch (IOException e) {
                log("✗ 列目录失败：" + e.getMessage());
            }
        });
    }

    private void navigateParent() {
        String rel = currentRel;
        int slash = rel.lastIndexOf('/');
        navigate(slash < 0 ? HaruKazeClient.HARUKAZE_ROOT_ABS : rel.substring(0, slash));
    }

    private void downloadSelected() {
        HaruKazeClient.FileEntry entry = selected;
        if (entry == null || entry.dir) {
            toast("请先点击选中一个文件");
            return;
        }
        pendingDownloadPath = join(currentRel, entry.name);
        Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT)
                .addCategory(Intent.CATEGORY_OPENABLE)
                .setType("*/*")
                .putExtra(Intent.EXTRA_TITLE, entry.name);
        try {
            startActivityForResult(intent, REQ_DOWNLOAD);
        } catch (Exception e) {
            toast("无法打开保存器：" + e.getMessage());
        }
    }

    private void promptMkdir() {
        EditText nameEdit = new EditText(this);
        nameEdit.setSingleLine(true);
        nameEdit.setHint("例如 zeelink-widget/identity");
        new AlertDialog.Builder(this)
                .setTitle("新建文件夹（相对当前目录）")
                .setView(nameEdit)
                .setPositiveButton("创建", (dialog, which) -> {
                    String raw = nameEdit.getText().toString().trim();
                    if (raw.isEmpty()) { toast("请输入文件夹名"); return; }
                    String target = join(currentRel, raw);
                    runTask(() -> {
                        try {
                            HaruKazeClient.mkdir(host, HaruKazeClient.DEFAULT_PORT, target,
                                    message -> signer().sign(message), this::log);
                            navigate(HaruKazeClient.absPath(currentRel));
                        } catch (IOException e) {
                            log("✗ 新建文件夹失败：" + e.getMessage());
                        }
                    });
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void deleteSelected() {
        HaruKazeClient.FileEntry entry = selected;
        if (entry == null) { toast("请先点击选中文件或目录"); return; }
        String remote = join(currentRel, entry.name);
        new AlertDialog.Builder(this)
                .setTitle("确认删除")
                .setMessage((entry.dir ? "目录 " : "文件 ") + absDisplay(remote) + "？")
                .setPositiveButton("删除", (dialog, which) -> runTask(() -> {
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

    private static String absDisplay(String rel) {
        return rel == null || rel.isEmpty()
                ? HaruKazeClient.HARUKAZE_ROOT_ABS
                : HaruKazeClient.HARUKAZE_ROOT_ABS + rel;
    }

    private void uploadHere() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT)
                .addCategory(Intent.CATEGORY_OPENABLE)
                .setType("*/*")
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        try {
            startActivityForResult(intent, REQ_UPLOAD);
        } catch (Exception e) {
            toast("无法打开文件选择器：" + e.getMessage());
        }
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
                    String remote = join(currentRel, name);
                    HaruKazeClient.FileResult res = HaruKazeClient.putFile(
                            host, HaruKazeClient.DEFAULT_PORT, remote, local,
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
        try (android.database.Cursor c = getContentResolver().query(
                uri, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst()) {
                String name = c.getString(0);
                if (name != null && !name.isEmpty()) return name;
            }
        } catch (Exception ignored) {
        }
        String path = uri.getLastPathSegment();
        if (path == null) return "upload.bin";
        int slash = path.lastIndexOf('/');
        return slash >= 0 ? path.substring(slash + 1) : path;
    }

    private static String join(String dir, String name) {
        return dir == null || dir.isEmpty() ? name : dir + "/" + name;
    }

    private LinearLayout row() {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        return row;
    }

    private <T extends View> T fullWidth(T view) {
        view.setLayoutParams(new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));
        return view;
    }

    private Button button(String text, View.OnClickListener listener) {
        Button b = new Button(this);
        b.setText(text);
        b.setOnClickListener(listener);
        b.setLayoutParams(new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        return b;
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    private void runTask(Runnable task) {
        new Thread(() -> {
            try {
                task.run();
            } catch (Exception e) {
                log("✗ " + (e.getMessage() == null ? e.toString() : e.getMessage()));
            }
        }, "harulink-file").start();
    }

    private void log(String line) {
        main.post(() -> {
            String old = logText.getText().toString();
            if (old.length() > 6000) old = old.substring(old.length() - 6000);
            logText.setText(old + line + "\n");
        });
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
}
