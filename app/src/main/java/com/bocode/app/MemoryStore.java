package com.bocode.app;

import android.content.Context;
import android.content.SharedPreferences;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;

/** 全局记忆 / 项目记忆（项目 = 当前 $HOME 工作区）。 */
public final class MemoryStore {

    public static final String SCOPE_GLOBAL = "global";
    public static final String SCOPE_PROJECT = "project";
    private static final int MAX_CHARS = 32 * 1024;

    private MemoryStore() {
    }

    private static SharedPreferences prefs(Context ctx) {
        return ctx.getSharedPreferences("memory", Context.MODE_PRIVATE);
    }

    public static boolean isOn(Context ctx, String scope) {
        return prefs(ctx).getBoolean(scope + "_on", true);
    }

    public static void setOn(Context ctx, String scope, boolean on) {
        prefs(ctx).edit().putBoolean(scope + "_on", on).apply();
    }

    public static File file(Context ctx, String scope) {
        File dir = new File(ctx.getFilesDir(), "memory/" + scope);
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        return new File(dir, "MEMORY.md");
    }

    public static String read(Context ctx, String scope) {
        File f = file(ctx, scope);
        if (!f.isFile()) return "";
        try {
            byte[] b = new byte[(int) Math.min(f.length(), MAX_CHARS)];
            FileInputStream in = new FileInputStream(f);
            try {
                int n = in.read(b);
                return n <= 0 ? "" : new String(b, 0, n, StandardCharsets.UTF_8);
            } finally {
                in.close();
            }
        } catch (Exception e) {
            return "";
        }
    }

    public static void write(Context ctx, String scope, String text) {
        try {
            File f = file(ctx, scope);
            FileOutputStream out = new FileOutputStream(f);
            try {
                out.write(text.getBytes(StandardCharsets.UTF_8));
            } finally {
                out.close();
            }
        } catch (Exception ignored) {
        }
    }

    /** agent 用：追加一条记忆。 */
    public static void append(Context ctx, String scope, String text) {
        String cur = read(ctx, scope).trim();
        String t = text.trim();
        if (t.isEmpty()) return;
        String next = cur.isEmpty() ? "- " + t : cur + "\n- " + t;
        if (next.length() > MAX_CHARS) {
            next = next.substring(next.length() - MAX_CHARS);
        }
        write(ctx, scope, next);
    }

    public static String promptSection(Context ctx) {
        StringBuilder sb = new StringBuilder();
        if (isOn(ctx, SCOPE_GLOBAL)) {
            String g = read(ctx, SCOPE_GLOBAL).trim();
            if (!g.isEmpty()) {
                sb.append("\n全局记忆（用户跨项目的长期偏好，需遵守）：\n").append(g).append('\n');
            }
        }
        if (isOn(ctx, SCOPE_PROJECT)) {
            String p = read(ctx, SCOPE_PROJECT).trim();
            if (!p.isEmpty()) {
                sb.append("\n项目记忆（当前工作区的约定与经验）：\n").append(p).append('\n');
            }
        }
        return sb.toString();
    }
}