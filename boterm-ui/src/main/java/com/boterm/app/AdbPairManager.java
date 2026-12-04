package com.boterm.app;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.nsd.NsdManager;
import android.net.nsd.NsdServiceInfo;
import android.os.Build;
import android.provider.Settings;
import android.widget.Toast;

import com.boterm.lib.BotermNative;
import com.boterm.lib.R;

/**
 * Shizuku 式「无线调试配对」：点侧栏入口 → 打开开发者选项 → 本应用用
 * NsdManager 盯着 _adb-tls-pairing._tcp，配对对话框一开就弹一条带输入框
 * 的通知；用户在通知栏里填 6 位配对码，后台跑 zcli adb-pair 完成
 * pair + connect。全程普通应用权限，不需要 Shizuku / root / 电脑。
 */
public final class AdbPairManager {

    static final String KEY_PAIR_CODE = "pair_code";
    static final String ACTION_REPLY = "com.boterm.app.action.ADB_PAIR_CODE";
    static final String ACTION_RETRY = "com.boterm.app.action.ADB_PAIR_RETRY";

    private static final int NOTIF_ID = 2;
    private static final String CHANNEL_ID = "adb_pair";
    private static final String PREFS = "adb_pair";
    private static final String PREF_ADDR = "pair_addr";
    private static final String PREF_CONNECT = "connect_addr";

    private static Context appContext;
    private static NsdManager nsdManager;
    private static NsdManager.DiscoveryListener discovery;
    private static volatile String pairAddr;
    private static volatile String connectAddr;
    private static volatile long pairAddrAt;  // elapsedRealtime，判断地址是否过期
    private static volatile java.util.concurrent.CountDownLatch freshLatch;
    private static volatile boolean pairing;
    private static volatile boolean flowActive;
    private static NsdManager.DiscoveryListener connectDiscovery;
    private static final android.os.Handler MAIN =
            new android.os.Handler(android.os.Looper.getMainLooper());

    /**
     * 配对流程期间每 5 秒重启一次 discovery：NsdManager 对同一个服务名换端口
     * 不一定重新回调，重启才能拿到当前对话框的端口。只在配对窗口里跑。
     */
    private static final Runnable REFRESH = new Runnable() {
        @Override
        public void run() {
            if (!flowActive || pairing) {
                return;
            }
            stopDiscovery();
            MAIN.postDelayed(AdbPairManager::startDiscovery, 500);
            MAIN.postDelayed(this, 3000);
        }
    };

    private AdbPairManager() {
    }

    /** 侧栏「ADB 配对」：打开开发者选项并开始等配对服务。 */
    public static void begin(Context host) {
        begin(host, true);
    }

    /** 国产 ROM 的后台冻结会掐掉配对线程：第一次走流程时申请电池优化豁免。 */
    private static void requestBatteryExemption(Context host) {
        try {
            android.os.PowerManager power =
                    (android.os.PowerManager) host.getSystemService(Context.POWER_SERVICE);
            if (power == null || power.isIgnoringBatteryOptimizations(host.getPackageName())) {
                return;
            }
            android.content.SharedPreferences sp =
                    host.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
            if (sp.getBoolean("battery_prompted", false)) {
                return;
            }
            sp.edit().putBoolean("battery_prompted", true).apply();
            host.startActivity(new Intent(
                    Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS,
                    android.net.Uri.parse("package:" + host.getPackageName())));
        } catch (Exception ignored) {
        }
    }

    /** openSettings=false：配对对话框已经在前面，只需要盯着 mDNS 弹通知。 */
    public static void begin(Context host, boolean openSettings) {
        appContext = host.getApplicationContext();
        android.util.Log.i("BotermAdbPair", "begin openSettings=" + openSettings);
        if (openSettings) {
            requestBatteryExemption(host);
            openDeveloperOptions(host);
        }
        if (!notificationsEnabled(host)) {
            Toast.makeText(host, "通知被禁用，配对码要在通知栏输入：请到 设置 → 应用 → Boterm → 通知 里开启",
                    Toast.LENGTH_LONG).show();
        }
        Toast.makeText(host,
                "进入 无线调试 →「使用配对码配对设备」，然后在通知栏「输入配对码」里填 6 位数字",
                Toast.LENGTH_LONG).show();
        // 不等 mDNS：先把带输入框的通知摆出来。
        showPairCodeNotification(loadPairAddr());
        flowActive = true;
        stopDiscovery();
        MAIN.postDelayed(AdbPairManager::startDiscovery, 600);
        MAIN.removeCallbacks(REFRESH);
        MAIN.postDelayed(REFRESH, 3000);
    }

    static void openDeveloperOptions(Context context) {
        try {
            context.startActivity(new Intent(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        } catch (Exception ignored) {
            try {
                context.startActivity(new Intent(Settings.ACTION_SETTINGS)
                        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            } catch (Exception ignored2) {
                // 系统没有设置页：用户从终端里跑 adb-pair 也能完成。
            }
        }
    }

    private static boolean notificationsEnabled(Context context) {
        NotificationManager manager =
                (NotificationManager) context.getSystemService(Context.NOTIFICATION_SERVICE);
        return manager != null && manager.areNotificationsEnabled();
    }

    // ------------------------------------------------------------- mDNS 发现

    private static void startDiscovery() {
        if (discovery != null) {
            return;
        }
        try {
            nsdManager = (NsdManager) appContext.getSystemService(Context.NSD_SERVICE);
            if (nsdManager == null) {
                return;
            }
            discovery = new NsdManager.DiscoveryListener() {
                @Override
                public void onStartDiscoveryFailed(String serviceType, int errorCode) {
                    android.util.Log.i("BotermAdbPair", "discovery failed: " + serviceType + " " + errorCode);
                    stopDiscovery();
                }

                @Override
                public void onStopDiscoveryFailed(String serviceType, int errorCode) {
                }

                @Override
                public void onDiscoveryStarted(String serviceType) {
                }

                @Override
                public void onDiscoveryStopped(String serviceType) {
                }

                @Override
                public void onServiceLost(NsdServiceInfo serviceInfo) {
                }

                @Override
                public void onServiceFound(NsdServiceInfo serviceInfo) {
                    android.util.Log.i("BotermAdbPair", "found: " + serviceInfo.getServiceName() + " " + serviceInfo.getServiceType());
                    resolvePairing(serviceInfo, 0);
                }
            };
            android.util.Log.i("BotermAdbPair", "discoverServices started");
            nsdManager.discoverServices("_adb-tls-pairing._tcp",
                    NsdManager.PROTOCOL_DNS_SD, discovery);
            startConnectDiscovery();
        } catch (Exception ignored) {
            discovery = null;
        }
    }

    /**
     * 解析配对服务。NsdManager 同一时刻只允许一个 resolve，connect 那路会在
     * 每次 discovery 重启时抢解析器，所以失败要退避重试。
     */
    private static void resolvePairing(NsdServiceInfo serviceInfo, int attempt) {
        if (nsdManager == null) {
            return;
        }
        try {
            nsdManager.resolveService(serviceInfo, new NsdManager.ResolveListener() {
                @Override
                public void onResolveFailed(NsdServiceInfo info, int errorCode) {
                    android.util.Log.i("BotermAdbPair", "pairing resolve failed: " + errorCode);
                    if (attempt < 3) {
                        MAIN.postDelayed(() -> resolvePairing(info, attempt + 1), 400);
                    }
                }

                @Override
                public void onServiceResolved(NsdServiceInfo info) {
                    final String resolved = info.getHost() != null
                            ? info.getHost().getHostAddress() : "";
                    android.util.Log.i("BotermAdbPair",
                            "resolved: " + resolved + ":" + info.getPort());
                    // 本机配对：端口来自 mDNS，主机优先用 Wi-Fi 的 IPv4
                    // （resolved 常常只有 IPv6，而 adb pair 只吃 IPv4/host:port）。
                    final String host = preferredHost(resolved);
                    if (host.isEmpty() || pairing) {
                        return;
                    }
                    final String addr = host + ":" + info.getPort();
                    pairAddr = addr;
                    pairAddrAt = android.os.SystemClock.elapsedRealtime();
                    savePairAddr(addr);
                    final java.util.concurrent.CountDownLatch latch = freshLatch;
                    if (latch != null) {
                        latch.countDown();
                    }
                    showPairCodeNotification(addr);
                }
            });
        } catch (Exception ignored) {
        }
    }

    /** 同时盯 _adb-tls-connect：提交时就不用再让 zcli 去扫 mDNS（会被冻结）。 */
    private static void startConnectDiscovery() {
        if (connectDiscovery != null || nsdManager == null) {
            return;
        }
        if (connectAddr != null && !connectAddr.isEmpty()) {
            return;  // 已经拿到过连接端口，别反复解析抢 pairing 的资源
        }
        try {
            connectDiscovery = new NsdManager.DiscoveryListener() {
                @Override
                public void onStartDiscoveryFailed(String serviceType, int errorCode) {
                    connectDiscovery = null;
                }

                @Override
                public void onStopDiscoveryFailed(String serviceType, int errorCode) {
                }

                @Override
                public void onDiscoveryStarted(String serviceType) {
                }

                @Override
                public void onDiscoveryStopped(String serviceType) {
                }

                @Override
                public void onServiceLost(NsdServiceInfo serviceInfo) {
                }

                @Override
                public void onServiceFound(NsdServiceInfo serviceInfo) {
                    try {
                        nsdManager.resolveService(serviceInfo, new NsdManager.ResolveListener() {
                            @Override
                            public void onResolveFailed(NsdServiceInfo info, int errorCode) {
                            }

                            @Override
                            public void onServiceResolved(NsdServiceInfo info) {
                                final String host = preferredHost(info.getHost() != null
                                        ? info.getHost().getHostAddress() : "");
                                if (!host.isEmpty() && portOpen(info.getPort())) {
                                    connectAddr = host + ":" + info.getPort();
                                    android.util.Log.i("BotermAdbPair",
                                            "connect addr: " + connectAddr);
                                    saveConnectAddr(connectAddr);
                                    // 端口基本不变：拿到就停，别和 pairing 抢解析器。
                                    stopConnectDiscovery();
                                }
                            }
                        });
                    } catch (Exception ignored) {
                    }
                }
            };
            nsdManager.discoverServices("_adb-tls-connect._tcp",
                    NsdManager.PROTOCOL_DNS_SD, connectDiscovery);
        } catch (Exception ignored) {
            connectDiscovery = null;
        }
    }

    private static void stopConnectDiscovery() {
        try {
            if (nsdManager != null && connectDiscovery != null) {
                nsdManager.stopServiceDiscovery(connectDiscovery);
            }
        } catch (Exception ignored) {
        }
        connectDiscovery = null;
    }

    private static void stopDiscovery() {
        try {
            if (nsdManager != null && discovery != null) {
                nsdManager.stopServiceDiscovery(discovery);
            }
        } catch (Exception ignored) {
        }
        discovery = null;
        stopConnectDiscovery();
    }

    /** 优先返回本机 Wi-Fi 的 IPv4；没有就把 IPv6 加方括号交给 adb。 */
    private static String preferredHost(String resolved) {
        final String ipv4 = localIpv4();
        if (ipv4 != null) {
            return ipv4;
        }
        if (resolved == null || resolved.isEmpty()) {
            return "";
        }
        if (resolved.indexOf(':') >= 0 && !resolved.startsWith("[")) {
            return "[" + resolved + "]";
        }
        return resolved;
    }

    private static String localIpv4() {
        String fallback = null;
        try {
            final java.util.Enumeration<java.net.NetworkInterface> interfaces =
                    java.net.NetworkInterface.getNetworkInterfaces();
            while (interfaces != null && interfaces.hasMoreElements()) {
                final java.net.NetworkInterface nif = interfaces.nextElement();
                if (!nif.isUp() || nif.isLoopback()) {
                    continue;
                }
                for (java.net.InetAddress address
                        : java.util.Collections.list(nif.getInetAddresses())) {
                    if (!(address instanceof java.net.Inet4Address) || address.isLoopbackAddress()) {
                        continue;
                    }
                    final String host = address.getHostAddress();
                    if (nif.getName().startsWith("wlan")) {
                        return host;
                    }
                    if (fallback == null) {
                        fallback = host;
                    }
                }
            }
        } catch (Exception ignored) {
        }
        return fallback;
    }

    /** 等一次新鲜的 mDNS 解析（最长 timeoutMs）；拿不到返回空串。 */
    private static String awaitFreshAddr(long timeoutMs) {
        final long start = android.os.SystemClock.elapsedRealtime();
        if (pairAddr != null && !pairAddr.isEmpty() && start - pairAddrAt < 3000) {
            return pairAddr;
        }
        final java.util.concurrent.CountDownLatch latch =
                new java.util.concurrent.CountDownLatch(1);
        freshLatch = latch;
        // 同一个服务名换了端口时 NsdManager 不一定会重新回调：整个重启一次
        // discovery，等它把当前对话框重新解析出来。NsdManager 的调用放在
        // 主线程（回调也在主线程），别在配对线程里碰它。
        logPair("await: restart discovery");
        final android.os.Handler handler =
                new android.os.Handler(android.os.Looper.getMainLooper());
        handler.post(() -> {
            stopDiscovery();
            handler.postDelayed(AdbPairManager::startDiscovery, 700);
        });
        try {
            latch.await(timeoutMs, java.util.concurrent.TimeUnit.MILLISECONDS);
        } catch (InterruptedException error) {
            Thread.currentThread().interrupt();
        }
        freshLatch = null;
        logPair("await: done addr=" + pairAddr + " fresh=" + (pairAddrAt >= start));
        if (pairAddr != null && pairAddrAt >= start) {
            return pairAddr;
        }
        return "";
    }

    private static void savePairAddr(String addr) {
        try {
            appContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
                    .edit().putString(PREF_ADDR, addr).apply();
        } catch (Exception ignored) {
        }
    }

    private static String loadPairAddr() {
        if (pairAddr != null && !pairAddr.isEmpty()) {
            return pairAddr;
        }
        try {
            return appContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
                    .getString(PREF_ADDR, "");
        } catch (Exception ignored) {
            return "";
        }
    }

    // ------------------------------------------------------------- 通知

    private static void ensureChannel() {
        if (Build.VERSION.SDK_INT < 26 || appContext == null) {
            return;
        }
        NotificationManager manager =
                (NotificationManager) appContext.getSystemService(Context.NOTIFICATION_SERVICE);
        if (manager == null) {
            return;
        }
        NotificationChannel channel = new NotificationChannel(CHANNEL_ID, "ADB 配对",
                NotificationManager.IMPORTANCE_HIGH);
        channel.setDescription("无线调试配对码输入");
        channel.setShowBadge(false);
        manager.createNotificationChannel(channel);
    }

    private static PendingIntent broadcastPendingIntent(int requestCode) {
        Intent reply = new Intent(appContext, AdbPairReceiver.class).setAction(ACTION_REPLY);
        int flags = PendingIntent.FLAG_UPDATE_CURRENT;
        if (Build.VERSION.SDK_INT >= 31) {
            flags |= PendingIntent.FLAG_MUTABLE;  // RemoteInput 需要系统回填结果
        }
        return PendingIntent.getBroadcast(appContext, requestCode, reply, flags);
    }

    /**
     * 优先走前台服务通知：MagicOS 只对单一前台通知展开 RemoteInput/动作，
     * 同应用的第二条通知会被聚合掉。服务不在时退回普通通知。
     */
    private static void postPairNotification(Notification notification) {
        if (BotermKeepAliveService.showOverlay(notification)) {
            return;
        }
        final NotificationManager manager = appContext != null
                ? (NotificationManager) appContext.getSystemService(Context.NOTIFICATION_SERVICE)
                : null;
        if (manager != null) {
            manager.notify(NOTIF_ID, notification);
        }
    }

    /** 「已找到配对服务」：通知栏直接带配对码输入框（Shizuku 同款体验）。 */
    private static void showPairCodeNotification(String addr) {
        if (appContext == null || pairing) {
            return;
        }
        ensureChannel();
        final NotificationManager manager =
                (NotificationManager) appContext.getSystemService(Context.NOTIFICATION_SERVICE);
        if (manager == null) {
            return;
        }

        final boolean found = addr != null && !addr.isEmpty();
        final android.app.RemoteInput input =
                new android.app.RemoteInput.Builder(KEY_PAIR_CODE)
                        .setLabel("配对码")
                        .build();
        final Notification.Action action = new Notification.Action.Builder(
                android.R.drawable.ic_menu_edit, "输入配对码", broadcastPendingIntent(1))
                .addRemoteInput(input)
                .build();

        // 点正文回到无线调试页（配对服务只在那个页面保持前台时可用）。
        // 应用内输入框（TerminalActivity adb_pair_code）只留给命令行/自动化测试。
        final Intent open = new Intent(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        final PendingIntent content = PendingIntent.getActivity(appContext, 3, open,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);

        Notification.Builder builder = Build.VERSION.SDK_INT >= 26
                ? new Notification.Builder(appContext, CHANNEL_ID)
                : new Notification.Builder(appContext);
        builder.setSmallIcon(R.drawable.ic_boterm_notify)
                .setContentTitle("Boterm")
                .setContentText(found ? "已找到配对服务" : "正在搜索配对服务…")
                .setGroup("boterm_adb_pair")
                .setVisibility(Notification.VISIBILITY_PUBLIC)
                .setCategory(Notification.CATEGORY_MESSAGE)
                .setAutoCancel(false)
                .setOngoing(false)
                .setOnlyAlertOnce(true);
        if (found) {
            builder.addAction(action);
        }
        if (content != null) {
            builder.setContentIntent(content);
        }
        if (Build.VERSION.SDK_INT >= 31) {
            builder.setForegroundServiceBehavior(Notification.FOREGROUND_SERVICE_IMMEDIATE);
        }
        if (Build.VERSION.SDK_INT < 26) {
            builder.setPriority(Notification.PRIORITY_HIGH);
        }
        postPairNotification(builder.build());
    }

    private static void showProgressNotification(String code) {
        ensureChannel();
        final NotificationManager manager = appContext != null
                ? (NotificationManager) appContext.getSystemService(Context.NOTIFICATION_SERVICE)
                : null;
        if (manager == null) {
            return;
        }
        final Intent open = appContext.getPackageManager()
                .getLaunchIntentForPackage(appContext.getPackageName());
        final PendingIntent content = open != null ? PendingIntent.getActivity(appContext, 3,
                open, PendingIntent.FLAG_IMMUTABLE) : null;
        Notification.Builder builder = Build.VERSION.SDK_INT >= 26
                ? new Notification.Builder(appContext, CHANNEL_ID)
                : new Notification.Builder(appContext);
        builder.setSmallIcon(R.drawable.ic_boterm_notify)
                .setContentTitle("正在配对（" + code + "）")
                .setContentText("等待 adb pair / connect 完成…")
                .setAutoCancel(false)
                .setOngoing(true)
                .setOnlyAlertOnce(true);
        if (content != null) {
            builder.setContentIntent(content);
        }
        postPairNotification(builder.build());
    }

    private static void showResultNotification(String title, String text) {
        ensureChannel();
        final NotificationManager manager = appContext != null
                ? (NotificationManager) appContext.getSystemService(Context.NOTIFICATION_SERVICE)
                : null;
        if (manager == null) {
            return;
        }
        final Intent open = appContext.getPackageManager()
                .getLaunchIntentForPackage(appContext.getPackageName());
        final PendingIntent content = open != null ? PendingIntent.getActivity(appContext, 3,
                open, PendingIntent.FLAG_IMMUTABLE) : null;
        Notification.Builder builder = Build.VERSION.SDK_INT >= 26
                ? new Notification.Builder(appContext, CHANNEL_ID)
                : new Notification.Builder(appContext);
        builder.setSmallIcon(R.drawable.ic_boterm_notify)
                .setContentTitle(title)
                .setContentText(text)
                .setStyle(new Notification.BigTextStyle().bigText(text))
                .setAutoCancel(true)
                .setOngoing(false)
                .setOnlyAlertOnce(false);
        if (content != null) {
            builder.setContentIntent(content);
        }
        if (title.contains("失败")) {
            // 失败最常见的原因是配对码过期：对话框还开着时可以直接重新输入。
            final Intent retry = new Intent(appContext, AdbPairReceiver.class)
                    .setAction(ACTION_RETRY);
            int flags = PendingIntent.FLAG_UPDATE_CURRENT;
            if (Build.VERSION.SDK_INT >= 31) {
                flags |= PendingIntent.FLAG_IMMUTABLE;
            }
            builder.addAction(android.R.drawable.ic_menu_edit, "重新输入配对码",
                    PendingIntent.getBroadcast(appContext, 4, retry, flags));
        }
        BotermKeepAliveService.clearOverlay();  // 结果不需要输入框，恢复常驻通知
        manager.notify(NOTIF_ID, builder.build());
    }

    // ------------------------------------------------------------- 配对执行

    /** 探测端口是否真的有人在听（mDNS 里偶尔有过期记录）。 */
    private static boolean portOpen(int port) {
        try (java.net.Socket socket = new java.net.Socket()) {
            socket.connect(new java.net.InetSocketAddress("127.0.0.1", port), 400);
            return true;
        } catch (Exception error) {
            return false;
        }
    }

    /**
     * 记下无线调试的连接端口，并给 SDK 的 adb 壳写自动连接配置：
     * 这样 flutter devices / flutter install 不用先手动 adb connect。
     */
    private static void saveConnectAddr(String addr) {
        if (appContext == null || addr == null || addr.isEmpty()) {
            return;
        }
        try {
            appContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
                    .edit().putString(PREF_CONNECT, addr).apply();
        } catch (Exception ignored) {
        }
        try {
            final int colon = addr.lastIndexOf(':');
            if (colon < 0 || colon + 1 >= addr.length()) {
                return;
            }
            final String port = addr.substring(colon + 1);
            final java.io.File platformTools = new java.io.File(
                    new java.io.File(appContext.getFilesDir(), "home"),
                    "Android/Sdk/platform-tools");
            if (!platformTools.isDirectory()) {
                return;
            }
            java.io.FileWriter writer = new java.io.FileWriter(
                    new java.io.File(platformTools, "adb.boterm.conf"), false);
            writer.write("BOTERM_ADB_CONNECT=127.0.0.1:" + port + "\n");
            writer.close();
        } catch (Exception ignored) {
        }
    }

    /** 配对期间短暂持有 CPU：adbd 的配对服务只在对话框前台时可用，不能睡过去。 */
    private static android.os.PowerManager.WakeLock pairWakeLock;

    private static void acquirePairWakeLock() {
        try {
            if (appContext == null) {
                return;
            }
            if (pairWakeLock == null) {
                android.os.PowerManager power =
                        (android.os.PowerManager) appContext.getSystemService(Context.POWER_SERVICE);
                if (power == null) {
                    return;
                }
                pairWakeLock = power.newWakeLock(
                        android.os.PowerManager.PARTIAL_WAKE_LOCK, "boterm:adb-pair");
                pairWakeLock.setReferenceCounted(false);
            }
            if (!pairWakeLock.isHeld()) {
                pairWakeLock.acquire(180_000);
            }
        } catch (Throwable ignored) {
        }
    }

    private static void releasePairWakeLock() {
        try {
            if (pairWakeLock != null && pairWakeLock.isHeld()) {
                pairWakeLock.release();
            }
        } catch (Throwable ignored) {
        }
    }

    /** 失败通知的「重新输入配对码」：重新摆出输入通知（对话框通常还开着）。 */
    static void retry(Context context) {
        if (context != null && appContext == null) {
            appContext = context.getApplicationContext();
        }
        pairing = false;
        startDiscovery();
        showPairCodeNotification(loadPairAddr());
    }

    /** AdbPairReceiver 收到通知栏输入后调用（工作线程由这里起）。 */
    public static void pairCodeReceived(Context context, String rawCode) {
        if (context != null && appContext == null) {
            appContext = context.getApplicationContext();
        }
        final String code = rawCode == null ? "" : rawCode.trim();
        if (!code.matches("\\d{6}")) {
            showPairCodeNotification(loadPairAddr());
            Toast.makeText(appContext, "配对码必须是 6 位数字", Toast.LENGTH_SHORT).show();
            return;
        }
        if (pairing) {
            return;
        }
        pairing = true;
        acquirePairWakeLock();
        android.util.Log.i("BotermAdbPair", "pair code received");
        logPair("received code=" + code
                + " pair=" + loadPairAddr() + " connect=" + connectAddr);
        showProgressNotification(code);
        final String known = loadPairAddr();
        final String connect = connectAddr != null ? connectAddr : "";
        if (!known.isEmpty()) {
            // 系统只给很短的唤醒窗口（vivo/Honor 会冻后台进程，前台服务也不例外），
            // 配对地址已有时就在 onReceive 里同步跑完，别起线程、别等 mDNS。
            runPair(code, known, connect);
            return;
        }
        new Thread(() -> {
            String addr = known;
            if (addr.isEmpty()) {
                addr = awaitFreshAddr(8000);
            }
            if (addr.isEmpty()) {
                addr = loadPairAddr();
            }
            logPair("resolved addr=" + addr);
            runPair(code, addr, connect);
        }, "boterm-adb-pair").start();
    }

    private static void runPair(String code, String addr, String connect) {
        String output = "";
        try {
            BotermNative.initPaths(appContext);
            final java.util.ArrayList<String> args = new java.util.ArrayList<>();
            args.add("adb-pair");
            args.add("--no-open-settings");
            // 配对地址/连接地址都已有时不让 zcli 再扫 mDNS（后台进程随时会被冻）。
            args.add("--mdns-wait");
            args.add(addr.isEmpty() ? "30" : (connect.isEmpty() ? "5" : "0"));
            if (!addr.isEmpty()) {
                args.add("--pair-addr");
                args.add(addr);
            }
            if (!connect.isEmpty()) {
                args.add("--connect-addr");
                args.add(connect);
            }
            args.add("--code");
            args.add(code);
            output = BotermNative.nativeUsrRunZcli(args.toArray(new String[0]));
        } catch (Throwable error) {
            output = "执行失败：" + error;
        }
        final String text = output == null ? "" : output;
        android.util.Log.i("BotermAdbPair", "adb-pair output: " + text.replace('\n', '|'));
        logPair("code=" + code + " addr=" + addr + " connect=" + connect + "\n" + text);
        releasePairWakeLock();
        final String connected = findMarker(text, "CONNECT_OK ");
        final boolean paired = text.contains("PAIR_OK ");
        stopDiscovery();
        flowActive = false;
        MAIN.removeCallbacks(REFRESH);
        pairing = false;

        if (connected != null) {
            saveConnectAddr(connected);
            BotermBridge.setStatus("ADB 已连接 " + connected);
            showResultNotification("ADB 配对成功",
                    "已连接 " + connected + "。现在可以在终端里运行：\n"
                            + "flutter install -d " + connected + "\n"
                            + "flutter run -d " + connected);
        } else if (paired) {
            BotermBridge.setStatus("ADB 配对成功");
            showResultNotification("ADB 配对成功",
                    "配对完成，但没发现无线调试的连接端口。\n"
                            + "在终端里跑 adb connect <无线调试页面的 IP:端口> 即可。");
        } else {
            final String tail = tailLines(text, 4);
            BotermBridge.setStatus("ADB 配对失败");
            showResultNotification("ADB 配对失败",
                    "配对码可能已过期：请重新打开「使用配对码配对设备」对话框，"
                            + "再点侧栏「ADB 配对」。\n\n" + tail);
        }
    }

    /** 配对过程落盘（/sdcard/Android/data/com.boterm.app/files/adb_pair.log）。 */
    private static void logPair(String text) {
        if (appContext == null) {
            return;
        }
        try {
            final java.io.File dir = appContext.getExternalFilesDir(null);
            if (dir == null) {
                return;
            }
            java.io.FileWriter writer = new java.io.FileWriter(
                    new java.io.File(dir, "adb_pair.log"), true);
            writer.write("==== " + new java.util.Date() + " ====\n" + text + "\n");
            writer.close();
        } catch (Exception ignored) {
        }
    }

    private static String findMarker(String text, String marker) {
        for (String line : text.split("\n")) {
            final String trimmed = line.trim();
            if (trimmed.startsWith(marker)) {
                return trimmed.substring(marker.length()).trim();
            }
        }
        return null;
    }

    private static String tailLines(String text, int count) {
        final String[] lines = text.split("\n");
        final StringBuilder builder = new StringBuilder();
        int added = 0;
        for (int i = lines.length - 1; i >= 0 && added < count; i--) {
            final String line = lines[i].trim();
            if (line.isEmpty()) {
                continue;
            }
            if (builder.length() > 0) {
                builder.insert(0, '\n');
            }
            builder.insert(0, line);
            added++;
        }
        return builder.toString();
    }
}