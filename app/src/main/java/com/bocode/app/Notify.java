package com.bocode.app;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.os.Build;

/**
 * agent 回合完成 / 出错时发一条普通通知（应用在后台才发，设置里可关）。
 */
public final class Notify {

    private static final String CHANNEL_ID = "agent_done";
    private static final int BASE_ID = 1000;
    private static int seq;

    private Notify() {
    }

    /** 完成通知；应用在前台时静默跳过。 */
    public static void done(Context ctx, String title, String text) {
        if (!AppPrefs.notifyDoneOn(ctx)) return;
        if (isForeground(ctx)) return;
        NotificationManager nm =
                (NotificationManager) ctx.getSystemService(Context.NOTIFICATION_SERVICE);
        if (nm == null) return;
        if (Build.VERSION.SDK_INT >= 26
                && nm.getNotificationChannel(CHANNEL_ID) == null) {
            NotificationChannel ch = new NotificationChannel(CHANNEL_ID,
                    "任务完成", NotificationManager.IMPORTANCE_DEFAULT);
            ch.setDescription("agent 回合完成 / 出错提醒");
            nm.createNotificationChannel(ch);
        }
        Notification.Builder b = Build.VERSION.SDK_INT >= 26
                ? new Notification.Builder(ctx, CHANNEL_ID)
                : new Notification.Builder(ctx);
        Intent open = new Intent(ctx, MainActivity.class)
                .setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP);
        PendingIntent pi = PendingIntent.getActivity(ctx, 1, open,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        b.setContentTitle(title.isEmpty() ? "agent 任务完成" : title)
                .setContentText(text.length() > 120 ? text.substring(0, 120) + "…" : text)
                .setStyle(new Notification.BigTextStyle().bigText(text))
                .setSmallIcon(R.drawable.ic_chat)
                .setAutoCancel(true)
                .setContentIntent(pi);
        try {
            nm.notify(BASE_ID + (seq++ % 20), b.build());
        } catch (Throwable ignored) {
        }
    }

    private static boolean isForeground(Context ctx) {
        android.app.ActivityManager.RunningAppProcessInfo info =
                new android.app.ActivityManager.RunningAppProcessInfo();
        android.app.ActivityManager.getMyMemoryState(info);
        return info.importance
                <= android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND;
    }
}
