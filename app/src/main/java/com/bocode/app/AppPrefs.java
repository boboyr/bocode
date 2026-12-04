package com.bocode.app;

import android.content.Context;
import android.content.SharedPreferences;

/** 应用级偏好：主题、工作区、子 agent/代理、图片/视频模型、网页搜索。 */
public final class AppPrefs {

    public static final String DEFAULT_WORKSPACE = "/sdcard/bocode";

    private AppPrefs() {
    }

    static SharedPreferences sp(Context ctx) {
        return ctx.getSharedPreferences("app", Context.MODE_PRIVATE);
    }

    // ---------------------------------------------------------------- 主题

    public static boolean light(Context ctx) {
        return !"dark".equals(sp(ctx).getString("theme", "light"));
    }

    public static void setLight(Context ctx, boolean light) {
        sp(ctx).edit().putString("theme", light ? "light" : "dark").apply();
    }

    // -------------------------------------------------------------- 工作区

    public static String workspace(Context ctx) {
        SharedPreferences p = sp(ctx);
        String cur = p.getString("workspace", DEFAULT_WORKSPACE);
        // 旧默认 /sdcard 一次性迁移到 /sdcard/bocode（用户自己选过的其他路径不动）
        if ("/sdcard".equals(cur) && !p.getBoolean("ws_bocode_migrated", false)) {
            p.edit().putString("workspace", DEFAULT_WORKSPACE)
                    .putBoolean("ws_bocode_migrated", true).apply();
            return DEFAULT_WORKSPACE;
        }
        if (!p.getBoolean("ws_bocode_migrated", false)) {
            p.edit().putBoolean("ws_bocode_migrated", true).apply();
        }
        return cur;
    }

    public static void setWorkspace(Context ctx, String path) {
        sp(ctx).edit().putString("workspace", path).apply();
    }

    /**
     * 工作区列表 JSON：[{"name","path","internal"}]。
     * 首次使用时用当前工作区生成一条默认记录。
     */
    public static String workspaces(Context ctx) {
        String raw = sp(ctx).getString("workspaces", "");
        if (raw != null && !raw.trim().isEmpty()) return raw;
        String cur = workspace(ctx);
        String name = new java.io.File(cur).getName();
        if (name == null || name.isEmpty()) name = "bocode";
        return "[{\"name\":\"" + name.replace("\\", "\\\\").replace("\"", "\\\"")
                + "\",\"path\":\"" + cur.replace("\\", "\\\\").replace("\"", "\\\"")
                + "\",\"internal\":false}]";
    }

    public static void setWorkspaces(Context ctx, String json) {
        sp(ctx).edit().putString("workspaces", json == null ? "" : json).apply();
    }

    // ---------------------------------------------------- 子 agent / 子代理

    public static boolean subAgentOn(Context ctx) {
        return sp(ctx).getBoolean("subagent_on", true);
    }

    public static void setSubAgentOn(Context ctx, boolean on) {
        sp(ctx).edit().putBoolean("subagent_on", on).apply();
    }

    public static String subAgentModel(Context ctx) {
        return sp(ctx).getString("subagent_model", "");
    }

    public static void setSubAgentModel(Context ctx, String id) {
        sp(ctx).edit().putString("subagent_model", id).apply();
    }

    public static boolean proxyOn(Context ctx) {
        return sp(ctx).getBoolean("proxy_on", true);
    }

    public static void setProxyOn(Context ctx, boolean on) {
        sp(ctx).edit().putBoolean("proxy_on", on).apply();
    }

    public static String proxyModel(Context ctx) {
        return sp(ctx).getString("proxy_model", "");
    }

    public static void setProxyModel(Context ctx, String id) {
        sp(ctx).edit().putString("proxy_model", id).apply();
    }

    // ------------------------------------------------- 图片 / 视频模型

    public static String imageModel(Context ctx) {
        return sp(ctx).getString("image_model", "");
    }

    public static void setImageModel(Context ctx, String id) {
        sp(ctx).edit().putString("image_model", id).apply();
    }

    public static String videoModel(Context ctx) {
        return sp(ctx).getString("video_model", "");
    }

    public static void setVideoModel(Context ctx, String id) {
        sp(ctx).edit().putString("video_model", id).apply();
    }

    // ------------------------------------------- 更多按用途划分的模型

    public static String imageGenModel(Context ctx) {
        return sp(ctx).getString("image_gen_model", "");
    }

    public static void setImageGenModel(Context ctx, String id) {
        sp(ctx).edit().putString("image_gen_model", id).apply();
    }

    public static String videoGenModel(Context ctx) {
        return sp(ctx).getString("video_gen_model", "");
    }

    public static void setVideoGenModel(Context ctx, String id) {
        sp(ctx).edit().putString("video_gen_model", id).apply();
    }

    public static String audioInModel(Context ctx) {
        return sp(ctx).getString("audio_in_model", "");
    }

    public static void setAudioInModel(Context ctx, String id) {
        sp(ctx).edit().putString("audio_in_model", id).apply();
    }

    public static String audioOutModel(Context ctx) {
        return sp(ctx).getString("audio_out_model", "");
    }

    public static void setAudioOutModel(Context ctx, String id) {
        sp(ctx).edit().putString("audio_out_model", id).apply();
    }

    public static String titleModel(Context ctx) {
        return sp(ctx).getString("title_model", "");
    }

    public static void setTitleModel(Context ctx, String id) {
        sp(ctx).edit().putString("title_model", id).apply();
    }

    public static String compactModel(Context ctx) {
        return sp(ctx).getString("compact_model", "");
    }

    public static void setCompactModel(Context ctx, String id) {
        sp(ctx).edit().putString("compact_model", id).apply();
    }

    /** 技能进化模型（对话中自动完善技能）。 */
    public static String skillEvolveModel(Context ctx) {
        return sp(ctx).getString("skill_evolve_model", "");
    }

    public static void setSkillEvolveModel(Context ctx, String id) {
        sp(ctx).edit().putString("skill_evolve_model", id).apply();
    }

    /** 记忆整理模型。 */
    public static String memoryModel(Context ctx) {
        return sp(ctx).getString("memory_model", "");
    }

    public static void setMemoryModel(Context ctx, String id) {
        sp(ctx).edit().putString("memory_model", id).apply();
    }

    /** 当前选中的 SSH 工作区（空 = 本地工作区）。 */
    public static String sshWorkspace(Context ctx) {
        return sp(ctx).getString("ssh_workspace", "");
    }

    public static void setSshWorkspace(Context ctx, String name) {
        sp(ctx).edit().putString("ssh_workspace", name == null ? "" : name).apply();
    }

    /** 选中的 SSH 工作区路径（空 = 连接家目录）。 */
    public static String sshWorkspacePath(Context ctx) {
        return sp(ctx).getString("ssh_workspace_path", "");
    }

    public static void setSshWorkspacePath(Context ctx, String path) {
        sp(ctx).edit().putString("ssh_workspace_path", path == null ? "" : path).apply();
    }

    // ------------------------------------------------------------ 网页搜索

    public static String searchBackend(Context ctx) {
        return sp(ctx).getString("search_backend", "bing_rss");
    }

    public static void setSearchBackend(Context ctx, String id) {
        sp(ctx).edit().putString("search_backend", id).apply();
    }

    public static String searchKey(Context ctx) {
        return sp(ctx).getString("search_key", "");
    }

    public static void setSearchKey(Context ctx, String key) {
        sp(ctx).edit().putString("search_key", key).apply();
    }

    /** 自定义搜索 URL 模板，{q} 为占位符。 */
    public static String searchUrl(Context ctx) {
        return sp(ctx).getString("search_url", "");
    }

    public static void setSearchUrl(Context ctx, String url) {
        sp(ctx).edit().putString("search_url", url).apply();
    }
    // ------------------------------------------------------------ 多 Key 轮换

    /** 当前生效的 Key 下标（401/403/429 自动切换后由内核回报保存）。 */
    public static int keyIndex(Context ctx) {
        return sp(ctx).getInt("key_index", 0);
    }

    public static void setKeyIndex(Context ctx, int index) {
        sp(ctx).edit().putInt("key_index", index).apply();
    }

    // ------------------------------------------------------------ 自动压缩阈值

    /** 上下文用量达到模型输入的百分之多少时自动压缩（1-100，默认 90）。 */
    public static int compactPct(Context ctx) {
        SharedPreferences p = sp(ctx);
        if (!p.getBoolean("compact_migrated_90", false)) {
            p.edit().putInt("compact_pct", 90)
                    .putBoolean("compact_migrated_90", true).apply();
            return 90;
        }
        return p.getInt("compact_pct", 90);
    }

    public static void setCompactPct(Context ctx, int pct) {
        sp(ctx).edit().putInt("compact_pct", Math.max(1, Math.min(100, pct))).apply();
    }

    // ------------------------------------------------------------ 自定义子代理

    /** 自定义子代理 JSON 数组：[{"name","desc","prompt","model","scope","proj",…}]。 */
    public static String subAgents(Context ctx) {
        return sp(ctx).getString("sub_agents", "[]");
    }

    public static void setSubAgents(Context ctx, String json) {
        sp(ctx).edit().putString("sub_agents", json).apply();
    }

    /** 子代理是否适用于当前工作区：全局始终可见，项目级需匹配当前项目键。 */
    public static boolean agentVisible(Context ctx, org.json.JSONObject a) {
        if (a == null) return false;
        String scope = a.optString("scope", "global");
        if (!"project".equals(scope)) return true;
        return Prompts.scopeKey(ctx).equals(a.optString("proj", ""));
    }

    // ------------------------------------------------------ 智能体团队协作

    /** 智能体团队协作开关：负责人分派任务给成员并汇总进展。 */
    public static boolean teamOn(Context ctx) {
        return sp(ctx).getBoolean("team_on", false);
    }

    public static void setTeamOn(Context ctx, boolean on) {
        sp(ctx).edit().putBoolean("team_on", on).apply();
    }

    /**
     * 智能体团队 JSON：{"name":"团队名","prompt":"负责人提示词",
     * "members":[{"name","desc","prompt","model"}]}；未创建时为空串。
     */
    public static String agentTeam(Context ctx) {
        return sp(ctx).getString("agent_team", "");
    }

    public static void setAgentTeam(Context ctx, String json) {
        sp(ctx).edit().putString("agent_team", json == null ? "" : json).apply();
    }

    // ------------------------------------------------------------ 后台与保活

    public static boolean keepAliveOn(Context ctx) {
        return sp(ctx).getBoolean("keep_alive", true);
    }

    public static void setKeepAliveOn(Context ctx, boolean on) {
        sp(ctx).edit().putBoolean("keep_alive", on).apply();
    }

    public static boolean keepScreenOn(Context ctx) {
        return sp(ctx).getBoolean("keep_screen_on", false);
    }

    public static void setKeepScreenOn(Context ctx, boolean on) {
        sp(ctx).edit().putBoolean("keep_screen_on", on).apply();
    }

    public static boolean notifyDoneOn(Context ctx) {
        return sp(ctx).getBoolean("notify_done", true);
    }

    public static void setNotifyDoneOn(Context ctx, boolean on) {
        sp(ctx).edit().putBoolean("notify_done", on).apply();
    }

    // ------------------------------------------------------ 工具步骤展示

    /** 「执行工具 N 次」分组默认自动展开。 */
    public static boolean autoExpandSteps(Context ctx) {
        return sp(ctx).getBoolean("steps_auto_expand", true);
    }

    public static void setAutoExpandSteps(Context ctx, boolean on) {
        sp(ctx).edit().putBoolean("steps_auto_expand", on).apply();
    }

    /** 展开步骤时直接显示工具输出（详细模式）。 */
    public static boolean stepDetail(Context ctx) {
        return sp(ctx).getBoolean("steps_detail", false);
    }

    public static void setStepDetail(Context ctx, boolean on) {
        sp(ctx).edit().putBoolean("steps_detail", on).apply();
    }

    // ------------------------------------------------------ 运行中发消息

    /** true = 插话发送（立即打断当前任务），false = 排队发送。 */
    public static boolean steerWhileBusy(Context ctx) {
        return !"queue".equals(sp(ctx).getString("busy_send", "steer"));
    }

    public static void setSteerWhileBusy(Context ctx, boolean steer) {
        sp(ctx).edit().putString("busy_send", steer ? "steer" : "queue").apply();
    }

    // ------------------------------------------------------ Skill 自进化

    /** 回合结束后自动分析可复用经验并创建/更新 Skill。 */
    public static boolean skillEvolveOn(Context ctx) {
        return sp(ctx).getBoolean("skill_evolve", true);
    }

    public static void setSkillEvolveOn(Context ctx, boolean on) {
        sp(ctx).edit().putBoolean("skill_evolve", on).apply();
    }

    // ------------------------------------------------------ 无障碍悬浮菜单

    /** 无障碍服务开启时，在屏幕右侧常驻悬浮菜单。 */
    public static boolean floatingMenuOn(Context ctx) {
        return sp(ctx).getBoolean("floating_menu", true);
    }

    public static void setFloatingMenuOn(Context ctx, boolean on) {
        sp(ctx).edit().putBoolean("floating_menu", on).apply();
    }

    /** 悬浮菜单的「开/关」状态（关时图标保留，点击不展开）。 */
    public static boolean floatingMenuActive(Context ctx) {
        return sp(ctx).getBoolean("floating_active", true);
    }

    public static void setFloatingMenuActive(Context ctx, boolean on) {
        sp(ctx).edit().putBoolean("floating_active", on).apply();
    }
}
