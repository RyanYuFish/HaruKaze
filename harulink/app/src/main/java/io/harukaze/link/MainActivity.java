package io.harukaze.link;

import android.Manifest;
import android.app.Activity;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.net.Uri;
import android.net.wifi.p2p.WifiP2pDevice;
import android.net.wifi.p2p.WifiP2pGroup;
import android.net.wifi.p2p.WifiP2pInfo;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;

/** HaruLink public debug client: Wi-Fi Direct + HaruKaze HKTP/1 on TCP 10088. */
public final class MainActivity extends Activity {
    private static final int REQ_KEY = 1;
    private static final int REQ_HKP = 2;
    private static final int REQ_PULL = 3;
    private static final int REQ_PUT = 4;

    private final Handler main = new Handler(Looper.getMainLooper());
    private SharedPreferences prefs;
    private P2pAccess access;
    private CarP2p p2p;
    private List<WifiP2pDevice> peers;

    private EditText hostEdit;
    private EditText pubEdit;
    private EditText remotePathEdit;
    private EditText appIdEdit;
    private TextView statusText;
    private TextView logText;
    private LinearLayout peersBox;

    private Uri pendingPullUri;
    private File pendingPutFile;
    private String pendingPutPath;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        prefs = getSharedPreferences("harulink", MODE_PRIVATE);
        access = new P2pAccess(this, this::log);
        buildUi();

        try {
            p2p = new CarP2p(this, main, new CarP2p.Listener() {
                @Override public void onLine(String line) { log(line); }
                @Override public void onPeers(List<WifiP2pDevice> devices) {
                    main.post(() -> showPeers(devices));
                }
                @Override public void onGroup(WifiP2pInfo info, WifiP2pGroup group) {
                    main.post(() -> {
                        if (info != null && info.groupFormed) {
                            status("Wi-Fi Direct：已建组" + (info.isGroupOwner ? "（本机组主）" : ""));
                            if (info.groupOwnerAddress != null) {
                                String ip = info.groupOwnerAddress.getHostAddress();
                                hostEdit.setText(ip);
                                prefs.edit().putString("host", ip).apply();
                                log("组主地址：" + ip + "（已填入连接地址）");
                            }
                            if (group != null) log("组名：" + group.getNetworkName());
                        } else {
                            status("Wi-Fi Direct：未建组");
                        }
                    });
                }
            });
        } catch (RuntimeException e) {
            log("Wi-Fi Direct 初始化失败：" + e.getMessage());
        }
    }

    private void buildUi() {
        ScrollView scroll = new ScrollView(this);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(12);
        root.setPadding(pad, pad, pad, pad);
        scroll.addView(root, new ScrollView.LayoutParams(
                ScrollView.LayoutParams.MATCH_PARENT, ScrollView.LayoutParams.WRAP_CONTENT));
        setContentView(scroll);

        TextView title = new TextView(this);
        title.setText("HaruLink · HaruKaze 10088 调试通道");
        title.setTextSize(19);
        title.setTextColor(Color.rgb(27, 94, 32));
        title.setPadding(0, 0, 0, dp(10));
        root.addView(title);

        statusText = new TextView(this);
        statusText.setText("状态：未连接");
        statusText.setTextSize(14);
        root.addView(fullWidth(statusText));

        hostEdit = edit(root, "车机地址", prefs.getString("host", "192.168.0.1"), "例如 192.168.0.1");
        pubEdit = edit(root, "车机公钥（可留空用内置）",
                prefs.getString("pub", AuthKey.DEFAULT_PUBLIC_B64),
                "ssh-ed25519 公钥 / base64 / 64 位 hex");
        remotePathEdit = edit(root, "远端 HaruKaze 路径",
                prefs.getString("path", "launch.log"),
                "launch.log / logs/x.txt / tmp/x.bin / inbox/x.hkp");
        appIdEdit = edit(root, "应用 ID（卸载用）", prefs.getString("appId", ""), "例如 koharu");

        LinearLayout p2pRow = row();
        p2pRow.addView(button("扫描车辆", v -> access.run(() -> {
            if (p2p != null) p2p.scan();
        })));
        p2pRow.addView(button("断开 P2P", v -> {
            if (p2p != null) p2p.disconnect();
        }));
        root.addView(p2pRow);

        peersBox = new LinearLayout(this);
        peersBox.setOrientation(LinearLayout.VERTICAL);
        root.addView(fullWidth(peersBox));

        LinearLayout linkRow = row();
        linkRow.addView(button("导入 Ed25519 私钥", v -> openFile(REQ_KEY)));
        linkRow.addView(button("查询状态", v -> runWithKey(key -> {
            String host = host();
            HaruKazeClient.Status st = HaruKazeClient.queryStatus(
                    host, HaruKazeClient.DEFAULT_PORT, signer(key), MainActivity.this::log);
            log("HKTP/1 版本 " + st.version + " · 端口 " + st.port
                    + " · 可用 " + st.availBytes + " B");
            log("inbox：" + st.inboxFiles);
            for (HaruKazeClient.InstalledApp a : st.apps) {
                log("已安装：" + a.id + " v" + a.version + " · " + a.name);
            }
        })));
        root.addView(linkRow);

        LinearLayout hkpRow = row();
        hkpRow.addView(button("安装 HKP", v -> openFile(REQ_HKP)));
        hkpRow.addView(button("卸载应用", v -> runWithKey(key -> {
            String id = appIdEdit.getText().toString().trim();
            String result = HaruKazeClient.uninstallApp(
                    host(), HaruKazeClient.DEFAULT_PORT, id, signer(key), MainActivity.this::log);
            log("卸载返回：" + result);
        })));
        root.addView(hkpRow);

        LinearLayout fileRow = row();
        fileRow.addView(button("取回文件", v -> {
            saveRemotePath();
            Intent create = new Intent(Intent.ACTION_CREATE_DOCUMENT)
                    .addCategory(Intent.CATEGORY_OPENABLE)
                    .setType("*/*")
                    .putExtra(Intent.EXTRA_TITLE, fileName(remotePathEdit.getText().toString()));
            try {
                startActivityForResult(create, REQ_PULL);
            } catch (Exception e) {
                toast("无法打开文件保存器：" + e.getMessage());
            }
        }));
        fileRow.addView(button("发送文件", v -> {
            saveRemotePath();
            openFile(REQ_PUT);
        }));
        root.addView(fileRow);

        TextView helper = new TextView(this);
        helper.setText("文件白名单：读取 launch.log / launch.log.1 / apps.json / runtime.version / "
                + "logs|run|tmp|inbox|res|data 下文件；写入 logs|tmp|inbox|data 下文件。"
                + "车端拒绝绝对路径、.. 和符号链接。");
        helper.setTextSize(12);
        helper.setTextColor(Color.rgb(90, 90, 90));
        helper.setPadding(0, dp(6), 0, dp(8));
        root.addView(fullWidth(helper));

        logText = new TextView(this);
        logText.setTextSize(12);
        logText.setTextIsSelectable(true);
        logText.setBackgroundColor(Color.rgb(245, 245, 245));
        logText.setPadding(dp(8), dp(8), dp(8), dp(8));
        log("HaruLink 1.0.0 · 仅使用 10088 专有端口；无远程 shell 能力。");
        log("步骤：扫描车辆 → 点设备连接 → 导入私钥 → 查询/安装/文件收发。");
        root.addView(fullWidth(logText));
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

    private EditText edit(LinearLayout parent, String label, String value, String hint) {
        TextView tv = new TextView(this);
        tv.setText(label);
        tv.setTextSize(13);
        tv.setPadding(0, dp(6), 0, dp(2));
        parent.addView(fullWidth(tv));
        EditText et = new EditText(this);
        et.setText(value == null ? "" : value);
        et.setHint(hint);
        et.setSingleLine(true);
        parent.addView(fullWidth(et));
        return et;
    }

    private Button button(String text, View.OnClickListener listener) {
        Button b = new Button(this);
        b.setText(text);
        b.setOnClickListener(listener);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
        lp.setMargins(dp(2), dp(4), dp(2), dp(4));
        b.setLayoutParams(lp);
        return b;
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    private String host() {
        String host = hostEdit.getText().toString().trim();
        if (host.isEmpty()) throw new IllegalArgumentException("请填写车机地址");
        return host;
    }

    private void saveRemotePath() {
        String path = remotePathEdit.getText().toString().trim();
        prefs.edit().putString("path", path).apply();
    }

    private static String fileName(String path) {
        int slash = path.lastIndexOf('/');
        return slash >= 0 ? path.substring(slash + 1) : path;
    }

    private void showPeers(List<WifiP2pDevice> devices) {
        peers = devices;
        peersBox.removeAllViews();
        if (devices == null || devices.isEmpty()) {
            TextView empty = new TextView(this);
            empty.setText("未发现设备；仪表需处于 OTA Update 窗口。");
            empty.setTextSize(12);
            peersBox.addView(fullWidth(empty));
            return;
        }
        for (WifiP2pDevice d : devices) {
            Button b = new Button(this);
            String name = d.deviceName == null ? "未命名设备" : d.deviceName;
            b.setText(name + "\n" + d.deviceAddress);
            b.setGravity(Gravity.CENTER);
            b.setOnClickListener(v -> {
                if (p2p != null) p2p.connect(d);
            });
            peersBox.addView(fullWidth(b));
        }
    }

    private void openFile(int requestCode) {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT)
                .addCategory(Intent.CATEGORY_OPENABLE)
                .setType("*/*")
                .addFlags(Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION)
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        try {
            startActivityForResult(intent, requestCode);
        } catch (Exception e) {
            toast("无法打开文件选择器：" + e.getMessage());
        }
    }

    @Override
    protected void onActivityResult(int req, int result, Intent data) {
        super.onActivityResult(req, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        Uri uri = data.getData();
        if (req == REQ_KEY) {
            try {
                getContentResolver().takePersistableUriPermission(
                        uri, Intent.FLAG_GRANT_READ_URI_PERMISSION);
                prefs.edit().putString("keyUri", uri.toString()).apply();
                log("✓ 已保存 Ed25519 私钥引用（内容不复制到公开工程）");
            } catch (Exception e) {
                toast("无法保存私钥引用：" + e.getMessage());
            }
            return;
        }
        if (req == REQ_HKP) {
            runTask(() -> {
                File local = copyToCache(uri, "incoming.hkp", HaruKazeClient.MAX_HKP_BYTES);
                HaruKazeClient.LocalHkpInfo info = HaruKazeClient.inspectLocalHkp(
                        local, fileName(uri.getPath()));
                log("本地 HKP 预检通过：" + info.id + " v" + info.version + " · " + info.kind);
                AuthKey.Key key = loadKey();
                try {
                    HaruKazeClient.InstallResult res = HaruKazeClient.pushHkp(
                            host(), HaruKazeClient.DEFAULT_PORT, local,
                            fileName(uri.getPath()), true, signer(key), null, this::log);
                    log("安装结果：" + (res.installed ? "成功" : "仅暂存") + " · " + res.detail);
                } finally {
                    key.destroy();
                }
            });
            return;
        }
        if (req == REQ_PULL) {
            pendingPullUri = uri;
            String path = remotePathEdit.getText().toString().trim();
            runWithKey(key -> {
                try (OutputStream out = getContentResolver().openOutputStream(pendingPullUri)) {
                    if (out == null) throw new IOException("无法写入选定文件");
                    HaruKazeClient.FileResult res = HaruKazeClient.fetchFile(
                            host(), HaruKazeClient.DEFAULT_PORT, path, out, signer(key), null, this::log);
                    log("取回完成：" + res.path + " · " + res.transferred + "/" + res.size + " B");
                }
            });
            return;
        }
        if (req == REQ_PUT) {
            String path = remotePathEdit.getText().toString().trim();
            pendingPutPath = path;
            runTask(() -> {
                File local = copyToCache(uri, "outgoing.bin", HaruKazeClient.MAX_FILE_BYTES);
                AuthKey.Key key = loadKey();
                try {
                    HaruKazeClient.FileResult res = HaruKazeClient.putFile(
                            host(), HaruKazeClient.DEFAULT_PORT, pendingPutPath, local,
                            signer(key), null, this::log);
                    log("发送完成：" + res.path + " · " + res.transferred + " B");
                } finally {
                    key.destroy();
                }
            });
        }
    }

    private AuthKey.Key loadKey() throws IOException {
        String value = prefs.getString("keyUri", null);
        if (TextUtils.isEmpty(value)) throw new IOException("请先导入无口令 OpenSSH Ed25519 私钥");
        byte[] pem = readUri(Uri.parse(value), 32 * 1024);
        try {
            return AuthKey.parsePrivateKey(pem);
        } finally {
            Arrays.fill(pem, (byte) 0);
        }
    }

    private HaruKazeClient.Signer signer(AuthKey.Key key) throws IOException {
        String pubText = pubEdit.getText().toString().trim();
        if (TextUtils.isEmpty(pubText)) pubText = AuthKey.DEFAULT_PUBLIC_B64;
        byte[] verifier = AuthKey.parseVerifierPublic(pubText);
        if (!Arrays.equals(verifier, key.publicKey())) {
            throw new IOException("私钥与车机公钥不匹配（请确认私钥与授权公钥）");
        }
        return message -> HkEd25519.signHkd(message, key.seed(), verifier);
    }

    private byte[] readUri(Uri uri, int max) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[4096];
        try (InputStream in = resolver().openInputStream(uri)) {
            if (in == null) throw new IOException("无法读取选定文件");
            int n;
            while ((n = in.read(buf)) > 0) {
                if (out.size() + n > max) throw new IOException("文件超过 " + max + " B 限制");
                out.write(buf, 0, n);
            }
        }
        return out.toByteArray();
    }

    private File copyToCache(Uri uri, String name, long max) throws IOException {
        File out = new File(getCacheDir(), name);
        try (InputStream in = resolver().openInputStream(uri);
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

    private ContentResolver resolver() {
        return getContentResolver();
    }

    private interface KeyTask {
        void run(AuthKey.Key key) throws Exception;
    }

    private void runWithKey(KeyTask task) {
        runTask(() -> {
            AuthKey.Key key = loadKey();
            try {
                task.run(key);
            } finally {
                key.destroy();
            }
        });
    }

    private interface Task {
        void run() throws Exception;
    }

    private void runTask(Task task) {
        new Thread(() -> {
            try {
                task.run();
            } catch (Exception e) {
                log("✗ " + (e.getMessage() == null ? e.toString() : e.getMessage()));
            }
        }, "harulink-task").start();
    }

    private void status(String text) {
        main.post(() -> statusText.setText("状态：" + text));
    }

    private void log(String line) {
        main.post(() -> {
            String old = logText.getText().toString();
            if (old.length() > 12000) old = old.substring(old.length() - 12000);
            logText.setText(old + line + "\n");
        });
    }

    private void toast(String msg) {
        main.post(() -> Toast.makeText(this, msg, Toast.LENGTH_LONG).show());
    }

    @Override
    public void onRequestPermissionsResult(int req, String[] permissions, int[] grants) {
        super.onRequestPermissionsResult(req, permissions, grants);
        if (access != null && req == P2pAccess.REQ_PERM) {
            access.onRequestPermissionsResult(req, permissions, grants);
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (access != null) access.onResume();
        if (p2p != null) p2p.refreshGroup();
    }

    @Override
    protected void onDestroy() {
        if (p2p != null) p2p.close();
        if (access != null) access.close();
        super.onDestroy();
    }
}
