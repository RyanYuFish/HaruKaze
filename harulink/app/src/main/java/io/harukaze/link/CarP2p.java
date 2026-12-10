package io.harukaze.link;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.net.wifi.WpsInfo;
import android.net.wifi.p2p.WifiP2pConfig;
import android.net.wifi.p2p.WifiP2pDevice;
import android.net.wifi.p2p.WifiP2pGroup;
import android.net.wifi.p2p.WifiP2pInfo;
import android.net.wifi.p2p.WifiP2pManager;
import android.os.Build;
import android.os.Handler;

import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;

/** Public Android P2P APIs only. No remembered MAC, persistent group ID or guessed GO. */
public final class CarP2p implements AutoCloseable {
    public interface Listener {
        void onLine(String line);
        void onPeers(List<WifiP2pDevice> peers);
        void onGroup(WifiP2pInfo info, WifiP2pGroup group);
    }

    private final Context context;
    private final Handler main;
    private final Listener listener;
    private final WifiP2pManager manager;
    private final WifiP2pManager.Channel channel;
    private boolean closed;
    private boolean scanning;
    private boolean connecting;
    private int rounds;
    private int discoveryFailures;
    private boolean peersRequestPending;
    private long scanGeneration;
    // v2.4：意外断组自动重连（beacon-miss 链路抖动）；手动断开/关页不重连。
    private WifiP2pDevice lastTarget;
    private boolean wasConnected;
    private boolean userDisconnect = true;
    private int reconnectAttempts;
    private static final long[] RECONNECT_DELAYS = {12000, 30000, 60000};
    private final Runnable reconnectTick = this::attemptReconnect;
    /** 暴露连接态给 UI，避免在连接进行中把设备列表回退成「未扫描到设备」。 */
    public boolean isConnecting() {
        return connecting;
    }
    public boolean isScanning() { return scanning; }

    /** v2.12：对应界面「停止扫描」。 */
    public void stopScan() {
        if (closed) return;
        stopDiscovery();
        listener.onLine("P2P 扫描已停止。");
    }

    /** v2.12：取消进行中的建连，不拆已建好的组（对应界面「停止连接」）。 */
    public void stopConnect() {
        if (closed) return;
        connecting = false;
        userDisconnect = true;
        main.removeCallbacks(connectTimeout);
        main.removeCallbacks(reconnectTick);
        try { manager.cancelConnect(channel, action("取消连接请求")); } catch (RuntimeException ignored) { }
        listener.onLine("已请求停止 P2P 连接；可重新扫描后再连。");
        requestPeers();
    }

    private final Runnable retry = this::discoverRound;
    private final Runnable poll = new Runnable() {
        @Override public void run() {
            if (closed || !scanning) return;
            requestPeers();
            main.postDelayed(this, 2000);
        }
    };
    private final Runnable scanTimeout = this::onScanTimeout;
    private void onScanTimeout() {
        if (closed || !scanning) return;
        stopDiscovery();
        listener.onLine("P2P 扫描结束（40 秒）；未发现设备时检查仪表 OTA Update、手机定位与 WLAN 状态。");
        requestPeers();
    }
    private final Runnable connectTimeout = this::onConnectTimeout;
    private void onConnectTimeout() {
        if (!closed && connecting) {
            connecting = false;
            manager.cancelConnect(channel, action("取消超时连接"));
            // v2.3：半协商状态会卡住后续 connect（点连接没反应）——超时顺手拆组清干净。
            try { manager.removeGroup(channel, action("清理半开的 P2P 组")); } catch (RuntimeException ignored) { }
            listener.onLine("P2P 连接超时（已清理半开状态）；请重新点设备行连接。");
            requestPeers();        // 刷新设备列表，便于重新点连接
        }
    }
    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override public void onReceive(Context c, Intent intent) {
            // Query framework state instead of trusting broadcast extras.
            if (closed) return;
            String a = intent.getAction();
            try {
                if (WifiP2pManager.WIFI_P2P_PEERS_CHANGED_ACTION.equals(a)) requestPeers();
                if (WifiP2pManager.WIFI_P2P_CONNECTION_CHANGED_ACTION.equals(a)) refreshGroup();
                if (WifiP2pManager.WIFI_P2P_STATE_CHANGED_ACTION.equals(a)) {
                    if (intent.getIntExtra(WifiP2pManager.EXTRA_WIFI_STATE, -1)
                            == WifiP2pManager.WIFI_P2P_STATE_DISABLED) {
                        stopScanning();
                        listener.onLine("P2P 扫描失败：系统 Wi-Fi Direct 当前不可用，请开启 WLAN 后再扫描。");
                    }
                }
            } catch (SecurityException e) {
                listener.onLine("P2P 权限被撤销：" + e.getMessage());
                stopDiscovery();
            }
        }
    };

    public CarP2p(Context context, Handler main, Listener listener) {
        this.context = context;
        this.main = main;
        this.listener = listener;
        manager = (WifiP2pManager) context.getSystemService(Context.WIFI_P2P_SERVICE);
        if (manager == null) throw new IllegalStateException("手机不支持 Wi-Fi Direct");
        channel = manager.initialize(context, main.getLooper(), () -> {
            if (!closed) {
                stopDiscovery();
                connecting = false;
                listener.onLine("P2P 系统通道已断开，请退出 OTA 页面后重新进入。");
            }
        });
        if (channel == null) throw new IllegalStateException("无法初始化 P2P 系统通道");
        IntentFilter f = new IntentFilter();
        f.addAction(WifiP2pManager.WIFI_P2P_STATE_CHANGED_ACTION);
        f.addAction(WifiP2pManager.WIFI_P2P_PEERS_CHANGED_ACTION);
        f.addAction(WifiP2pManager.WIFI_P2P_CONNECTION_CHANGED_ACTION);
        if (Build.VERSION.SDK_INT >= 33) context.registerReceiver(receiver, f, Context.RECEIVER_EXPORTED);
        else context.registerReceiver(receiver, f);
    }

    public void scan() {
        if (closed || connecting) return;
        if (scanning) {
            listener.onLine("P2P 扫描正在进行，请等待设备结果。");
            return;
        }
        // Do not enqueue stopPeerDiscovery followed immediately by discoverPeers:
        // the asynchronous stop can race the new scan and return BUSY.
        stopScanning();
        scanning = true;
        rounds = 0;
        discoveryFailures = 0;
        ++scanGeneration;
        main.postDelayed(scanTimeout, 40000);
        try { refreshGroup(); } catch (SecurityException ignored) { }
        listener.onLine("P2P 扫描开始（40 秒）；仪表 OTA Update 窗口常驻即可直接连。设备名与 AP SSID 是不同信息。");
        discoverRound();
    }

    private void discoverRound() {
        if (closed || !scanning) return;
        ++rounds;
        final long generation = scanGeneration;
        try {
            manager.discoverPeers(channel, new WifiP2pManager.ActionListener() {
                @Override public void onSuccess() {
                    if (closed || !scanning || generation != scanGeneration) return;
                    listener.onLine("系统已启动 P2P 发现；等待设备广播与列表更新。");
                    requestPeers();
                    main.removeCallbacks(poll);
                    main.postDelayed(poll, 2000);
                }
                @Override public void onFailure(int reason) {
                    if (closed || !scanning || generation != scanGeneration) return;
                    listener.onLine("P2P 扫描失败：" + reasonName(reason));
                    if ((reason == WifiP2pManager.BUSY || reason == WifiP2pManager.ERROR)
                            && ++discoveryFailures <= 3) {
                        listener.onLine("等待 2 秒后重试发现（" + discoveryFailures + "/3）");
                        main.postDelayed(retry, 2000);
                    } else stopScanning();
                }
            });
        } catch (SecurityException e) {
            stopScanning();
            listener.onLine("P2P 扫描缺少权限：" + e.getMessage());
        }
    }

    private void requestPeers() {
        if (closed || peersRequestPending) return;
        peersRequestPending = true;
        try {
        manager.requestPeers(channel, devices -> {
            peersRequestPending = false;
            if (closed) return;
            List<WifiP2pDevice> peers = new ArrayList<>(devices.getDeviceList());
            peers.sort(Comparator.comparing((WifiP2pDevice d) -> !isCarName(d.deviceName))
                    .thenComparing(d -> d.deviceAddress == null ? "" : d.deviceAddress));
            listener.onPeers(peers);
        });
        } catch (SecurityException e) {
            peersRequestPending = false;
            stopScanning();
            listener.onLine("P2P 设备列表缺少权限：" + e.getMessage());
        }
    }

    public static boolean isCarName(String name) {
        return name != null && (name.toUpperCase(java.util.Locale.ROOT).contains("ZEEHO")
                || name.toUpperCase(java.util.Locale.ROOT).contains("CFMOTO"));
    }

    public void connect(WifiP2pDevice device) {
        if (closed) return;
        if (connecting) {
            // v2.3：此前这里是静默 return——用户反复点连接毫无反馈（AE7 实车日志复现）。
            listener.onLine("P2P 连接进行中：请等待建组/超时结果，或先点「断开P2P」清掉再连。");
            return;
        }
        if (device == null || device.deviceAddress == null) {
            listener.onLine("P2P 连接目标无效：缺少设备 MAC 地址，请重新扫描。");
            return;
        }
        lastTarget = device;
        userDisconnect = false;
        reconnectAttempts = 0;
        main.removeCallbacks(reconnectTick);
        // ★ 关键修正：连接前不要 stopPeerDiscovery。
        //   stopPeerDiscovery 紧接着 connect 会让 P2P 状态机在 DISCOVERING→IDLE→CONNECTING
        //   之间抢跑，很多机型上 connect 会被丢弃 / 报 BUSY，表现为「点了连接却一直未建组」。
        //   框架在 connect 时会自动停止扫描；这里只停掉本应用的自动重试轮询即可。
        stopScanning();
        // ★ v2.3（SpeedHunter 建组流程补强）：连接前先核对现有组。
        //   手机若还挂在旧组里（上一台车/系统自动恢复的组），framework 会「接受」connect
        //   却永远等不到建组回调——必须先 removeGroup 拆旧组再连（AE7 实车日志定案）。
        try {
            manager.requestGroupInfo(channel, group -> {
                if (closed) return;
                if (group == null) { doConnect(device, 0); return; }
                if (groupContains(group, device.deviceAddress)) {
                    listener.onLine("目标设备已在当前 P2P 组内，直接刷新组状态。");
                    refreshGroup();
                    return;
                }
                listener.onLine("检测到已有 P2P 组（" + group.getNetworkName()
                        + "，不含目标设备）——先拆旧组，2 秒后再连接。");
                manager.cancelConnect(channel, null);
                manager.removeGroup(channel, new WifiP2pManager.ActionListener() {
                    @Override public void onSuccess() {
                        if (closed) return;
                        main.postDelayed(() -> doConnect(device, 0), 2000);
                    }
                    @Override public void onFailure(int reason) {
                        if (closed) return;
                        listener.onLine("拆旧组失败：" + reasonName(reason) + "；2 秒后仍尝试连接。");
                        main.postDelayed(() -> doConnect(device, 0), 2000);
                    }
                });
            });
        } catch (RuntimeException e) {
            listener.onLine("查询 P2P 组状态失败（" + e.getMessage() + "），直接尝试连接。");
            doConnect(device, 0);
        }
    }

    private static boolean groupContains(WifiP2pGroup group, String mac) {
        if (mac == null) return false;
        WifiP2pDevice owner = group.getOwner();
        if (owner != null && mac.equals(owner.deviceAddress)) return true;
        if (group.getClientList() != null) {
            for (WifiP2pDevice c : group.getClientList()) {
                if (mac.equals(c.deviceAddress)) return true;
            }
        }
        return false;
    }

    private void doConnect(final WifiP2pDevice device, final int attempt) {
        if (closed) return;
        connecting = true;
        main.removeCallbacks(connectTimeout);
        main.postDelayed(connectTimeout, 45000);
        WifiP2pConfig config = new WifiP2pConfig();
        config.deviceAddress = device.deviceAddress;
        config.groupOwnerIntent = 0;          // 手机当客户端，让仪表当组主（组主地址 192.168.0.1）
        config.wps.setup = WpsInfo.PBC;
        listener.onLine("P2P 请求连接 " + device.deviceName + " / " + device.deviceAddress
                + "（第 " + (attempt + 1) + " 次）；优先让仪表当组主。系统可能弹出配对确认。");
        try {
            manager.connect(channel, config, new WifiP2pManager.ActionListener() {
                @Override public void onSuccess() {
                    if (!closed) listener.onLine("系统已接受 P2P 连接请求，等待实际建组 / IP 回调。");
                }
                @Override public void onFailure(int reason) {
                    connecting = false;
                    main.removeCallbacks(connectTimeout);
                    if (!closed) listener.onLine("P2P 连接失败：" + reasonName(reason));
                    // 已知的 Android 抖动：BUSY / 内部错误时隔 2 秒自动重试一次
                    if (!closed && attempt < 1
                            && (reason == WifiP2pManager.BUSY || reason == WifiP2pManager.ERROR)) {
                        main.postDelayed(() -> doConnect(device, attempt + 1), 2000);
                    } else if (!closed) {
                        requestPeers();        // 刷新设备列表，便于重新点连接
                    }
                }
            });
        } catch (SecurityException e) {
            connecting = false;
            main.removeCallbacks(connectTimeout);
            if (!closed) listener.onLine("P2P 连接权限已撤销：" + e.getMessage());
        } catch (RuntimeException e) {
            connecting = false;
            main.removeCallbacks(connectTimeout);
            if (!closed) {
                listener.onLine("P2P 连接异常：" + e.getMessage());
                requestPeers();
            }
        }
    }

    public void refreshGroup() {
        if (closed) return;
        try { manager.requestConnectionInfo(channel, info -> {
            if (closed) return;
            if (info.groupFormed) {
                connecting = false;
                stopScanning();
                main.removeCallbacks(connectTimeout);
                wasConnected = true;
                reconnectAttempts = 0;
            } else if (wasConnected && !userDisconnect && lastTarget != null) {
                wasConnected = false;
                scheduleReconnect("P2P 组已断开（beacon 丢失/链路抖动的典型表现）");
            }
            try { manager.requestGroupInfo(channel, group -> {
                if (!closed) listener.onGroup(info, group);
                // 连上了：顺手刷新设备行状态（标成「已连接」），不依赖下一次扫描
                if (!closed && info.groupFormed) requestPeers();
            }); } catch (SecurityException e) {
                if (!closed) listener.onLine("P2P 组信息权限已撤销：" + e.getMessage());
            }
        }); } catch (SecurityException e) {
            if (!closed) listener.onLine("P2P 连接信息权限已撤销：" + e.getMessage());
        }
    }

    /** v2.4：意外断组自动重连。首延 12s——wpa 断链后把 GO BSSID 拉黑 10s，立即重连会被忽略。 */
    private void scheduleReconnect(String why) {
        if (closed) return;
        if (reconnectAttempts >= RECONNECT_DELAYS.length) {
            listener.onLine("P2P 自动重连已放弃（3 次未成）：请手动「断开P2P」后重连，或靠近车辆。");
            return;
        }
        long delay = RECONNECT_DELAYS[reconnectAttempts];
        reconnectAttempts++;
        listener.onLine(why + "；" + (delay / 1000) + " 秒后自动重连（第 "
                + reconnectAttempts + "/3 次，跨过 wpa 拉黑窗）。");
        main.postDelayed(reconnectTick, delay);
    }

    private void attemptReconnect() {
        if (closed || userDisconnect || wasConnected || connecting || lastTarget == null) return;
        listener.onLine("P2P 自动重连 " + lastTarget.deviceAddress + " …");
        doConnect(lastTarget, 0);
    }

    public void disconnect() {
        if (closed) return;
        stopDiscovery();
        connecting = false;
        main.removeCallbacks(connectTimeout);
        userDisconnect = true;
        main.removeCallbacks(reconnectTick);
        manager.cancelConnect(channel, action("取消 P2P 连接请求"));
        manager.removeGroup(channel, action("断开 P2P 组"));
    }

    private void stopDiscovery() {
        stopScanning();
        if (!closed) {
            try { manager.stopPeerDiscovery(channel, null); } catch (RuntimeException ignored) { }
        }
    }

    /** 只停掉本应用的自动重试轮询，<b>不</b>停系统层面的扫描（连接前要用，避免与 connect 抢跑）。 */
    private void stopScanning() {
        scanning = false;
        main.removeCallbacks(retry);
        main.removeCallbacks(poll);
        main.removeCallbacks(scanTimeout);
    }

    private WifiP2pManager.ActionListener action(String operation) {
        return new WifiP2pManager.ActionListener() {
            @Override public void onSuccess() {
                if (!closed) listener.onLine("P2P " + operation + "：请求已接受");
            }
            @Override public void onFailure(int reason) {
                if (!closed) listener.onLine("P2P " + operation + "：" + reasonName(reason));
            }
        };
    }

    public static String reasonName(int reason) {
        switch (reason) {
            case WifiP2pManager.ERROR: return "内部错误 (0)，检查权限、定位开关及 AP/P2P 占用";
            case WifiP2pManager.P2P_UNSUPPORTED: return "系统报告不支持 P2P (1)";
            case WifiP2pManager.BUSY: return "系统忙 (2)，等待或主动断开旧 P2P 组后重试";
            default: return "系统错误 " + reason;
        }
    }

    @Override public void close() {
        if (closed) return;
        stopDiscovery();
        if (connecting) {
            try { manager.cancelConnect(channel, null); } catch (RuntimeException ignored) { }
        }
        main.removeCallbacks(connectTimeout);
        userDisconnect = true;
        main.removeCallbacks(reconnectTick);
        closed = true;
        context.unregisterReceiver(receiver);
        // Keep an established group alive when leaving the page; never interrupt OTA here.
        if (android.os.Build.VERSION.SDK_INT >= 27) channel.close();
    }
}
