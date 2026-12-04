package com.bocode.app;

import android.content.Context;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/** 会话持久化：files/chat/sessions.json，整份读写（量小，简单可靠）。 */
public final class ChatStore {

    /** 会话历史/存档的并发锁：内核线程写 history 与界面线程存档互斥。 */
    public static final Object LOCK = new Object();

    public static final class Data {
        public final List<ChatSession> sessions = new ArrayList<>();
        public String currentId;
    }

    private ChatStore() {
    }

    private static File file(Context ctx) {
        File dir = new File(ctx.getFilesDir(), "chat");
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        return new File(dir, "sessions.json");
    }

    public static Data load(Context ctx) {
        synchronized (LOCK) {
            return loadLocked(ctx);
        }
    }

    private static Data loadLocked(Context ctx) {
        Data d = new Data();
        File f = file(ctx);
        if (!f.isFile()) return d;
        try {
            FileInputStream in = new FileInputStream(f);
            byte[] buf;
            try {
                buf = new byte[(int) f.length()];
                int off = 0;
                while (off < buf.length) {
                    int n = in.read(buf, off, buf.length - off);
                    if (n < 0) break;
                    off += n;
                }
            } finally {
                in.close();
            }
            JSONObject root = new JSONObject(new String(buf, StandardCharsets.UTF_8));
            d.currentId = root.optString("current", null);
            JSONArray arr = root.optJSONArray("sessions");
            if (arr != null) {
                for (int i = 0; i < arr.length(); i++) {
                    d.sessions.add(ChatSession.fromJson(arr.getJSONObject(i)));
                }
            }
        } catch (Exception ignored) {
            // 损坏的存档当作没有：重新开始比崩溃好
        }
        return d;
    }

    public static void save(Context ctx, List<ChatSession> sessions, String currentId) {
        String json = buildJson(sessions, currentId);
        writeJson(ctx, json);
    }

    /** 在 LOCK 内把会话序列化成 JSON 字符串（快，不写盘）。 */
    public static String buildJson(List<ChatSession> sessions, String currentId) {
        synchronized (LOCK) {
            try {
                JSONObject root = new JSONObject();
                root.put("current", currentId);
                JSONArray arr = new JSONArray();
                for (ChatSession s : sessions) {
                    arr.put(s.toJson());
                }
                root.put("sessions", arr);
                return root.toString();
            } catch (Exception e) {
                return null;
            }
        }
    }

    /** 后台写盘（不持锁，不占主线程）。 */
    public static void writeJson(Context ctx, String json) {
        if (json == null) return;
        try {
            File f = file(ctx);
            File tmp = new File(f.getParentFile(), "sessions.json.tmp");
            FileOutputStream out = new FileOutputStream(tmp);
            try {
                out.write(json.getBytes(StandardCharsets.UTF_8));
            } finally {
                out.close();
            }
            //noinspection ResultOfMethodCallIgnored
            f.delete();
            //noinspection ResultOfMethodCallIgnored
            tmp.renameTo(f);
        } catch (Exception ignored) {
        }
    }

    private static void saveLocked(Context ctx, List<ChatSession> sessions, String currentId) {
        try {
            JSONObject root = new JSONObject();
            root.put("current", currentId);
            JSONArray arr = new JSONArray();
            for (ChatSession s : sessions) {
                arr.put(s.toJson());
            }
            root.put("sessions", arr);
            File f = file(ctx);
            File tmp = new File(f.getParentFile(), "sessions.json.tmp");
            FileOutputStream out = new FileOutputStream(tmp);
            try {
                out.write(root.toString().getBytes(StandardCharsets.UTF_8));
            } finally {
                out.close();
            }
            //noinspection ResultOfMethodCallIgnored
            f.delete();
            //noinspection ResultOfMethodCallIgnored
            tmp.renameTo(f);
        } catch (IOException | org.json.JSONException ignored) {
        }
    }
}