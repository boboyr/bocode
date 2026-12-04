package com.bocode.app;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.os.Handler;
import android.os.Looper;
import android.util.Base64;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Go agent 内核的宿主：以子进程方式运行随 APK 打包的原生可执行文件
 * （nativeLibraryDir/libagentcore.so），通过 stdin/stdout 的行式 JSON
 * 协议驱动「SSE 流式 + 工具循环」的完整对话回合。
 *
 * <p>线程模型：调用方（worker 线程）进入 {@link #send} 后同步读取内核事件；
 * UI 回调统一切主线程；tool_call 事件就地执行（可阻塞等待确认弹窗），
 * 结果写回内核后继续读取，直到 turn_done / cancelled。
 */
public final class GoAgent {

    private static final String TAG = "GoAgent";
    private static final int IMAGE_BUDGET = 3;
    private static final int IMAGE_MAX_BYTES = 4 * 1024 * 1024;
    private static final int HISTORY_MSG_CAP = 60;
    private static final Pattern AT_PATH =
            Pattern.compile("@([^\\s@，。；;：:）)】\\]]+)");

    private GoAgent() {
    }

    // ------------------------------------------------------------ 协议类型

    /** 权限模式为「每次确认」时，由界面弹窗决定是否放行这条命令。 */
    public interface Confirmer {
        boolean confirm(String command);
    }

    /** 一次对话回合的取消句柄：结束正在跑的命令并通知内核停止。 */
    public static final class CancelToken {        private volatile boolean cancelled;
        private volatile Process process;

        public void cancel() {
            cancelled = true;
            Process pr = process;
            if (pr != null) pr.destroy();
        }

        public boolean isCancelled() {
            return cancelled;
        }

        void setProcess(Process pr) {
            process = pr;
        }
    }

    public interface Listener {
        void onAssistantDelta(String partial);

        void onReasoningDelta(String partial);

        /** 本轮首个 token 到达的耗时（毫秒）。 */
        void onFirstToken(long elapsedMs);

        void onToolCall(String command);

        /** 带动作类型的工具步骤（read/edit/command/search/app/device/mcp…）。 */
        default void onToolCall(String command, String kind) {
            onToolCall(command);
        }

        void onToolResult(String output);

        void onAssistant(String text);

        void onCancelled();

        void onError(String message);

        /** 每次请求结束后的 token 用量。 */
        void onUsage(JSONObject usage, long elapsedMs);

        /** 重试等临时提示。 */
        void onNotice(String text);

        /** 模型更新任务清单（update_tasks 工具）。 */
        default void onTasks(JSONArray tasks) {
        }

        /**
         * 模型询问方案（ask_user 工具）。在后台线程调用，必须阻塞到用户作答；
         * 返回用户的选择文字，直接作为工具结果回填给模型。
         */
        default String onAsk(String question, JSONArray options) {
            return "（用户没有作答）";
        }
    }

    // ------------------------------------------------------------ 系统提示词

    public static String buildSystemPrompt(Context ctx) {
        String base = Prompts.build(ctx);
        return base + Prompts.projectRulesSection(ctx)
                + MemoryStore.promptSection(ctx) + Ssh.promptSection(ctx)
                + Skills.promptSection(ctx) + Mcp.promptSection(ctx) + teamSection(ctx)
                + "\n当前工作区：" + Workspace.path(ctx)
                + "（shell 命令在此目录执行；应用 Home 也可访问）。"
                + "\n需要资料时可用 web_search；查看工作区图片用 image_understand。\n";
    }

    /** 子代理轻量基线：只讲工具用法、路径约定与产出要求，省 Token。 */
    private static final String SUBAGENT_BASELINE =
            "你是 bocode 的子代理，独立完成交给你的子任务。"
                    + "用工具读写文件、执行命令；命令在当前工作区执行，路径参数用相对路径或绝对路径。"
                    + "先弄清现状再动手，完成后简洁报告：做了什么、关键改动/路径、验证结果与未完成事项。"
                    + "不要反问，除非任务确实缺关键信息。";

    /** 按子代理的「注入提示词」开关拼系统提示词。 */
    public static String subAgentPrompt(Context ctx, org.json.JSONObject agent,
                                        String basePrompt) {
        boolean generic = agent.optBoolean("inject_generic", false);
        boolean baseline = agent.optBoolean("inject_baseline", true);
        StringBuilder sb = new StringBuilder();
        if (generic) {
            // 完整通用规则已包含技能/记忆/规则，避免重复注入
            sb.append(buildSystemPrompt(ctx));
        } else if (baseline) {
            sb.append(SUBAGENT_BASELINE)
                    .append("\n当前工作区：").append(Workspace.path(ctx)).append('\n');
            if (agent.optBoolean("inject_skills", true)) {
                sb.append(Skills.promptSection(ctx));
            }
            if (agent.optBoolean("inject_memory", true)) {
                sb.append(MemoryStore.promptSection(ctx));
            }
            if (agent.optBoolean("inject_rules", true)) {
                sb.append(Prompts.projectRulesSection(ctx));
            }
        }
        String extra = basePrompt == null ? "" : basePrompt.trim();
        if (!extra.isEmpty()) sb.append('\n').append(extra).append('\n');
        return sb.toString();
    }

    /** 解析当前智能体团队（未创建返回 null）。 */
    public static JSONObject team(Context ctx) {
        if (!AppPrefs.teamOn(ctx)) return null;
        String raw = AppPrefs.agentTeam(ctx);
        if (raw == null || raw.trim().isEmpty()) return null;
        try {
            JSONObject o = new JSONObject(raw);
            JSONArray members = o.optJSONArray("members");
            return members == null || members.length() == 0 ? null : o;
        } catch (JSONException e) {
            return null;
        }
    }

    /** 团队协作提示词：负责人分派成员、汇总进展。 */
    private static String teamSection(Context ctx) {
        JSONObject team = team(ctx);
        if (team == null) return "";
        StringBuilder sb = new StringBuilder();
        sb.append("\n你现在是一个智能体团队的负责人「")
                .append(team.optString("name", "团队"))
                .append("」。团队协作方式：先拆分任务并用 update_tasks 列出清单，")
                .append("再把每个子任务用对应的 agent_<成员> 工具（或 delegate_task）交给成员执行，")
                .append("等待结果后汇总；成员失败或结果不完整时重新分派。成员：\n");
        JSONArray members = team.optJSONArray("members");
        for (int i = 0; i < members.length(); i++) {
            JSONObject m = members.optJSONObject(i);
            if (m == null) continue;
            sb.append("- ").append(m.optString("name", "")).append("：")
                    .append(m.optString("desc", "通用"))
                    .append("（工具名 agent_").append(sanitizeKeep(m.optString("name", "")))
                    .append("）\n");
        }
        String leaderPrompt = team.optString("prompt", "").trim();
        if (!leaderPrompt.isEmpty()) sb.append("负责人额外要求：").append(leaderPrompt).append('\n');
        return sb.toString();
    }

    /** 与内核一致的名称清洗规则（生成 agent_<名> 工具名用）。 */
    private static String sanitizeKeep(String name) {
        StringBuilder b = new StringBuilder();
        for (char c : (name == null ? "" : name).toLowerCase().toCharArray()) {
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
                b.append(c);
            } else if (c == '-') {
                b.append('_');
            }
        }
        return b.toString();
    }

    public static boolean isEnabled(Context ctx) {
        return ModelPrefs.isEnabled(ModelPrefs.load(ctx));
    }

    public static SharedPreferences prefs(Context ctx) {
        return ctx.getSharedPreferences("api", Context.MODE_PRIVATE);
    }

    /** 内核描述（关于页 / 统计用）。 */
    public static String kernelLabel(Context ctx) {
        return available(ctx) ? "Go 内核 " + version(ctx) : "内核缺失";
    }

    public static boolean available(Context ctx) {
        File f = kernelFile(ctx);
        return f != null && f.isFile() && f.canExecute();
    }

    private static File kernelFile(Context ctx) {
        try {
            return new File(ctx.getApplicationInfo().nativeLibraryDir, "libagentcore.so");
        } catch (Throwable t) {
            return null;
        }
    }

    /** 内核自我报告的 Go 版本（hello 事件），用于关于页展示。 */
    private static volatile String goVersion;

    public static String version(Context ctx) {
        if (goVersion == null && available(ctx)) {
            // 尚未运行过时拉起一次：读到 hello 即退出
            try {
                Process p = spawn(ctx);
                BufferedReader r = new BufferedReader(
                        new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8));
                String line = r.readLine();
                p.destroy();
                if (line != null) {
                    parseHello(line);
                }
            } catch (Throwable ignored) {
            }
        }
        return goVersion == null ? "Go" : goVersion;
    }

    private static void parseHello(String line) {
        try {
            JSONObject o = new JSONObject(line);
            if ("hello".equals(o.optString("type"))) {
                String g = o.optString("go", "");
                if (!g.isEmpty()) goVersion = g;
            }
        } catch (JSONException ignored) {
        }
    }

    private static Process spawn(Context ctx) throws IOException {
        File errLog = new File(ctx.getFilesDir(), "agentcore-err.log");
        return new ProcessBuilder(kernelFile(ctx).getAbsolutePath())
                .redirectError(ProcessBuilder.Redirect.appendTo(errLog))
                .start();
    }

    private static void writeLine(Process p, String json) throws IOException {
        p.getOutputStream().write((json + "\n").getBytes(StandardCharsets.UTF_8));
        p.getOutputStream().flush();
    }

    // ---------------------------------------------------------------- 发送回合

    public static void send(Context ctx, ChatSession session, GoAgent.Listener listener,
                            GoAgent.CancelToken token, GoAgent.Confirmer confirmer) {
        send(ctx, session, listener, token, confirmer, 0, null, null);
    }

    /** 在调用方线程（后台）跑完整个工具循环；回调统一切到主线程。 */
    public static void send(Context ctx, ChatSession session, GoAgent.Listener listener,
                            GoAgent.CancelToken token, GoAgent.Confirmer confirmer,
                            int depth, String systemOverride, String modelOverride) {
        send(ctx, session, listener, token, confirmer, depth, systemOverride, modelOverride, null);
    }

    /** effortOverride：本次回合的推理强度（子代理可单独指定），空则用供应商配置。 */
    public static void send(Context ctx, ChatSession session, GoAgent.Listener listener,
                            GoAgent.CancelToken token, GoAgent.Confirmer confirmer,
                            int depth, String systemOverride, String modelOverride,
                            String effortOverride) {
        Handler ui = new Handler(Looper.getMainLooper());
        GoAgent.Listener l = new GoAgent.Listener() {
            @Override public void onAssistantDelta(String p) { ui.post(() -> listener.onAssistantDelta(p)); }
            @Override public void onReasoningDelta(String p) { ui.post(() -> listener.onReasoningDelta(p)); }
            @Override public void onFirstToken(long ms) { ui.post(() -> listener.onFirstToken(ms)); }
            @Override public void onToolCall(String c) { ui.post(() -> listener.onToolCall(c)); }
            @Override public void onToolCall(String c, String kind) {
                ui.post(() -> listener.onToolCall(c, kind));
            }
            @Override public void onToolResult(String o) { ui.post(() -> listener.onToolResult(o)); }
            @Override public void onAssistant(String t) { ui.post(() -> listener.onAssistant(t)); }
            @Override public void onCancelled() { ui.post(listener::onCancelled); }
            @Override public void onError(String m) { ui.post(() -> listener.onError(m)); }
            @Override public void onUsage(JSONObject u, long ms) { ui.post(() -> listener.onUsage(u, ms)); }
            @Override public void onNotice(String t) { ui.post(() -> listener.onNotice(t)); }
        };
        Process p = null;
        try {
            p = spawn(ctx);
            liveOut = p.getOutputStream();
            final Process fp = p;
            // 取消看门狗：token.cancel 后强杀内核，解除阻塞中的 stdout 读取
            Thread watchdog = new Thread(() -> {
                while (!token.isCancelled()) {
                    try {
                        Thread.sleep(100);
                    } catch (InterruptedException e) {
                        return;
                    }
                    try {
                        fp.exitValue();
                        return; // 进程已自行退出
                    } catch (IllegalThreadStateException alive) {
                        // 还在跑，继续等
                    }
                }
                fp.destroy();
            }, "agentcore-watchdog");
            watchdog.setDaemon(true);
            watchdog.start();
            writeLine(p, startRequest(ctx, session, depth, systemOverride, modelOverride,
                    effortOverride).toString());
            BufferedReader r = new BufferedReader(
                    new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8));
            String line;
            boolean done = false;
            while ((line = r.readLine()) != null) {
                if (token.isCancelled()) throw cancelledException();
                JSONObject ev;
                try {
                    ev = new JSONObject(line);
                } catch (JSONException e) {
                    continue;
                }
                parseHello(line);
                String type = ev.optString("type", "");
                switch (type) {
                    case "delta":
                        l.onAssistantDelta(ev.optString("text", ""));
                        break;
                    case "reasoning":
                        l.onReasoningDelta(ev.optString("text", ""));
                        break;
                    case "first_token":
                        l.onFirstToken(Math.max(0, ev.optLong("ms")));
                        break;
                    case "message":
                        synchronized (ChatStore.LOCK) {
                            session.history.put(ev.getJSONObject("json"));
                        }
                        break;
                    case "tool_call": {
                        String callId = ev.optString("call_id", "");
                        String name = ev.optString("name", "");
                        JSONObject args = ev.optJSONObject("args");
                        if (args == null) args = new JSONObject();
                        String preview = ev.optString("preview", name);
                        String[] disp = toolDisplay(name, args, preview);
                        // 界面类工具（不执行命令）：任务清单与询问方案就地处理
                        if ("update_tasks".equals(name)) {
                            JSONArray tasks = args.optJSONArray("tasks");
                            l.onToolCall("更新任务清单", "task");
                            ui.post(() -> listener.onTasks(tasks == null ? new JSONArray() : tasks));
                            int n = tasks == null ? 0 : tasks.length();
                            String rt = "任务清单已更新为 " + n + " 项，界面已显示";
                            l.onToolResult(rt);
                            writeLine(p, new JSONObject()
                                    .put("type", "tool_result")
                                    .put("call_id", callId)
                                    .put("result", rt).toString());
                            break;
                        }
                        if ("ask_user".equals(name)) {
                            String question = args.optString("question", "");
                            JSONArray options = args.optJSONArray("options");
                            String answer = listener.onAsk(question,
                                    options == null ? new JSONArray() : options);
                            writeLine(p, new JSONObject()
                                    .put("type", "tool_result")
                                    .put("call_id", callId)
                                    .put("result", "用户选择：" + answer).toString());
                            break;
                        }
                        // shell 工具保留原始命令（步骤展开可查看具体命令），其它工具用友好文案
                        String stepText = "run_command".equals(name) || "ssh_run".equals(name)
                                ? preview : disp[0];
                        l.onToolCall(stepText, disp[1]);
                        String result = Tools.dispatch(ctx, name, args, preview,
                                confirmer, token, depth);
                        l.onToolResult(result);
                        if (token.isCancelled()) throw cancelledException();
                        writeLine(p, new JSONObject()
                                .put("type", "tool_result")
                                .put("call_id", callId)
                                .put("result", result).toString());
                        break;
                    }
                    case "assistant":
                        l.onAssistant(ev.optString("text", ""));
                        done = true;
                        break;
                    case "usage":
                        l.onUsage(usageJson(ev), Math.max(0, ev.optLong("ms")));
                        break;
                    case "notice":
                        l.onNotice(ev.optString("text", ""));
                        break;
                    case "key_switch":
                        // 内核 401/403/429 自动换了 Key：持久化下标，下次从它开始
                        AppPrefs.setKeyIndex(ctx, ev.optInt("index", 0));
                        break;
                    case "error":
                        l.onError(ev.optString("message", "内核错误"));
                        done = true;
                        break;
                    case "cancelled":
                        throw cancelledException();
                    case "turn_done":
                        done = true;
                        break;
                    default:
                        break;
                }
                if (done) break;
            }
            if (!done) {
                if (token.isCancelled()) throw cancelledException();
                l.onError("内核进程异常退出（详见 files/agentcore-err.log）");
            }
        } catch (Cancelled c) {
            l.onCancelled();
        } catch (Exception e) {
            if (token.isCancelled()) {
                l.onCancelled();
            } else {
                Log.w(TAG, "send failed", e);
                l.onError(describe(e));
            }
        } finally {
            liveOut = null;
            if (p != null) p.destroy();
            patchDanglingToolCalls(session);
        }
    }

    /** 当前回合的内核输入流：运行中切换模型用。 */
    private static volatile java.io.OutputStream liveOut;

    /** 运行中切换模型：下一轮请求立即使用新模型（内核每轮读取）。 */
    public static void setLiveModel(String modelId) {
        java.io.OutputStream out = liveOut;
        if (out == null || modelId == null || modelId.trim().isEmpty()) return;
        try {
            synchronized (out) {
                out.write(("{\"type\":\"set_model\",\"model\":"
                        + JSONObject.quote(modelId.trim()) + "}\n")
                        .getBytes(StandardCharsets.UTF_8));
                out.flush();
            }
        } catch (IOException ignored) {
        }
    }

    private static final class Cancelled extends Exception {
    }

    private static Cancelled cancelledException() {
        return new Cancelled();
    }

    /** 回合异常终止时补齐没有结果的 tool 消息，保持协议历史合法。 */
    private static void patchDanglingToolCalls(ChatSession session) {
        synchronized (ChatStore.LOCK) {
            patchDanglingToolCallsLocked(session);
        }
    }

    private static void patchDanglingToolCallsLocked(ChatSession session) {
        try {
            JSONArray h = session.history;
            for (int i = h.length() - 1; i >= 0; i--) {
                JSONObject m = h.optJSONObject(i);
                if (m == null) continue;
                String role = m.optString("role", "");
                if ("user".equals(role)) return;
                if ("assistant".equals(role)) {
                    JSONArray calls = m.optJSONArray("tool_calls");
                    if (calls != null) {
                        for (int j = 0; j < calls.length(); j++) {
                            JSONObject call = calls.optJSONObject(j);
                            String id = call == null ? "" : call.optString("id", "call_stopped_" + j);
                            h.put(new JSONObject()
                                    .put("role", "tool")
                                    .put("tool_call_id", id)
                                    .put("content", "（用户已停止，命令未执行或已中断）"));
                        }
                    }
                    return;
                }
            }
        } catch (JSONException ignored) {
        }
    }

    /** assistant message 的文本（兼容字符串与分段数组两种 content）。 */
    public static String firstText(JSONObject message) {
        Object content = message.opt("content");
        if (content instanceof String) return ((String) content).trim();
        if (content instanceof JSONArray) {
            StringBuilder sb = new StringBuilder();
            JSONArray arr = (JSONArray) content;
            for (int i = 0; i < arr.length(); i++) {
                JSONObject part = arr.optJSONObject(i);
                if (part != null) sb.append(part.optString("text", ""));
            }
            return sb.toString().trim();
        }
        return "";
    }

    private static JSONObject usageJson(JSONObject ev) {
        JSONObject u = new JSONObject();
        try {
            long prompt = ev.optLong("prompt", -1);
            long completion = ev.optLong("completion", -1);
            if (prompt >= 0) u.put("prompt_tokens", prompt);
            if (completion >= 0) u.put("completion_tokens", completion);
            long cached = ev.optLong("cached", -1);
            if (cached >= 0) {
                u.put("prompt_tokens_details", new JSONObject().put("cached_tokens", cached));
            }
        } catch (JSONException ignored) {
        }
        return u;
    }

    private static JSONObject startRequest(Context ctx, ChatSession session, int depth,
                                           String systemOverride, String modelOverride)
            throws JSONException {
        return startRequest(ctx, session, depth, systemOverride, modelOverride, null);
    }

    private static JSONObject startRequest(Context ctx, ChatSession session, int depth,
                                           String systemOverride, String modelOverride,
                                           String effortOverride)
            throws JSONException {
        ModelPrefs.Profile prof = ModelPrefs.load(ctx);
        String model = modelOverride != null && !modelOverride.trim().isEmpty()
                ? modelOverride.trim() : ModelPrefs.currentId(prof);
        ModelPrefs.ModelInfo cur = ModelPrefs.find(prof, model);
        if (cur == null) cur = ModelPrefs.current(prof);

        JSONArray mcpTools = new JSONArray();
        for (Mcp.ToolInfo t : Mcp.fetchTools(ctx)) {
            mcpTools.put(new JSONObject()
                    .put("wire", t.wire)
                    .put("description", t.description)
                    .put("schema", t.schema));
        }

        // 多个 API Key：内核 401/403/429 时自动切换，回报下标由这里持久化
        JSONArray keys = new JSONArray();
        for (String k : prof.keyList()) keys.put(k);

        // 自定义子代理（名称/提示词/模型）
        JSONArray customAgents = new JSONArray();
        try {
            JSONArray arr = new JSONArray(AppPrefs.subAgents(ctx));
            for (int i = 0; i < arr.length(); i++) {
                JSONObject a = arr.optJSONObject(i);
                if (a != null && !a.optString("name", "").trim().isEmpty()
                        && AppPrefs.agentVisible(ctx, a)) {
                    customAgents.put(new JSONObject()
                            .put("name", a.optString("name").trim())
                            .put("description", a.optString("desc", ""))
                            .put("prompt", a.optString("prompt", ""))
                            .put("model", a.optString("model", "")));
                }
            }
        } catch (JSONException ignored) {
        }
        // 智能体团队：成员也注册成 agent_<名> 工具（开启协作时）
        JSONObject team = team(ctx);
        if (team != null) {
            JSONArray members = team.optJSONArray("members");
            for (int i = 0; i < members.length(); i++) {
                JSONObject a = members.optJSONObject(i);
                if (a == null || a.optString("name", "").trim().isEmpty()) continue;
                customAgents.put(new JSONObject()
                        .put("name", a.optString("name").trim())
                        .put("description", a.optString("desc", ""))
                        .put("prompt", a.optString("prompt", ""))
                        .put("model", a.optString("model", "")));
            }
        }

        String system = systemOverride != null && !systemOverride.trim().isEmpty()
                ? systemOverride.trim() : GoAgent.buildSystemPrompt(ctx);

        JSONObject cfg = new JSONObject()
                .put("base_url", prof.baseUrl.trim())
                .put("full_url", prof.fullUrl)
                .put("api_key", prof.key.trim())
                .put("api_keys", keys)
                .put("key_index", AppPrefs.keyIndex(ctx))
                .put("insecure_tls", prof.insecureTLS)
                .put("model", model)
                .put("effort", effortOverride != null && !effortOverride.trim().isEmpty()
                        ? effortOverride.trim() : prof.effort)
                .put("retry", Math.max(0, Math.min(5, prof.retry)))
                .put("system", system)
                .put("ctx_in", cur != null ? cur.ctxIn : 0)
                .put("ctx_out", cur != null ? cur.ctxOut : 0)
                .put("vision", cur != null && cur.vision)
                .put("max_rounds", prof.toolRounds)
                .put("tool_cap", 4000)
                .put("history_cap", HISTORY_MSG_CAP)
                .put("compact_pct", AppPrefs.compactPct(ctx))
                .put("subagent_on", AppPrefs.subAgentOn(ctx))
                .put("proxy_on", AppPrefs.proxyOn(ctx))
                .put("has_ssh", !Ssh.list(ctx).isEmpty())
                .put("depth", depth)
                .put("mcp_tools", mcpTools)
                .put("custom_agents", customAgents);

        // 支持视觉的模型：把 @图片 引用展开成 data URL（每回合预算内）
        // 发送前修复历史：被打断的 assistant tool_calls 补齐 tool 结果，
        // 否则严格校验的网关会报 400（insufficient tool messages）。
        JSONArray clean;
        synchronized (ChatStore.LOCK) {
            clean = sanitizeHistory(session.history);
        }
        JSONArray messages = new JSONArray();
        int[] budget = {IMAGE_BUDGET};
        boolean vision = cur != null && cur.vision;
        for (int i = 0; i < clean.length(); i++) {
            JSONObject m = clean.optJSONObject(i);
            if (m == null) continue;
            messages.put(vision ? expandImages(ctx, m, budget) : m);
        }

        return new JSONObject()
                .put("type", "start")
                .put("cfg", cfg)
                .put("messages", messages);
    }

    /** 把工具调用翻译成人类可读的动作 + 类型（read/edit/command/search…）。 */
    private static String[] toolDisplay(String name, JSONObject args, String preview) {
        switch (name) {
            case "run_command":
                return classifyCommand(args.optString("command", preview));
            case "ssh_run":
                return new String[]{"远程命令 " + cap(firstLine(
                        args.optString("command", preview)), 48), "command"};
            case "web_search":
                return new String[]{"搜索网页 " + cap(args.optString("query", ""), 40), "web"};
            case "save_memory":
                return new String[]{"保存记忆", "memory"};
            case "update_tasks":
                return new String[]{"更新任务清单", "task"};
            case "ask_user":
                return new String[]{"询问 " + cap(args.optString("question", ""), 40), "ask"};
            case "image_understand":
                return new String[]{"看图 " + tailPath(args.optString("path", "")), "image"};
            case "delegate_task":
                return new String[]{"创建子智能体 " + cap(args.optString("task", ""), 40), "agent"};
            case "proxy_task":
                return new String[]{"创建子智能体 " + cap(args.optString("task", ""), 40), "agent"};
            case "load_skill":
                return new String[]{"加载技能 · " + cap(args.optString("name", ""), 30), "skill"};
            case "device_open_app":
                return new String[]{"打开应用 " + args.optString("package", ""), "device"};
            case "device_tap":
                return new String[]{"点击屏幕 (" + args.optInt("x") + ","
                        + args.optInt("y") + ")", "device"};
            case "device_swipe":
                return new String[]{"滑动屏幕", "device"};
            case "device_back":
                return new String[]{"系统返回", "device"};
            case "device_home":
                return new String[]{"回到桌面", "device"};
            case "device_text":
                return new String[]{"输入文本 " + cap(args.optString("text", ""), 30), "device"};
            case "virtual_screen":
                return new String[]{"虚拟屏 " + args.optString("action", ""), "device"};
            default:
                break;
        }
        if (name.startsWith("mcp__")) {
            String[] parts = name.split("__");
            String tool = parts.length >= 3 ? parts[parts.length - 1] : name.substring(5);
            return new String[]{"MCP " + tool, "mcp"};
        }
        if (name.startsWith("agent_")) {
            return new String[]{"创建子智能体 " + name.substring(6), "agent"};
        }
        return new String[]{preview, "run"};
    }

    /** 供界面复用：老会话里的原始命令也按动作归类。 */
    public static String[] displayForCommand(String command) {
        return classifyCommand(command);
    }

    /** 命令里第一条文件路径（读取/编辑卡片标题用）。 */
    public static String pathForCommand(String command) {
        String line = firstLine(command == null ? "" : command);
        if (line.isEmpty()) return "";
        String low = line.toLowerCase(java.util.Locale.ROOT);
        if (low.startsWith("cd ") && line.contains(" && ")) {
            return pathForCommand(line.substring(line.indexOf(" && ") + 4).trim());
        }
        String p = extractPath(line);
        return p.replace("'", "").replace("\"", "");
    }

    /** shell 命令 → 读取文件 / 编辑文件 / 搜索 / 执行命令 等动作。 */
    private static String[] classifyCommand(String cmd) {
        String line = firstLine(cmd == null ? "" : cmd);
        String low = line.toLowerCase(java.util.Locale.ROOT);
        if (line.isEmpty()) return new String[]{"执行命令", "command"};
        // cd xxx && 后续命令：按后续命令归类
        if (low.startsWith("cd ") && line.contains(" && ")) {
            return classifyCommand(line.substring(line.indexOf(" && ") + 4).trim());
        }
        if (low.contains(" > ") || low.contains(">>") || low.contains("sed -i")
                || startsAny(low, "tee ", "patch ", "rm ", "mv ", "cp ",
                "mkdir ", "touch ", "chmod ", "ln ")) {
            String verb = low.startsWith("rm ") ? "删除文件 " : "编辑文件 ";
            return new String[]{verb + tailPath(extractPath(line)), "edit"};
        }
        if (startsAny(low, "cat ", "sed -n", "head ", "tail ", "less ", "more ",
                "bat ", "nl ", "xxd ", "od ")) {
            return new String[]{"读取文件 " + tailPath(extractPath(line)), "read"};
        }
        if (startsAny(low, "grep ", "rg ", "ag ", "ack ")) {
            return new String[]{"搜索 " + cap(secondArg(line), 40), "search"};
        }
        if (startsAny(low, "find ")) {
            return new String[]{"查找文件 " + tailPath(extractPath(line)), "search"};
        }
        if (startsAny(low, "ls", "dir ")) {
            String p = extractPath(line);
            return new String[]{"列出目录" + (p.isEmpty() ? "" : " " + tailPath(p)), "list"};
        }
        if (low.startsWith("git ")) {
            return new String[]{"Git " + cap(line.substring(4), 40), "command"};
        }
        return new String[]{"执行命令 " + cap(line, 60), "command"};
    }

    private static boolean startsAny(String s, String... prefixes) {
        for (String p : prefixes) {
            if (s.startsWith(p)) return true;
        }
        return false;
    }

    private static String firstLine(String s) {
        if (s == null) return "";
        int i = s.indexOf('\n');
        return (i < 0 ? s : s.substring(0, i)).trim();
    }

    /** 命令里第一个像路径的参数（跳过命令名与 -flag）。 */
    private static String extractPath(String line) {
        String[] parts = line.trim().split("\\s+");
        for (int i = parts.length - 1; i >= 1; i--) {
            String t = parts[i].replace("'", "").replace("\"", "");
            if (t.startsWith("-")) continue;
            if (t.contains("/") || t.contains(".") || t.startsWith("~")) return t;
        }
        return "";
    }

    /** grep/rg 的搜索词：跳过命令与 -flag 后的第一个参数。 */
    private static String secondArg(String line) {
        String[] parts = line.trim().split("\\s+");
        for (int i = 1; i < parts.length; i++) {
            String t = parts[i].replace("'", "").replace("\"", "");
            if (!t.startsWith("-")) return t;
        }
        return "";
    }

    /** 路径只显示末 3 段，避免标题过长。 */
    private static String tailPath(String p) {
        String s = p == null ? "" : p.replace("\\", "/");
        String[] parts = s.split("/");
        java.util.List<String> keep = new ArrayList<>();
        for (int i = parts.length - 1; i >= 0 && keep.size() < 3; i--) {
            if (!parts[i].isEmpty()) keep.add(0, parts[i]);
        }
        if (keep.isEmpty()) return s;
        String tail = android.text.TextUtils.join("/", keep);
        return keep.size() < 3 ? tail : "…/" + tail;
    }

    private static String cap(String s, int n) {
        if (s == null) return "";
        String t = s.trim();
        return t.length() > n ? t.substring(0, n) + "…" : t;
    }

    /** 保证 tool_calls 后面都有对应 tool 消息；缺的补占位，孤儿 tool 消息丢弃。 */
    private static JSONArray sanitizeHistory(JSONArray history) throws JSONException {
        JSONArray out = new JSONArray();
        List<String> pending = new ArrayList<>();
        for (int i = 0; i < history.length(); i++) {
            JSONObject m = history.optJSONObject(i);
            if (m == null) continue;
            String role = m.optString("role", "");
            if ("tool".equals(role)) {
                String id = m.optString("tool_call_id", "");
                if (pending.remove(id)) out.put(m);
                continue;
            }
            if (!pending.isEmpty()) {
                for (String id : pending) {
                    out.put(new JSONObject()
                            .put("role", "tool")
                            .put("tool_call_id", id)
                            .put("content", "(工具结果缺失：上一轮被中断或失败)"));
                }
                pending.clear();
            }
            out.put(m);
            if ("assistant".equals(role)) {
                JSONArray calls = m.optJSONArray("tool_calls");
                if (calls != null) {
                    for (int j = 0; j < calls.length(); j++) {
                        JSONObject call = calls.optJSONObject(j);
                        String id = call == null ? "" : call.optString("id", "");
                        if (!id.isEmpty()) pending.add(id);
                    }
                }
            }
        }
        if (!pending.isEmpty()) {
            for (String id : pending) {
                out.put(new JSONObject()
                        .put("role", "tool")
                        .put("tool_call_id", id)
                        .put("content", "(工具结果缺失：上一轮被中断或失败)"));
            }
        }
        return out;
    }

    /** 把 @图片 路径展开成 data URL，让支持视觉的模型直接看图。 */
    private static JSONObject expandImages(Context ctx, JSONObject m, int[] budget) {
        if (!"user".equals(m.optString("role"))) return m;
        Object content = m.opt("content");
        if (!(content instanceof String)) return m;
        String text = (String) content;
        Matcher mt = AT_PATH.matcher(text);
        JSONArray parts = null;
        while (mt.find() && budget[0] > 0) {
            String token = mt.group(1);
            if (token.contains("..")) continue;
            File f = Workspace.resolve(ctx, token);
            if (!f.isFile()) continue;
            String mime = imageMime(f.getName());
            if (mime == null || f.length() <= 0 || f.length() > IMAGE_MAX_BYTES) continue;
            String data = imageToDataUrl(f, mime);
            if (data == null) continue;
            try {
                if (parts == null) {
                    parts = new JSONArray();
                    parts.put(new JSONObject().put("type", "text").put("text", text));
                }
                parts.put(new JSONObject().put("type", "image_url")
                        .put("image_url", new JSONObject().put("url", data)));
                budget[0]--;
            } catch (JSONException ignored) {
            }
        }
        if (parts == null) return m;
        try {
            return new JSONObject().put("role", "user").put("content", parts);
        } catch (JSONException e) {
            return m;
        }
    }

    private static String imageMime(String name) {
        String n = name.toLowerCase();
        if (n.endsWith(".png")) return "image/png";
        if (n.endsWith(".jpg") || n.endsWith(".jpeg")) return "image/jpeg";
        if (n.endsWith(".webp")) return "image/webp";
        if (n.endsWith(".gif")) return "image/gif";
        if (n.endsWith(".bmp")) return "image/bmp";
        return null;
    }

    /** 读图并缩放到不超过 4MB 的 data URL；失败返回 null。 */
    private static String imageToDataUrl(File f, String mime) {
        try {
            byte[] raw = readAll(f);
            byte[] payload = raw;
            if (raw.length > IMAGE_MAX_BYTES) {
                // 超限再压一档 JPEG
                Bitmap bmp = BitmapFactory.decodeByteArray(raw, 0, raw.length);
                if (bmp == null) return null;
                ByteArrayOutputStream bos = new ByteArrayOutputStream();
                bmp.compress(Bitmap.CompressFormat.JPEG, 80, bos);
                bmp.recycle();
                payload = bos.toByteArray();
                if (payload.length > IMAGE_MAX_BYTES) return null;
            }
            return "data:" + mime + ";base64,"
                    + Base64.encodeToString(payload, Base64.NO_WRAP);
        } catch (Throwable t) {
            return null;
        }
    }

    /** Skill 自进化：分析本轮对话，沉淀可复用经验到技能（问题/方案/命令）。 */
    public static List<String> evolveSkills(Context ctx, String transcript,
                                            List<String> existingSkills) {
        List<String> updated = new ArrayList<>();
        try {
            if (transcript == null || transcript.trim().length() < 40) return updated;
            String sys = "你是技能沉淀器。阅读这段开发对话，提取可复用的经验（尤其是遇到的问题、"
                    + "排查过程、最终有效的解决方案、关键命令/代码）。只沉淀真正可复用的经验，闲聊或一次性操作不要写。"
                    + "已有技能：" + (existingSkills == null || existingSkills.isEmpty()
                    ? "（无）" : String.join("、", existingSkills)) + "。"
                    + "优先更新已有且主题匹配的技能（例如「结绳插件开发」），否则新建简洁技能名。"
                    + "只输出 JSON，不要解释，格式："
                    + "{\"updates\":[{\"skill\":\"技能名\",\"section\":\"## 问题：…\\n- 现象：…\\n- 原因：…\\n- 解决：…\\n- 关键命令：…\"}]}"
                    + "。没有可复用经验时输出 {\"updates\":[]}。";
            JSONArray messages = new JSONArray()
                    .put(new JSONObject().put("role", "user").put("content", transcript));
            String out = quickRequest(ctx, ModelPrefs.currentId(ModelPrefs.load(ctx)),
                    sys, messages, null);
            if (out == null || out.trim().isEmpty()) return updated;
            String json = out.trim();
            int a = json.indexOf('{');
            int b = json.lastIndexOf('}');
            if (a < 0 || b <= a) return updated;
            JSONObject root = new JSONObject(json.substring(a, b + 1));
            JSONArray arr = root.optJSONArray("updates");
            if (arr == null) return updated;
            for (int i = 0; i < arr.length(); i++) {
                JSONObject u = arr.optJSONObject(i);
                if (u == null) continue;
                String skill = u.optString("skill", "").trim();
                String section = u.optString("section", "").trim();
                if (skill.isEmpty() || section.length() < 10) continue;
                if (Skills.appendToSkill(ctx, skill, section) != null) updated.add(skill);
            }
        } catch (Throwable ignored) {
        }
        return updated;
    }

    private static byte[] readAll(File f) throws IOException {
        java.io.FileInputStream in = new java.io.FileInputStream(f);
        try {
            byte[] b = new byte[(int) f.length()];
            int off = 0;
            while (off < b.length) {
                int n = in.read(b, off, b.length - off);
                if (n < 0) break;
                off += n;
            }
            return b;
        } finally {
            in.close();
        }
    }

    // ---------------------------------------------------------------- 子 agent

    /** delegate_task / proxy_task 的子任务：独立内核进程跑一轮，只取最终文本。 */
    public static String runNested(Context ctx, String task, String modelId, int depth,
                                   GoAgent.CancelToken token, GoAgent.Confirmer confirmer) {
        return runNestedWith(ctx, task, null, modelId, depth, token, confirmer);
    }

    /** 自定义子代理：可用独立系统提示词与模型。 */
    public static String runNestedWith(Context ctx, String task, String systemPrompt,
                                       String modelId, int depth,
                                       GoAgent.CancelToken token, GoAgent.Confirmer confirmer) {
        return runNestedWith(ctx, task, systemPrompt, modelId, depth, token, confirmer, null);
    }

    /** 同上，可单独指定推理强度（思考强度）。 */
    public static String runNestedWith(Context ctx, String task, String systemPrompt,
                                       String modelId, int depth,
                                       GoAgent.CancelToken token, GoAgent.Confirmer confirmer,
                                       String effort) {
        try {
            ChatSession sub = new ChatSession("sub");
            sub.add("user", task);
            sub.history.put(new JSONObject().put("role", "user").put("content", task));
            Tools.Silent sl = new Tools.Silent();
            send(ctx, sub, sl, token, confirmer, depth, systemPrompt, modelId, effort);
            if (sl.text.length() > 0) return sl.text.toString().trim();
            if (sl.error != null) return "(子任务失败: " + sl.error + ")";
            return "(子任务没有返回内容)";
        } catch (Throwable t) {
            if (token != null && token.isCancelled()) return "（用户已停止子任务）";
            return "(子任务失败: " + t.getMessage() + ")";
        }
    }

    // ---------------------------------------------------------------- 轻量请求

    /**
     * 一次性的非交互请求（压缩摘要 / 图片理解）：独立内核进程，quick 通道。
     * messages 里可以直接带 image_url 分段内容。
     */
    private static String quickRequest(Context ctx, String modelId, String system,
                                       JSONArray messages, GoAgent.CancelToken token)
            throws Exception {
        Process p = null;
        try {
            p = spawn(ctx);
            ModelPrefs.Profile prof = ModelPrefs.load(ctx);
            writeLine(p, new JSONObject()
                    .put("type", "quick")
                    .put("id", "q1")
                    .put("model", modelId == null ? "" : modelId)
                    .put("system", system == null ? "" : system)
                    .put("base_url", prof.baseUrl.trim())
                    .put("full_url", prof.fullUrl)
                    .put("api_key", prof.key.trim())
                    .put("insecure_tls", prof.insecureTLS)
                    .put("messages", messages).toString());
            BufferedReader r = new BufferedReader(
                    new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8));
            String line;
            while ((line = r.readLine()) != null) {
                if (token.isCancelled()) throw cancelledException();
                JSONObject ev;
                try {
                    ev = new JSONObject(line);
                } catch (JSONException e) {
                    continue;
                }
                parseHello(line);
                switch (ev.optString("type", "")) {
                    case "quick_result":
                        return ev.optString("text", "");
                    case "quick_error":
                        throw new Exception(ev.optString("message", "请求失败"));
                    case "error":
                        throw new Exception(ev.optString("message", "内核错误"));
                    case "cancelled":
                        throw cancelledException();
                    default:
                        break;
                }
            }
            throw new Exception("内核进程异常退出");
        } finally {
            if (p != null) p.destroy();
        }
    }

    /** 手动压缩：把当前会话要点总结成一段文字。 */
    public static String summarize(Context ctx, ChatSession session,
                                   GoAgent.CancelToken token) throws Exception {
        StringBuilder sb = new StringBuilder();
        for (ChatSession.Msg m : session.messages) {
            String role;
            switch (m.role) {
                case "user": role = "用户"; break;
                case "assistant": role = "助手"; break;
                case "step": role = "工具"; break;
                default: continue;
            }
            String t = m.text;
            if (m.detail != null) t += "\n" + m.detail;
            if (t.length() > 1200) t = t.substring(0, 1200) + "…";
            sb.append(role).append("：").append(t).append("\n\n");
            if (sb.length() > 12000) break;
        }
        JSONArray messages = new JSONArray();
        messages.put(new JSONObject().put("role", "user").put("content", sb.toString()));
        ModelPrefs.Profile prof = ModelPrefs.load(ctx);
        String compactModel = AppPrefs.compactModel(ctx).trim();
        return quickRequest(ctx, compactModel.isEmpty()
                        ? ModelPrefs.currentId(prof) : compactModel,
                "你是对话压缩器。把对话压缩成要点列表（中文），保留目标、已确认事实、关键路径与待办；不要编造。",
                messages, token);
    }

    /** 图片理解工具：交给内核的 quick 通道（图片理解模型）。 */
    public static String imageUnderstand(Context ctx, String path, String question,
                                         GoAgent.CancelToken token) {
        String p = path == null ? "" : path.trim();
        if (p.isEmpty()) return "(图片路径为空)";
        try {
            ModelPrefs.Profile prof = ModelPrefs.load(ctx);
            String model = AppPrefs.imageModel(ctx).trim();
            if (model.isEmpty()) model = ModelPrefs.currentId(prof);
            File f = Workspace.resolve(ctx, p);
            if (!f.isFile()) return "(找不到图片: " + p + ")";
            String mime = imageMime(f.getName());
            if (mime == null) return "(不是支持的图片: " + f.getName() + ")";
            String dataUrl = imageToDataUrl(f, mime);
            if (dataUrl == null) return "(图片超过 4MB)";
            JSONArray content = new JSONArray();
            content.put(new JSONObject().put("type", "text")
                    .put("text", question == null || question.trim().isEmpty()
                            ? "描述这张图片" : question.trim()));
            content.put(new JSONObject().put("type", "image_url")
                    .put("image_url", new JSONObject().put("url", dataUrl)));
            JSONArray messages = new JSONArray();
            messages.put(new JSONObject().put("role", "user").put("content", content));
            String out = quickRequest(ctx, model, "你是图片理解助手，用中文简洁回答。", messages, token);
            return out == null || out.trim().isEmpty() ? "(图片理解没有返回内容)" : out.trim();
        } catch (Exception e) {
            if (token != null && token.isCancelled()) return "（已停止）";
            return "(图片理解失败: " + e.getMessage() + ")";
        }
    }

    private static String describe(Exception e) {
        if (e instanceof java.net.UnknownHostException) return "无法解析主机: " + e.getMessage();
        if (e instanceof java.net.SocketTimeoutException) return "请求超时";
        if (e instanceof java.io.IOException) {
            String m = e.getMessage();
            if (m != null && m.contains("EPIPE")) return "已停止";
            if (m != null && m.contains("No such file")) return "内核不可用: " + m;
        }
        String m = e.getMessage();
        return m == null || m.isEmpty() ? e.getClass().getSimpleName() : m;
    }
}
