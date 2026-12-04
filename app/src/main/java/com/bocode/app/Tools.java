package com.bocode.app;

import android.content.Context;

import org.json.JSONArray;
import org.json.JSONObject;

/**
 * 工具执行的分发器：Go 内核发出 tool_call 后由 Java 侧执行真正的工具
 * （需要应用环境：终端 $USR 链接农场、SSH、MCP、记忆、搜索、无障碍设备控制）。
 */
public final class Tools {

    /** 单条工具执行超时（秒）。 */
    public static final int TOOL_TIMEOUT_SEC = 60;

    private Tools() {
    }

    /** 只收最终文本的静默监听（子 agent 用）。 */
    public static final class Silent implements GoAgent.Listener {
        final StringBuilder text = new StringBuilder();
        String error;

        @Override public void onAssistantDelta(String p) { }
        @Override public void onReasoningDelta(String p) { }
        @Override public void onFirstToken(long ms) { }
        @Override public void onToolCall(String c) { }
        @Override public void onToolResult(String o) { }
        @Override public void onAssistant(String t) { text.setLength(0); text.append(t); }
        @Override public void onCancelled() { }
        @Override public void onError(String m) { error = m; }
        @Override public void onUsage(JSONObject u, long ms) { }
        @Override public void onNotice(String t) { }
    }

    public static boolean known(String name) {
        return "run_command".equals(name) || "ssh_run".equals(name)
                || "save_memory".equals(name) || "web_search".equals(name)
                || "image_understand".equals(name) || "delegate_task".equals(name)
                || "proxy_task".equals(name) || name.startsWith("mcp__")
                || name.startsWith("agent_") || name.startsWith("device_")
                || "virtual_screen".equals(name) || "update_tasks".equals(name)
                || "load_skill".equals(name) || "ask_user".equals(name);
    }

    /** 执行前需要用户确认的工具。 */
    public static boolean needsConfirm(String name) {
        return "run_command".equals(name) || "ssh_run".equals(name)
                || "save_memory".equals(name) || name.startsWith("mcp__");
    }

    /**
     * 执行一条工具调用，返回放进协议历史的结果文本。
     * 未知工具 / 用户拒绝也返回对应说明（保持协议历史合法）。
     */
    public static String dispatch(Context ctx, String name, JSONObject args,
                                  String preview, GoAgent.Confirmer confirmer,
                                  GoAgent.CancelToken token, int depth) {
        if (!known(name)) {
            return "(未知工具: " + name + ")";
        }
        if (needsConfirm(name) && confirmer != null && !confirmer.confirm(preview)) {
            return "（用户拒绝执行）";
        }
        switch (name) {
            case "run_command": {
                String command = args.optString("command", "").trim();
                if (command.isEmpty()) return "(空命令)";
                String out = ShellExec.exec(ctx, command, TOOL_TIMEOUT_SEC, token);
                return withMissingToolHint(out, true);
            }
            case "ssh_run": {
                String command = args.optString("command", "").trim();
                Ssh.Conn conn = Ssh.find(Ssh.list(ctx), args.optString("connection", ""));
                if (conn == null) return "（没有该 SSH 连接）";
                if (command.isEmpty()) return "(空命令)";
                String out = Ssh.exec(conn, command, TOOL_TIMEOUT_SEC);
                return withMissingToolHint(out, false);
            }
            case "save_memory": {
                String scope = args.optString("scope", "global");
                String text = args.optString("text", "");
                if (text.trim().isEmpty()) return "（记忆内容为空）";
                boolean project = "project".equals(scope);
                MemoryStore.append(ctx, project ? MemoryStore.SCOPE_PROJECT
                        : MemoryStore.SCOPE_GLOBAL, text);
                return "已保存到" + (project ? "项目" : "全局") + "记忆";
            }
            case "web_search": {
                String query = args.optString("query", "").trim();
                return query.isEmpty() ? "(空查询)" : WebSearch.search(ctx, query);
            }
            case "image_understand":
                return GoAgent.imageUnderstand(ctx, args.optString("path", ""),
                        args.optString("question", ""), token);
            case "load_skill": {
                String skillName = args.optString("name", "").trim();
                if (skillName.isEmpty()) return "(技能名为空)";
                String body = Skills.readContent(ctx, skillName);
                return body == null || body.trim().isEmpty()
                        ? "(没有这个技能: " + skillName + ")" : body;
            }
            case "delegate_task": {
                String task = args.optString("task", "").trim();
                return task.isEmpty() ? "(空任务)"
                        : GoAgent.runNested(ctx, task, AppPrefs.subAgentModel(ctx),
                        depth + 1, token, confirmer);
            }
            case "proxy_task": {
                String task = args.optString("task", "").trim();
                return task.isEmpty() ? "(空任务)"
                        : GoAgent.runNested(ctx, task, AppPrefs.proxyModel(ctx),
                        depth + 1, token, confirmer);
            }
            default:
                if (name.startsWith("agent_")) {
                    return runCustomAgent(ctx, name, args, depth, token, confirmer);
                }
                if (name.startsWith("device_")) {
                    return DeviceTools.dispatch(ctx, name, args);
                }
                if ("virtual_screen".equals(name)) {
                    return VirtualScreen.dispatch(ctx, args);
                }
                return Mcp.callToolByWire(ctx, name, args);
        }
    }

    /** 命令缺失时追加安装提示，引导模型自动补齐工具链而不是放弃。 */
    private static String withMissingToolHint(String out, boolean local) {
        if (out == null) return "";
        String low = out.toLowerCase(java.util.Locale.ROOT);
        boolean missing = low.contains("command not found")
                || low.contains("not found")
                || low.contains("no such file or directory")
                || low.contains("is not recognized");
        if (!missing) return out;
        if (local) {
            return out + "\n\n[bocode] 检测到命令/工具缺失：可尝试 pkg install -y <包名> 或 "
                    + "apt-get update && apt-get install -y <包名>；仍不行就用 curl/wget 下载官方二进制，"
                    + "或改用合适的 SSH 环境执行。";
        }
        return out + "\n\n[bocode] 远端缺少命令/工具：按远端系统用 apt/yum/dnf/apk/pkg install 安装，"
                + "或用官方安装脚本、curl/wget、pip/npm/cargo/go install；必要时改用其他环境。";
    }

    /** 自定义子代理（设置里手动添加）：按清洗名查找，用它的提示词与模型跑子任务。 */
    private static String runCustomAgent(Context ctx, String wire, JSONObject args,
                                         int depth, GoAgent.CancelToken token,
                                         GoAgent.Confirmer confirmer) {
        String shortName = wire.substring("agent_".length());
        JSONObject agent = findCustomAgent(ctx, shortName);
        if (agent == null) {
            return "(没有这个子代理: " + shortName + ")";
        }
        String task = args.optString("task", "").trim();
        if (task.isEmpty()) return "(空任务)";
        String prompt = agent.optString("prompt", "").trim();
        String sys = GoAgent.subAgentPrompt(ctx, agent, prompt);
        // 默认权限：完全权限时不再逐条确认；每次确认则沿用父会话的确认弹窗
        GoAgent.Confirmer subConfirmer = "confirm".equals(agent.optString("perm", "full"))
                ? confirmer : cmd -> true;
        return GoAgent.runNestedWith(ctx, task,
                sys.trim().isEmpty() ? null : sys,
                agent.optString("model", "").trim(),
                depth + 1, token, subConfirmer,
                agent.optString("think", "").trim());
    }

    /** 在自定义子代理配置里按清洗后的名字查找（仅当前项目可见的）。 */
    private static JSONObject findCustomAgent(Context ctx, String shortName) {
        try {
            JSONArray arr = new JSONArray(AppPrefs.subAgents(ctx));
            for (int i = 0; i < arr.length(); i++) {
                JSONObject a = arr.optJSONObject(i);
                if (a == null || !AppPrefs.agentVisible(ctx, a)) continue;
                String name = a.optString("name", "").trim();
                if (!name.isEmpty() && sanitize(name).equals(shortName)) {
                    return a;
                }
            }
        } catch (Exception ignored) {
        }
        return null;
    }

    /** 工具名清洗：保留字母数字下划线，小写。 */
    private static String sanitize(String name) {
        StringBuilder b = new StringBuilder();
        for (char c : name.toLowerCase().toCharArray()) {
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
                b.append(c);
            } else if (c == '-') {
                b.append('_');
            }
        }
        return b.toString();
    }
}
