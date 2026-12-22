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

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.List;

/** HaruLink public debug client: Wi-Fi Direct + HaruKaze HKTP/1 on TCP 10088. */
public final class MainActivity extends Activity {
    private static final int REQ_KEY = 1;
    private static final int REQ_HKP = 2;
    private static final int REQ_PUBKEY = 3;

    private final Handler main = new Handler(Looper.getMainLooper());
    private SharedPreferences prefs;
    private P2pAccess access;
    private CarP2p p2p;
    private List<WifiP2pDevice> peers;
    private WifiP2pDevice selectedPeer;

    private volatile boolean p2pConnected;
    private volatile String connectedPeerMac;
    private volatile String groupOwner;

    private EditText hostEdit;
    private EditText appIdEdit;
    private TextView statusText;
    private TextView keyStatusText;
    private TextView logText;
    private LinearLayout peersBox;
    private Button scanButton;
    private Button disconnectButton;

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
                            String go = info.groupOwnerAddress == null
                                    ? null : info.groupOwnerAddress.getHostAddress();
                            boolean sameGroup = p2pConnected && groupOwner != null && groupOwner.equals(go);
                            p2pConnected = true;
                            groupOwner = go;
                            if (group != null && group.getOwner() != null) {
                                connectedPeerMac = group.getOwner().deviceAddress;
                            }
                            status(sameGroup ? "Wi-Fi Direct：组主 " + go + "（已连接）"
                                    : "Wi-Fi Direct：已建组，组主 " + go);
                            if (go != null && !go.isEmpty()) {
                                hostEdit.setText(go);
                                prefs.edit().putString("host", go).apply();
                                log("组主地址：" + go + "（已填入车机地址）");
                            }
                        } else {
                            p2pConnected = false;
                            connectedPeerMac = null;
                            groupOwner = null;
                            status("Wi-Fi Direct：未建组");
                        }
                        updateP2pButtons();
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

        hostEdit = edit(root, "车机地址", prefs.getString("host", "192.168.0.1"), "扫描建组后自动填写");
        appIdEdit = edit(root, "应用 ID（卸载用）", prefs.getString("appId", ""), "例如 koharu");

        LinearLayout p2pRow = row();
        scanButton = button("扫描车辆", v -> access.run(() -> {
            if (p2p == null) return;
            if (p2p.isScanning()) {
                p2p.stopScan();
                log("已停止扫描");
            } else {
                p2p.scan();
            }
            updateP2pButtons();
        }));
        disconnectButton = button("断开 P2P", v -> {
            if (p2p == null) return;
            if (p2p.isConnecting()) {
                p2p.stopConnect();
                log("已停止连接");
            } else {
                p2p.disconnect();
                log("已断开 Wi-Fi Direct");
            }
            p2pConnected = false;
            connectedPeerMac = null;
            groupOwner = null;
            selectedPeer = null;
            updateP2pButtons();
        });
        p2pRow.addView(scanButton);
        p2pRow.addView(disconnectButton);
        root.addView(p2pRow);

        peersBox = new LinearLayout(this);
        peersBox.setOrientation(LinearLayout.VERTICAL);
        root.addView(fullWidth(peersBox));

        LinearLayout keyRow = row();
        keyRow.addView(button("导入公钥", v -> openFile(REQ_PUBKEY)));
        keyRow.addView(button("导入私钥", v -> openFile(REQ_KEY)));
        keyRow.addView(button("恢复默认", v -> {
            AuthStore.clear(this);
            refreshKeyStatus();
            log("✓ 已恢复内置公版默认密钥");
        }));
        root.addView(keyRow);

        keyStatusText = new TextView(this);
        keyStatusText.setTextSize(12);
        keyStatusText.setTextColor(Color.rgb(27, 94, 32));
        root.addView(fullWidth(keyStatusText));
        refreshKeyStatus();

        LinearLayout linkRow = row();
        linkRow.addView(button("查询状态", v -> runWithKey(key -> {
            HaruKazeClient.Status st = HaruKazeClient.queryStatus(
                    host(), HaruKazeClient.DEFAULT_PORT, AuthStore.signer(this, key), this::log);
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
                    host(), HaruKazeClient.DEFAULT_PORT, id, AuthStore.signer(this, key), this::log);
            log("卸载返回：" + result);
        })));
        root.addView(hkpRow);

        root.addView(fullWidth(button("文件管理（10088）", v -> {
            String host;
            try {
                host = host();
            } catch (RuntimeException e) {
                toast(e.getMessage());
                return;
            }
            Intent intent = new Intent(this, FileManagerActivity.class);
            intent.putExtra("host", host);
            startActivity(intent);
        })));

        TextView helper = new TextView(this);
        helper.setText("仅使用 HaruKaze 预留 10088 端口。未导入自定义密钥时自动使用内置「公版默认密钥」开箱即连；"
                + "也可导入自定义 Ed25519 公钥/私钥覆盖，并随时点击「恢复默认」切回。"
                + "文件管理默认打开 " + HaruKazeClient.HARUKAZE_ROOT_ABS + "，支持绝对路径。");
        helper.setTextSize(12);
        helper.setTextColor(Color.rgb(90, 90, 90));
        helper.setPadding(0, dp(6), 0, dp(8));
        root.addView(fullWidth(helper));

        logText = new TextView(this);
        logText.setTextSize(12);
        logText.setTextIsSelectable(true);
        logText.setBackgroundColor(Color.rgb(245, 245, 245));
        logText.setPadding(dp(8), dp(8), dp(8), dp(8));
        log("HaruLink 1.2.2 · 仅 10088；内置公版默认密钥，支持自定义密钥覆盖。");
        log("步骤：扫描车辆 → 连接车机 → 直接查询/安装/文件管理（或导入自定义密钥）。");
        root.addView(fullWidth(logText));
        updateP2pButtons();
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
        if (host.isEmpty()) throw new IllegalArgumentException("请扫描车辆或填写车机地址");
        return host;
    }

    private void showPeers(List<WifiP2pDevice> devices) {
        peers = devices == null ? new ArrayList<>() : new ArrayList<>(devices);
        Collections.sort(peers, (a, b) -> {
            boolean ac = CarP2p.isCarName(a.deviceName);
            boolean bc = CarP2p.isCarName(b.deviceName);
            if (ac != bc) return ac ? -1 : 1;
            return String.valueOf(a.deviceName).compareTo(String.valueOf(b.deviceName));
        });
        peersBox.removeAllViews();
        if (peers.isEmpty()) {
            TextView empty = new TextView(this);
            empty.setText("未发现设备；仪表需处于 OTA Update 窗口。");
            empty.setTextSize(12);
            peersBox.addView(fullWidth(empty));
            return;
        }
        for (WifiP2pDevice d : peers) {
            final boolean isCar = CarP2p.isCarName(d.deviceName);
            final boolean connectedThis = p2pConnected && d.deviceAddress != null
                    && d.deviceAddress.equalsIgnoreCase(connectedPeerMac);
            final boolean connectingThis = p2p != null && p2p.isConnecting()
                    && d == selectedPeer && !connectedThis;
            String name = d.deviceName == null ? "未命名设备" : d.deviceName;
            String state = connectedThis ? "✔ 已连接" : connectingThis ? "连接中…"
                    : isCar ? "车辆" : "设备";
            Button b = new Button(this);
            b.setText(name + " · " + state + "\n" + d.deviceAddress);
            b.setGravity(Gravity.CENTER);
            b.setOnClickListener(v -> {
                if (p2p == null || access == null) return;
                if (connectedThis) {
                    p2p.disconnect();
                    p2pConnected = false;
                    connectedPeerMac = null;
                    groupOwner = null;
                    selectedPeer = null;
                } else if (connectingThis) {
                    p2p.stopConnect();
                } else {
                    selectedPeer = d;
                    access.run(() -> p2p.connect(d));
                }
                updateP2pButtons();
            });
            peersBox.addView(fullWidth(b));
        }
    }

    private void updateP2pButtons() {
        main.post(() -> {
            if (scanButton == null) return;
            boolean scanning = p2p != null && p2p.isScanning();
            boolean connecting = p2p != null && p2p.isConnecting();
            scanButton.setText(scanning ? "停止扫描" : "扫描车辆");
            disconnectButton.setText(connecting ? "停止连接" : "断开 P2P");
            disconnectButton.setEnabled(scanning || connecting || p2pConnected);
        });
    }

    private void refreshKeyStatus() {
        if (keyStatusText == null) return;
        if (AuthStore.isUsingDefaultKey(this)) {
            keyStatusText.setText("当前密钥：公版默认密钥（开箱即连）");
            return;
        }
        String pub = AuthStore.hasPublicKey(this) ? "已导入公钥" : "默认公钥";
        String priv = AuthStore.hasPrivateKey(this) ? "已导入私钥" : "未导入私钥";
        keyStatusText.setText("当前密钥：自定义密钥（" + pub + " · " + priv + "）");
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
        if (req == REQ_KEY || req == REQ_PUBKEY) {
            final boolean isPublic = req == REQ_PUBKEY;
            try {
                getContentResolver().takePersistableUriPermission(
                        uri, Intent.FLAG_GRANT_READ_URI_PERMISSION);
            } catch (Exception e) {
                toast("无法获得文件访问权限：" + e.getMessage());
                return;
            }
            runTask(() -> {
                if (isPublic) AuthStore.savePublicKeyUri(this, uri);
                else AuthStore.saveKeyUri(this, uri);
                main.post(this::refreshKeyStatus);
                log(isPublic ? "✓ 已保存公钥引用（不使用未导入文件的内容显示）"
                        : "✓ 已保存 Ed25519 私钥引用（内容不复制到公开工程）");
            });
            return;
        }
        if (req == REQ_HKP) {
            runTask(() -> {
                File local = copyToCache(uri, "incoming.hkp", HaruKazeClient.MAX_HKP_BYTES);
                HaruKazeClient.LocalHkpInfo info = HaruKazeClient.inspectLocalHkp(
                        local, fileName(uri.getPath()));
                log("本地 HKP 预检通过：" + info.id + " v" + info.version + " · " + info.kind);
                AuthKey.Key key = AuthStore.load(this);
                try {
                    HaruKazeClient.InstallResult res = HaruKazeClient.pushHkp(
                            host(), HaruKazeClient.DEFAULT_PORT, local,
                            fileName(uri.getPath()), true, AuthStore.signer(this, key), null, this::log);
                    log("安装结果：" + (res.installed ? "成功" : "仅暂存") + " · " + res.detail);
                } finally {
                    key.destroy();
                }
            });
        }
    }

    private static String fileName(String path) {
        if (path == null) return "file";
        int slash = path.lastIndexOf('/');
        return slash >= 0 ? path.substring(slash + 1) : path;
    }

    private File copyToCache(Uri uri, String name, long max) throws IOException {
        File out = new File(getCacheDir(), name);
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

    private interface KeyTask {
        void run(AuthKey.Key key) throws Exception;
    }

    private void runWithKey(KeyTask task) {
        runTask(() -> {
            AuthKey.Key key = AuthStore.load(this);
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
        updateP2pButtons();
    }

    @Override
    protected void onDestroy() {
        if (p2p != null) p2p.close();
        if (access != null) access.close();
        super.onDestroy();
    }
}
