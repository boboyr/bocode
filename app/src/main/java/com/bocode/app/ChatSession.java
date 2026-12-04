package com.bocode.app;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.List;
import java.util.UUID;

/** 一个聊天会话：展示消息 + OpenAI 协议历史（含 tool 调用）分开存。 */
public final class ChatSession {

    /** 展示用消息。role: user / assistant / think / step / command / output / error / info / tasks / ask */
    public static final class Msg {

        /** 任务清单里的一项（update_tasks 工具维护）。 */
        public static final class TaskItem {
            public String title;
            /** pending / doing / done */
            public String status = "pending";

            public TaskItem() {
            }

            public TaskItem(String title, String status) {
                this.title = title;
                this.status = status == null ? "pending" : status;
            }
        }

        /** 向用户提问的一个候选方案（ask_user 工具）。 */
        public static final class AskOption {
            public String label;
            public String desc;
            public boolean recommended;

            public AskOption() {
            }

            public AskOption(String label, String desc, boolean recommended) {
                this.label = label;
                this.desc = desc;
                this.recommended = recommended;
            }
        }

        public final String role;
        public final String text;
        /** 折叠步骤（step/think）展开后的内容。think 消息放中文译文（原文在 text）。 */
        public String detail;
        /** step 的类型：run（命令）、read 等，仅用于图标。 */
        public final String kind;
        /** step 是否已完成（工具已返回结果）。think 等消息恒为 true。 */
        public boolean completed;
        /** 用户消息附带的图片路径（展示为缩略图，发送时展开为 @路径）。 */
        public final List<String> images = new ArrayList<>();
        /** 任务清单（role=tasks 时使用）。 */
        public final List<TaskItem> tasks = new ArrayList<>();
        /** 询问卡片：问题、候选方案、用户最终选择（role=ask）。 */
        public String question;
        public final List<AskOption> askOptions = new ArrayList<>();
        public String askAnswer;

        public Msg(String role, String text) {
            this(role, text, null, null);
        }

        public Msg(String role, String text, String detail, String kind) {
            this.role = role;
            this.text = text;
            this.detail = detail;
            this.kind = kind;
            this.completed = !"step".equals(role);
        }
    }

    public String id = UUID.randomUUID().toString();
    public String name;
    public long created = System.currentTimeMillis();
    /** 最近一次活跃时间（会话列表排序用）。 */
    public long updated = System.currentTimeMillis();
    /** 置顶会话。 */
    public boolean pinned;
    /** 会话统计：模型/工具耗时、TTFT、token 累计。 */
    public long modelMs;
    public long toolMs;
    public long ttftSum;
    public int ttftCount;
    public long tokPrompt;
    public long tokCompletion;
    public long tokCached;
    public final List<Msg> messages = new ArrayList<>();
    /** OpenAI chat 协议消息（user/assistant/tool），直接作为请求体的一部分。 */
    public final JSONArray history = new JSONArray();

    public ChatSession() {
    }

    public ChatSession(String name) {
        this.name = name;
    }

    public void add(String role, String text) {
        synchronized (ChatStore.LOCK) {
            messages.add(new Msg(role, text));
            updated = System.currentTimeMillis();
        }
    }

    public void add(Msg m) {
        synchronized (ChatStore.LOCK) {
            messages.add(m);
            updated = System.currentTimeMillis();
        }
    }

    /** /clear 用：清空协议历史，保留会话本身。 */
    public void clearHistory() {
        synchronized (ChatStore.LOCK) {
            while (history.length() > 0) {
                history.remove(0);
            }
        }
    }

    /** 存档时只保留最近 1000 条展示消息，避免超长会话序列化卡顿。 */
    private static final int SAVE_MSG_CAP = 1000;

    public JSONObject toJson() throws JSONException {
        JSONObject o = new JSONObject();
        o.put("id", id);
        o.put("name", name);
        o.put("created", created);
        o.put("updated", updated);
        o.put("pinned", pinned);
        JSONArray ms = new JSONArray();
        int from = Math.max(0, messages.size() - SAVE_MSG_CAP);
        for (int mi = from; mi < messages.size(); mi++) {
            Msg m = messages.get(mi);
            JSONObject mo = new JSONObject().put("role", m.role).put("text", m.text);
            if (m.detail != null) mo.put("detail", m.detail);
            if (m.kind != null) mo.put("kind", m.kind);
            if (!m.images.isEmpty()) mo.put("images", new JSONArray(m.images));
            if (!m.tasks.isEmpty()) {
                JSONArray ts = new JSONArray();
                for (Msg.TaskItem t : m.tasks) {
                    ts.put(new JSONObject().put("title", t.title).put("status", t.status));
                }
                mo.put("tasks", ts);
            }
            if (m.question != null) mo.put("question", m.question);
            if (!m.askOptions.isEmpty()) {
                JSONArray os = new JSONArray();
                for (Msg.AskOption opt : m.askOptions) {
                    os.put(new JSONObject().put("label", opt.label)
                            .put("desc", opt.desc).put("recommended", opt.recommended));
                }
                mo.put("options", os);
            }
            if (m.askAnswer != null) mo.put("answer", m.askAnswer);
            mo.put("completed", m.completed);
            ms.put(mo);
        }
        o.put("messages", ms);
        o.put("history", history);
        o.put("modelMs", modelMs);
        o.put("toolMs", toolMs);
        o.put("ttftSum", ttftSum);
        o.put("ttftCount", ttftCount);
        o.put("tokPrompt", tokPrompt);
        o.put("tokCompletion", tokCompletion);
        o.put("tokCached", tokCached);
        return o;
    }

    public static ChatSession fromJson(JSONObject o) throws JSONException {
        ChatSession s = new ChatSession();
        s.id = o.optString("id", s.id);
        s.name = o.optString("name", "会话");
        s.created = o.optLong("created", System.currentTimeMillis());
        s.updated = o.optLong("updated", s.created);
        s.pinned = o.optBoolean("pinned", false);
        JSONArray ms = o.optJSONArray("messages");
        if (ms != null) {
            for (int i = 0; i < ms.length(); i++) {
                JSONObject m = ms.getJSONObject(i);
                ChatSession.Msg msg = new ChatSession.Msg(m.optString("role", "info"),
                        m.optString("text", ""),
                        m.has("detail") ? m.optString("detail") : null,
                        m.has("kind") ? m.optString("kind") : null);
                // 旧存档 step 无 completed 字段：视为未完成
                msg.completed = m.optBoolean("completed", !"step".equals(msg.role));
                JSONArray imgs = m.optJSONArray("images");
                if (imgs != null) {
                    for (int j = 0; j < imgs.length(); j++) {
                        String p = imgs.optString(j, "");
                        if (!p.isEmpty()) msg.images.add(p);
                    }
                }
                JSONArray ts = m.optJSONArray("tasks");
                if (ts != null) {
                    for (int j = 0; j < ts.length(); j++) {
                        JSONObject t = ts.optJSONObject(j);
                        if (t != null) msg.tasks.add(new Msg.TaskItem(
                                t.optString("title", ""), t.optString("status", "pending")));
                    }
                }
                if (m.has("question")) msg.question = m.optString("question", null);
                JSONArray os = m.optJSONArray("options");
                if (os != null) {
                    for (int j = 0; j < os.length(); j++) {
                        JSONObject opt = os.optJSONObject(j);
                        if (opt != null) msg.askOptions.add(new Msg.AskOption(
                                opt.optString("label", ""), opt.optString("desc", ""),
                                opt.optBoolean("recommended", false)));
                    }
                }
                if (m.has("answer")) msg.askAnswer = m.optString("answer", null);
                s.messages.add(msg);
            }
        }
        JSONArray h = o.optJSONArray("history");
        if (h != null) {
            for (int i = 0; i < h.length(); i++) {
                s.history.put(h.get(i));
            }
        }
        s.modelMs = o.optLong("modelMs", 0);
        s.toolMs = o.optLong("toolMs", 0);
        s.ttftSum = o.optLong("ttftSum", 0);
        s.ttftCount = o.optInt("ttftCount", 0);
        s.tokPrompt = o.optLong("tokPrompt", 0);
        s.tokCompletion = o.optLong("tokCompletion", 0);
        s.tokCached = o.optLong("tokCached", 0);
        return s;
    }
}
