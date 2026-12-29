package io.harukaze.link;

import android.content.Intent;
import android.content.SharedPreferences;
import android.content.res.Configuration;
import android.graphics.Color;
import android.net.Uri;
import android.net.wifi.p2p.WifiP2pDevice;
import android.net.wifi.p2p.WifiP2pGroup;
import android.net.wifi.p2p.WifiP2pInfo;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.method.ScrollingMovementMethod;
import android.view.View;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import androidx.appcompat.app.AppCompatActivity;
import androidx.core.graphics.Insets;
import androidx.core.view.ViewCompat;
import androidx.core.view.WindowCompat;
import androidx.core.view.WindowInsetsCompat;
import androidx.core.view.WindowInsetsControllerCompat;

import com.google.android.material.button.MaterialButton;
import com.google.android.material.progressindicator.LinearProgressIndicator;
import com.google.android.material.textfield.TextInputEditText;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;

/** HaruLink Material You client: Wi-Fi Direct + HaruKaze HKTP/1 on TCP 10088 only. */
public final class MainActivity extends AppCompatActivity {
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
    private volatile List<HaruKazeClient.InstalledTheme> lastThemes = Collections.emptyList();

    private TextInputEditText hostEdit;
    private TextInputEditText appIdEdit;
    private TextView hostChip;
    private TextView keyChip;
    private TextView versionText;
    private TextView statusText;
    private TextView storageText;
    private LinearProgressIndicator storageBar;
    private TextView keyStatusText;
    private TextView logText;
    private TextView p2pStatusText;
    private LinearLayout peersBox;
    private List<WifiP2pDevice> lastPeers;
    private MaterialButton scanButton;
    private MaterialButton disconnectButton;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        applyEdgeToEdgeWindow();
        setContentView(R.layout.activity_main);
        applyInsets(findViewById(R.id.root_harulink));

        prefs = getSharedPreferences("harulink", MODE_PRIVATE);
        access = new P2pAccess(this, this::log);

        hostEdit = findViewById(R.id.et_host);
        appIdEdit = findViewById(R.id.et_app_id);
        hostChip = findViewById(R.id.tv_host_chip);
        keyChip = findViewById(R.id.tv_key_chip);
        versionText = findViewById(R.id.tv_version);
        statusText = findViewById(R.id.tv_status);
        storageText = findViewById(R.id.tv_storage);
        storageBar = findViewById(R.id.pb_storage);
        keyStatusText = findViewById(R.id.tv_key_status);
        logText = findViewById(R.id.tv_log);
        p2pStatusText = findViewById(R.id.tv_p2p_status);
        peersBox = findViewById(R.id.box_peers);
        scanButton = findViewById(R.id.btn_scan);
        disconnectButton = findViewById(R.id.btn_disconnect);

        logText.setMovementMethod(new ScrollingMovementMethod());
        hostEdit.setText(prefs.getString("host", "192.168.0.1"));
        appIdEdit.setText(prefs.getString("appId", ""));
        hostChip.setText(prefs.getString("host", "192.168.0.1"));

        findViewById(R.id.btn_clear_log).setOnClickListener(v -> logText.setText(""));
        findViewById(R.id.btn_refresh).setOnClickListener(v -> queryStatusNow());
        scanButton.setOnClickListener(v -> access.run(() -> {
            if (p2p == null) return;
            if (p2p.isScanning()) {
                p2p.stopScan();
                setP2pStatus("已停止扫描");
                log("已停止扫描");
            } else {
                setP2pStatus("扫描中，等待仪表发现结果…");
                p2p.scan();
            }
            updateP2pButtons();
        }));
        disconnectButton.setOnClickListener(v -> {
            if (p2p == null) return;
            if (p2p.isConnecting()) {
                p2p.stopConnect();
                setP2pStatus("已停止连接，可重新扫描后再连");
                log("已停止连接");
            } else {
                p2p.disconnect();
                setP2pStatus("已请求断开 P2P 组");
                log("已断开 Wi-Fi Direct");
            }
            p2pConnected = false;
            connectedPeerMac = null;
            groupOwner = null;
            selectedPeer = null;
            updateP2pButtons();
            showPeers(lastPeers);
        });

        findViewById(R.id.btn_import_pub).setOnClickListener(v -> openFile(REQ_PUBKEY));
        findViewById(R.id.btn_import_priv).setOnClickListener(v -> openFile(REQ_KEY));
        findViewById(R.id.btn_reset_key).setOnClickListener(v -> {
            AuthStore.clear(this);
            refreshKeyStatus();
            log("✓ 已恢复内置公版默认密钥");
        });

        findViewById(R.id.btn_install_hkp).setOnClickListener(v -> openFile(REQ_HKP));
        findViewById(R.id.btn_uninstall).setOnClickListener(v -> runWithKey(key -> {
            String id = textOf(appIdEdit);
            prefs.edit().putString("appId", id).apply();
            boolean isTheme = id.indexOf('.') >= 0;
            if (!isTheme) {
                for (HaruKazeClient.InstalledTheme t : lastThemes) {
                    if (t.id.equals(id)) {
                        isTheme = true;
                        break;
                    }
                }
            }
            String result = isTheme
                    ? HaruKazeClient.uninstallTheme(
                            host(), HaruKazeClient.DEFAULT_PORT, id, AuthStore.signer(this, key), this::log)
                    : HaruKazeClient.uninstallApp(
                            host(), HaruKazeClient.DEFAULT_PORT, id, AuthStore.signer(this, key), this::log);
            log("卸载返回：" + result);
        }));
        findViewById(R.id.btn_file_manager).setOnClickListener(v -> {
            String h;
            try {
                h = host();
            } catch (RuntimeException e) {
                toast(e.getMessage());
                return;
            }
            Intent intent = new Intent(this, FileManagerActivity.class);
            intent.putExtra("host", h);
            startActivity(intent);
        });

        refreshKeyStatus();
        log("HaruLink 1.8 · 仅 10088 公开通道；支持应用/运行时/系统主题管理。");
        updateP2pButtons();

        try {
            p2p = new CarP2p(this, main, new CarP2p.Listener() {
                @Override public void onLine(String line) {
                    log(line);
                    if (!p2pConnected && (line.contains("缺少权限") || line.contains("扫描结束")
                            || line.contains("扫描失败") || line.contains("通道已断开"))) {
                        setP2pStatus(line);
                    }
                }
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
                            status(sameGroup ? "已连接 · 组主 " + go : "已建组 · 组主 " + go);
                            if (go != null && !go.isEmpty()) {
                                hostEdit.setText(go);
                                hostChip.setText(go);
                                prefs.edit().putString("host", go).apply();
                                if (!sameGroup) log("组主地址：" + go);
                            }
                        } else {
                            p2pConnected = false;
                            connectedPeerMac = null;
                            groupOwner = null;
                            status("未建组");
                        }
                        updateP2pButtons();
                        showPeers(lastPeers);
                    });
                }
            });
            p2p.refreshGroup();
        } catch (RuntimeException e) {
            log("Wi-Fi Direct 初始化失败：" + e.getMessage());
        }
    }

    private void applyEdgeToEdgeWindow() {
        WindowCompat.setDecorFitsSystemWindows(getWindow(), false);
        getWindow().setStatusBarColor(Color.TRANSPARENT);
        getWindow().setNavigationBarColor(Color.TRANSPARENT);
        if (Build.VERSION.SDK_INT >= 29) {
            getWindow().setNavigationBarContrastEnforced(false);
        }
        boolean night = (getResources().getConfiguration().uiMode
                & Configuration.UI_MODE_NIGHT_MASK) == Configuration.UI_MODE_NIGHT_YES;
        WindowInsetsControllerCompat c = WindowCompat.getInsetsController(
                getWindow(), getWindow().getDecorView());
        c.setAppearanceLightStatusBars(!night);
        c.setAppearanceLightNavigationBars(!night);
    }

    private void applyInsets(View root) {
        final int top = root.getPaddingTop();
        final int bottom = root.getPaddingBottom();
        ViewCompat.setOnApplyWindowInsetsListener(root, (v, insets) -> {
            Insets bars = insets.getInsets(WindowInsetsCompat.Type.systemBars()
                    | WindowInsetsCompat.Type.displayCutout());
            v.setPadding(v.getPaddingLeft(), top + bars.top,
                    v.getPaddingRight(), bottom + bars.bottom);
            return insets;
        });
        ViewCompat.requestApplyInsets(root);
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        applyEdgeToEdgeWindow();
    }

    private void queryStatusNow() {
        runWithKey(key -> {
            String h = host();
            HaruKazeClient.Status st = HaruKazeClient.queryStatus(
                    h, HaruKazeClient.DEFAULT_PORT, AuthStore.signer(this, key), this::log);
            lastThemes = new ArrayList<>(st.themes);
            main.post(() -> {
                hostChip.setText(h);
                versionText.setText(!st.runtimeVersion.isEmpty()
                        ? ("Runtime v" + st.runtimeVersion)
                        : ("HKTP v" + st.version));
                statusText.setText("状态：已查询 · 当前主题 " + st.activeTheme);
                if (st.totalBytes > 0) {
                    int pct = (int) Math.min(100, (st.usedBytes * 100L) / st.totalBytes);
                    storageBar.setProgress(pct);
                    storageText.setText(String.format(Locale.ROOT,
                            "存储 %.1f / %.1f MiB（可用 %.1f MiB）",
                            st.usedBytes / 1048576.0, st.totalBytes / 1048576.0,
                            st.availBytes / 1048576.0));
                } else {
                    storageText.setText("可用 " + st.availBytes + " B");
                }
            });
            String verSummary = !st.runtimeVersion.isEmpty()
                    ? ("Runtime v" + st.runtimeVersion + " · HKTP/1 v" + st.version)
                    : ("HKTP/1 v" + st.version + "（未上报 Runtime 版本）");
            log(verSummary + " · 端口 " + st.port + " · 应用 " + st.apps.size()
                    + " · 主题 " + st.themes.size() + "（当前 " + st.activeTheme + "）"
                    + " · 收件箱 " + st.inboxFiles.size());
            for (HaruKazeClient.InstalledApp a : st.apps) {
                log("  [应用] " + a.id + " v" + a.version + " · " + a.name);
            }
            for (HaruKazeClient.InstalledTheme t : st.themes) {
                StringBuilder mods = new StringBuilder();
                if (t.hasHome) mods.append("主页");
                if (t.hasWallpaper) mods.append(mods.length() > 0 ? "/壁纸" : "壁纸");
                if (t.hasBootAnim) mods.append(mods.length() > 0 ? "/开机" : "开机");
                if (t.hasShutdownAnim) mods.append(mods.length() > 0 ? "/关机" : "关机");
                String activeMark = t.id.equals(st.activeTheme) ? " ★启用" : "";
                log("  [主题] " + t.id + " v" + t.version + " · " + t.name
                        + (mods.length() > 0 ? (" [" + mods + "]") : "") + activeMark);
            }
        });
    }

    private String textOf(TextInputEditText et) {
        return et == null || et.getText() == null ? "" : et.getText().toString().trim();
    }

    private String host() {
        String h = textOf(hostEdit);
        if (h.isEmpty()) throw new IllegalArgumentException("请扫描车辆或填写车机地址");
        hostChip.setText(h);
        return h;
    }

    /** 参考 SpeedHunter Wi-Fi Direct 列表：设备名 / MAC / 状态 + 连接按钮，整行可点。 */
    private void showPeers(List<WifiP2pDevice> devices) {
        lastPeers = devices == null ? new ArrayList<>() : new ArrayList<>(devices);
        peers = new ArrayList<>(lastPeers);
        Collections.sort(peers, (a, b) -> {
            boolean ac = CarP2p.isCarName(a.deviceName);
            boolean bc = CarP2p.isCarName(b.deviceName);
            if (ac != bc) return ac ? -1 : 1;
            return String.valueOf(a.deviceName).compareTo(String.valueOf(b.deviceName));
        });
        peersBox.removeAllViews();
        boolean scanning = p2p != null && p2p.isScanning();
        boolean connecting = p2p != null && p2p.isConnecting();
        if (peers.isEmpty()) {
            selectedPeer = null;
            setP2pStatus(connecting ? "正在连接仪表，请稍候…（可点「停止连接」取消）"
                    : p2pConnected ? "已建组 · 周围未列出其他设备"
                    : scanning ? "扫描中，等待仪表发现结果…"
                    : "尚未扫描设备；确认仪表处于 OTA Update 窗口。");
            updateP2pButtons();
            return;
        }
        // 重绘时保留用户选过的设备；目标消失则优先预选车辆
        boolean stillThere = false;
        if (selectedPeer != null && selectedPeer.deviceAddress != null) {
            for (WifiP2pDevice d : peers) {
                if (selectedPeer.deviceAddress.equalsIgnoreCase(d.deviceAddress)) {
                    stillThere = true;
                    break;
                }
            }
        }
        if (!stillThere) {
            selectedPeer = null;
            for (WifiP2pDevice d : peers) {
                if (CarP2p.isCarName(d.deviceName)) {
                    selectedPeer = d;
                    break;
                }
            }
            if (selectedPeer == null) selectedPeer = peers.get(0);
        }
        final WifiP2pDevice target = selectedPeer;
        for (final WifiP2pDevice d : peers) {
            final boolean isCar = CarP2p.isCarName(d.deviceName);
            final boolean connectedThis = p2pConnected && d.deviceAddress != null
                    && d.deviceAddress.equalsIgnoreCase(connectedPeerMac);
            final boolean connectingThis = connecting && d == target && !connectedThis;
            View row = getLayoutInflater().inflate(R.layout.view_peer_row, peersBox, false);
            ((TextView) row.findViewById(R.id.peer_name)).setText(
                    d.deviceName == null ? "(无名设备)" : d.deviceName);
            ((TextView) row.findViewById(R.id.peer_mac)).setText(
                    d.deviceAddress == null ? "MAC 未知" : d.deviceAddress);
            ((TextView) row.findViewById(R.id.peer_state)).setText(
                    connectedThis ? "已连接"
                            : connectingThis ? "连接中…"
                            : isCar ? "仪表设备 · 优先连接" : "可用");
            MaterialButton btn = row.findViewById(R.id.peer_connect);
            btn.setText(connectedThis ? "断开" : connectingThis ? "停止连接"
                    : d == target ? "连接" : "选择");
            View.OnClickListener act = v -> {
                if (p2p == null || access == null) return;
                if (connectedThis) {
                    p2p.disconnect();
                    p2pConnected = false;
                    connectedPeerMac = null;
                    groupOwner = null;
                    selectedPeer = null;
                    setP2pStatus("已请求断开 P2P 组");
                    main.postDelayed(() -> showPeers(lastPeers), 400);
                } else if (connectingThis) {
                    p2p.stopConnect();
                    setP2pStatus("已停止连接，可重新扫描后再连");
                } else {
                    selectedPeer = d;
                    access.run(() -> {
                        p2p.connect(d);
                        setP2pStatus("已请求连接 "
                                + (d.deviceName == null ? d.deviceAddress : d.deviceName)
                                + "，等待系统建组…（可点「停止连接」取消）");
                    });
                    main.postDelayed(MainActivity.this::updateP2pButtons, 300);
                }
                updateP2pButtons();
            };
            row.setOnClickListener(act);
            btn.setOnClickListener(act);
            peersBox.addView(row);
        }
        setP2pStatus("发现 " + peers.size() + " 台，已选 "
                + (target.deviceName == null ? target.deviceAddress : target.deviceName));
        updateP2pButtons();
    }

    private void setP2pStatus(String text) {
        main.post(() -> {
            if (p2pStatusText != null) p2pStatusText.setText(text);
        });
    }

    private void updateP2pButtons() {
        main.post(() -> {
            if (scanButton == null) return;
            boolean scanning = p2p != null && p2p.isScanning();
            boolean connecting = p2p != null && p2p.isConnecting();
            scanButton.setText(scanning ? "停止扫描" : "扫描车辆");
            scanButton.setIconResource(scanning ? R.drawable.ic_clear : R.drawable.ic_search);
            disconnectButton.setText(connecting ? "停止连接" : "断开 P2P");
            disconnectButton.setEnabled(scanning || connecting || p2pConnected);
        });
    }

    private void refreshKeyStatus() {
        if (AuthStore.isUsingDefaultKey(this)) {
            keyChip.setText("公版默认");
            keyStatusText.setText("当前密钥：公版默认密钥（开箱即连）");
            return;
        }
        keyChip.setText("自定义密钥");
        String pub = AuthStore.hasPublicKey(this) ? "已导入公钥" : "默认公钥";
        String priv = AuthStore.hasPrivateKey(this) ? "已导入私钥" : "未导入私钥";
        keyStatusText.setText("当前密钥：自定义（" + pub + " · " + priv + "）");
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
            } catch (Exception ignored) { }
            runTask(() -> {
                if (isPublic) AuthStore.savePublicKeyUri(this, uri);
                else AuthStore.saveKeyUri(this, uri);
                main.post(this::refreshKeyStatus);
                log(isPublic ? "✓ 已导入自定义公钥" : "✓ 已导入自定义 Ed25519 私钥");
            });
            return;
        }
        if (req == REQ_HKP) {
            runTask(() -> {
                File local = copyToCache(uri, "incoming.hkp", HaruKazeClient.MAX_HKP_BYTES);
                HaruKazeClient.LocalHkpInfo info = HaruKazeClient.inspectLocalHkp(
                        local, fileName(uri.getPath()));
                log("预检通过：" + info.id + " v" + info.version + " · " + info.kind);
                AuthKey.Key key = AuthStore.load(this);
                try {
                    HaruKazeClient.InstallResult res = HaruKazeClient.pushHkp(
                            host(), HaruKazeClient.DEFAULT_PORT, local,
                            fileName(uri.getPath()), true, AuthStore.signer(this, key), null, this::log);
                    log("安装结果：" + (res.installed ? "成功" : "已暂存") + " · " + res.detail);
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

    private interface KeyTask { void run(AuthKey.Key key) throws Exception; }
    private interface Task { void run() throws Exception; }

    private void runWithKey(KeyTask task) {
        runTask(() -> {
            AuthKey.Key key = AuthStore.load(this);
            try { task.run(key); } finally { key.destroy(); }
        });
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
