package io.harukaze.link;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.provider.Settings;

/**
 * Wi-Fi Direct 扫描前置条件门卫 —— 从 SpeedHunter 的 {@code P2pAccess.java} 移植，
 * 改用原生 Activity API（dump 工具零第三方依赖，不用 androidx.activity / Material）。
 *
 * <p>作用：在调用任何 P2P API 前，在本进程内先确保「附近设备/精确位置」权限、
 * 手机 WLAN 已开、Android 6–12 系统定位开关已开。任一缺失则弹出引导去设置，
 * 用户返回后（onResume）自动继续之前排队的动作。</p>
 */
final class P2pAccess {
    interface Sink { void line(String s); }

    static final int REQ_PERM = 9;

    private final Activity activity;
    private final Sink status;
    private Runnable pending;
    private boolean requesting;
    private boolean waitingForSettings;
    private boolean closed;

    P2pAccess(Activity activity, Sink status) {
        this.activity = activity;
        this.status = status;
    }

    /** 排队执行一个需要 P2P 前置条件的动作。 */
    void run(Runnable action) {
        if (closed || requesting || waitingForSettings) return;
        pending = action;
        proceed(true);
    }

    private String permissionLabel() {
        return Build.VERSION.SDK_INT >= 33 ? "附近设备" : "精确位置";
    }

    private boolean hasPermission() {
        String p = Build.VERSION.SDK_INT >= 33
                ? Manifest.permission.NEARBY_WIFI_DEVICES
                : Manifest.permission.ACCESS_FINE_LOCATION;
        return activity.checkSelfPermission(p) == PackageManager.PERMISSION_GRANTED;
    }

    private void proceed(boolean prompt) {
        if (closed || pending == null) return;
        if (!hasPermission()) {
            if (prompt) {
                requesting = true;
                status.line("正在申请 Wi-Fi Direct 扫描权限（" + permissionLabel() + "）…");
                if (Build.VERSION.SDK_INT >= 33) {
                    activity.requestPermissions(
                            new String[]{Manifest.permission.NEARBY_WIFI_DEVICES}, REQ_PERM);
                } else {
                    activity.requestPermissions(new String[]{
                            Manifest.permission.ACCESS_FINE_LOCATION,
                            Manifest.permission.ACCESS_COARSE_LOCATION}, REQ_PERM);
                }
            } else {
                status.line("扫描未启动：仍缺少" + permissionLabel() + "权限。授权后再点扫描。");
                pending = null;
            }
            return;
        }
        WifiManager wifi = (WifiManager) activity.getApplicationContext()
                .getSystemService(Context.WIFI_SERVICE);
        if (wifi == null || !wifi.isWifiEnabled()) {
            status.line("扫描未启动：手机 WLAN 未开启。");
            if (prompt) showSettings("请开启 WLAN", "开启手机 WLAN 后返回，将继续扫描仪表。",
                    new Intent(Settings.ACTION_WIFI_SETTINGS));
            else pending = null;
            return;
        }
        if (Build.VERSION.SDK_INT < 33 && !isLocationOn(activity)) {
            status.line("扫描未启动：系统定位开关未开启（Android 6–12 的 Wi-Fi Direct 扫描要求）。");
            if (prompt) showSettings("请开启定位服务",
                    "系统需要定位服务开启才能发现 Wi-Fi Direct 设备。开启后返回继续扫描。",
                    new Intent(Settings.ACTION_LOCATION_SOURCE_SETTINGS));
            else pending = null;
            return;
        }
        Runnable action = pending;
        pending = null;
        action.run();
    }

    /** 由 Activity 的 onRequestPermissionsResult 转发。 */
    void onRequestPermissionsResult(int req, String[] perms, int[] grants) {
        if (req != REQ_PERM) return;
        requesting = false;
        if (closed || pending == null) return;
        if (hasPermission()) {
            proceed(true);
        } else {
            status.line("未授予" + permissionLabel() + "权限，Wi-Fi Direct 扫描尚未启动。");
            showSettings("需要" + permissionLabel() + "权限",
                    Build.VERSION.SDK_INT >= 33
                            ? "请在应用权限中允许「附近设备」，返回后继续扫描。"
                            : "请在应用权限中允许位置访问；Android 12 请同时开启精确位置。返回后继续扫描。",
                    new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                            Uri.parse("package:" + activity.getPackageName())));
        }
    }

    /** 由 Activity 的 onResume 转发：从设置页返回后自动继续。 */
    void onResume() {
        if (waitingForSettings && !closed) {
            waitingForSettings = false;
            proceed(false);
        }
    }

    private static boolean isLocationOn(Context ctx) {
        try {
            int mode = Settings.Secure.getInt(ctx.getContentResolver(),
                    Settings.Secure.LOCATION_MODE);
            return mode != Settings.Secure.LOCATION_MODE_OFF;
        } catch (Throwable t) {
            return true; // 读不到就不拦
        }
    }

    private void showSettings(String title, String message, Intent intent) {
        new AlertDialog.Builder(activity).setTitle(title).setMessage(message)
                .setPositiveButton("打开设置", (d, w) -> {
                    waitingForSettings = true;
                    try {
                        activity.startActivity(intent);
                    } catch (RuntimeException e) {
                        waitingForSettings = false;
                        pending = null;
                        status.line("无法打开设置：" + e.getMessage());
                    }
                }).setNegativeButton("取消", (d, w) -> pending = null)
                .setOnCancelListener(d -> pending = null).show();
    }

    void close() {
        closed = true;
        pending = null;
    }
}
