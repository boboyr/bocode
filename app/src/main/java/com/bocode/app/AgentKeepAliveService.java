package com.bocode.app;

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
 * 前台保活服务：通知栏常驻「bocode 后台运行中」，配合唤醒锁，
 * 让 agent 长任务在后台/熄屏时不被冻结。设置里可开关。
 */
public final class AgentKeepAliveService extends Service {

    private static final String CHANNEL_ID = "agent_keepalive";
    private static final int NOTIFICATION_ID = 42;

    private PowerManager.WakeLock wakeLock;
    private boolean wakelockEnabled;

    public static void start(Context ctx) {
        if (!AppPrefs.keepAliveOn(ctx)) return;
        Intent i = new Intent(ctx, AgentKeepAliveService.class);
        if (Build.VERSION.SDK_INT >= 26) {
            ctx.startForegroundService(i);
        } else {
            ctx.startService(i);
        }
    }

    public static void stop(Context ctx) {
        ctx.stopService(new Intent(ctx, AgentKeepAliveService.class));
    }

    @Override
    public void onCreate() {
        super.onCreate();
        startForeground(NOTIFICATION_ID, buildNotification(this));
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        boolean wantWake = AppPrefs.keepAliveOn(this)
                && AppPrefs.keepScreenOn(this);
        updateWakeLock(wantWake);
        // START_STICKY：被杀后系统尽量重启，保持后台长任务能力
        return START_STICKY;
    }

    private void updateWakeLock(boolean want) {
        if (want == wakelockEnabled) return;
        wakelockEnabled = want;
        PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
        if (pm == null) return;
        if (want) {
            if (wakeLock == null) {
                wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK,
                        "bocode:keepalive");
            }
            wakeLock.acquire(4 * 60 * 60 * 1000L); // 至多 4 小时，防漏释放
        } else if (wakeLock != null && wakeLock.isHeld()) {
            wakeLock.release();
        }
    }

    private Notification buildNotification(Context ctx) {
        NotificationManager nm =
                (NotificationManager) ctx.getSystemService(Context.NOTIFICATION_SERVICE);
        if (Build.VERSION.SDK_INT >= 26 && nm != null
                && nm.getNotificationChannel(CHANNEL_ID) == null) {
            NotificationChannel ch = new NotificationChannel(CHANNEL_ID,
                    "后台保活", NotificationManager.IMPORTANCE_MIN);
            ch.setDescription("前台服务常驻，agent 后台长任务不被冻结");
            nm.createNotificationChannel(ch);
        }
        Notification.Builder b = Build.VERSION.SDK_INT >= 26
                ? new Notification.Builder(this, CHANNEL_ID)
                : new Notification.Builder(this);
        Intent open = new Intent(this, MainActivity.class)
                .setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP);
        PendingIntent pi = PendingIntent.getActivity(this, 0, open,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        b.setContentTitle("bocode 后台运行中")
                .setContentText("agent 长任务保活 · 点按返回应用")
                .setSmallIcon(R.drawable.ic_terminal)
                .setOngoing(true)
                .setContentIntent(pi);
        return b.build();
    }

    @Override
    public void onDestroy() {
        if (wakeLock != null && wakeLock.isHeld()) {
            wakeLock.release();
        }
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
