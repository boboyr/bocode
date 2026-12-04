package com.boterm.app;

import android.annotation.SuppressLint;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.os.Build;
import android.os.IBinder;
import android.os.PowerManager;

/**
 * 前台保活服务：常驻通知栏（会话数 / 获取唤醒锁 / 退出），让终端命令在
 * 后台和熄屏时继续跑。会话本体在应用进程的 C++ PtyHost 里，这里只负责
 * 通知与 PARTIAL_WAKE_LOCK——旧 Java 终端层的同名能力在「终端全 C++」
 * 重构时被删掉了，这里按新架构补回来。
 */
public final class BotermKeepAliveService extends Service {

    static final int NOTIF_ID = 1;
    static final String CHANNEL_ID = "boterm_session";
    private static final String ACTION_START = "com.boterm.app.action.KEEPALIVE_START";
    private static final String ACTION_WAKELOCK = "com.boterm.app.action.KEEPALIVE_WAKELOCK";
    private static final String ACTION_EXIT = "com.boterm.app.action.KEEPALIVE_EXIT";

    private static volatile BotermKeepAliveService instance;

    private NotificationManager notificationManager;
    private PowerManager.WakeLock wakeLock;
    private boolean foreground;
    private int sessions;
    /** 配对期间临时占用前台通知（RemoteInput 只有单一通知才展开）。 */
    private Notification overlay;

    /**
     * 把配对通知顶到前台服务通知上：MagicOS 对同应用的次要通知不展开输入框，
     * Shizuku 也是把配对界面挂在它自己的前台服务通知上。
     */
    static boolean showOverlay(Notification notification) {
        BotermKeepAliveService self = instance;
        if (self == null || !self.foreground) {
            return false;
        }
        self.overlay = notification;
        self.startForeground(NOTIF_ID, notification);
        return true;
    }

    /** 配对结束：恢复常驻通知（会话数 / 唤醒锁 / 退出）。 */
    static void clearOverlay() {
        BotermKeepAliveService self = instance;
        if (self == null) {
            return;
        }
        self.overlay = null;
        if (self.foreground) {
            self.notificationManager.notify(NOTIF_ID, self.buildNotification());
        }
    }

    /** 应用进入前台时调用（FGS 只能在允许的时机启动）。 */
    static void start(Context context) {
        Intent intent = new Intent(context, BotermKeepAliveService.class).setAction(ACTION_START);
        if (Build.VERSION.SDK_INT >= 26) {
            context.startForegroundService(intent);
        } else {
            context.startService(intent);
        }
    }

    /** C++ 侧会话数变化时刷新通知；服务没起来就等下一次 start。 */
    static void setSessions(int count) {
        BotermKeepAliveService self = instance;
        if (self != null) {
            self.sessions = Math.max(0, count);
            self.updateNotification();
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        instance = this;
        notificationManager = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
        if (Build.VERSION.SDK_INT >= 26 && notificationManager != null) {
            NotificationChannel channel = new NotificationChannel(CHANNEL_ID, "Boterm 终端",
                    NotificationManager.IMPORTANCE_LOW);
            channel.setDescription("终端会话与后台命令");
            channel.setShowBadge(false);
            notificationManager.createNotificationChannel(channel);
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        final String action = intent != null ? intent.getAction() : null;
        if (ACTION_EXIT.equals(action)) {
            exitApp();
            return START_NOT_STICKY;
        }
        if (ACTION_WAKELOCK.equals(action)) {
            toggleWakeLock();
            return START_NOT_STICKY;
        }
        // 恢复会话（窗口/进程重建）时 C++ 的首次计数回调可能早于服务启动，
        // 这里取一次初始值，避免通知一直停在「终端运行中」。
        try {
            sessions = Math.max(0, BotermBridge.nativeSessionCount());
        } catch (Throwable ignored) {
        }
        startForeground(NOTIF_ID, overlay != null ? overlay : buildNotification());
        foreground = true;
        return START_NOT_STICKY;
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public void onDestroy() {
        releaseWakeLock();
        if (instance == this) {
            instance = null;
        }
        super.onDestroy();
    }

    /** 「退出」= 结束所有会话：通知、唤醒锁、进程一起收掉。 */
    private void exitApp() {
        releaseWakeLock();
        stopForeground(true);
        stopSelf();
        android.os.Process.killProcess(android.os.Process.myPid());
    }

    @SuppressLint("WakelockTimeout")
    private void toggleWakeLock() {
        PowerManager powerManager = (PowerManager) getSystemService(POWER_SERVICE);
        if (powerManager == null) {
            return;
        }
        if (wakeLock == null) {
            wakeLock = powerManager.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "boterm:session");
            wakeLock.setReferenceCounted(false);
        }
        if (wakeLock.isHeld()) {
            wakeLock.release();
        } else {
            wakeLock.acquire();
        }
        updateNotification();
    }

    private void releaseWakeLock() {
        if (wakeLock != null && wakeLock.isHeld()) {
            wakeLock.release();
        }
    }

    private void updateNotification() {
        if (overlay != null) {
            return;  // 配对输入框/结果占用中，别把会话数刷回去
        }
        if (foreground && notificationManager != null) {
            notificationManager.notify(NOTIF_ID, buildNotification());
        }
    }

    private Notification buildNotification() {
        final boolean held = wakeLock != null && wakeLock.isHeld();
        final Intent open = getPackageManager().getLaunchIntentForPackage(getPackageName());
        final PendingIntent content = PendingIntent.getActivity(this, 0,
                open != null ? open : new Intent(), PendingIntent.FLAG_IMMUTABLE);
        final PendingIntent exit = PendingIntent.getService(this, 1,
                new Intent(this, BotermKeepAliveService.class).setAction(ACTION_EXIT),
                PendingIntent.FLAG_IMMUTABLE);
        final PendingIntent wake = PendingIntent.getService(this, 2,
                new Intent(this, BotermKeepAliveService.class).setAction(ACTION_WAKELOCK),
                PendingIntent.FLAG_IMMUTABLE);

        Notification.Builder builder = Build.VERSION.SDK_INT >= 26
                ? new Notification.Builder(this, CHANNEL_ID)
                : new Notification.Builder(this);
        builder.setSmallIcon(com.boterm.lib.R.drawable.ic_boterm_notify)
                .setContentTitle("Boterm")
                .setContentText(sessions > 0 ? sessions + " 个终端会话运行中" : "终端运行中")
                .setContentIntent(content)
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setShowWhen(false)
                .addAction(android.R.drawable.ic_menu_close_clear_cancel, "退出", exit)
                .addAction(android.R.drawable.ic_menu_manage,
                        held ? "释放唤醒锁" : "获取唤醒锁", wake);
        if (Build.VERSION.SDK_INT >= 21) {
            builder.setVisibility(Notification.VISIBILITY_PUBLIC)
                    .setCategory(Notification.CATEGORY_SERVICE);
        }
        if (Build.VERSION.SDK_INT >= 31) {
            builder.setForegroundServiceBehavior(Notification.FOREGROUND_SERVICE_IMMEDIATE);
        }
        if (Build.VERSION.SDK_INT < 26) {
            builder.setPriority(Notification.PRIORITY_LOW);
        }
        return builder.build();
    }
}