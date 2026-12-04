package com.bocode.app;

import android.content.Context;
import android.content.SharedPreferences;

import org.json.JSONArray;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/**
 * 系统提示词片段：内置片段按编号分条展示，用户可在「全局 / 当前项目」下追加自己的片段。
 * 可整组禁用内置片段，只保留用户片段。
 */
public final class Prompts {

    private Prompts() {
    }

    /** 一条提示词片段。builtin 片段不落盘，内容固定。 */
    public static final class Fragment {
        public String id = "";
        public String code = "";
        public String name = "";
        public String summary = "";
        public String content = "";
        public String scope = "global";
        public String proj = "";
        public boolean builtin;

        public boolean isProject() {
            return "project".equals(scope);
        }

        public String scopeLabel() {
            return builtin ? "本地" : (isProject() ? "项目" : "全局");
        }
    }

    private static SharedPreferences sp(Context ctx) {
        return AppPrefs.sp(ctx);
    }

    // ------------------------------------------------------------ 内置片段

    private static final String[][] BUILTIN = {
            {"00", "identity", "身份：角色与核心职责，官方…",
                    "你是 bocode，运行在 Android 手机上的 AI 编程助手。"},
            {"10", "communication", "沟通与输出：简洁、进度优先",
                    "沟通与输出：用中文简洁回答，先给结论或当前进展，再给必要细节；"
                            + "不复述已知内容，不写无意义的客套。"},
            {"15", "project-rules", "项目规则：规则来源与 @ 路径",
                    "项目规则：遵守当前工作区的 AGENTS.md、CLAUDE.md、README 等规则与约定；"
                            + "规则与用户当前指令冲突时以用户指令为准。"
                            + "用户消息里以 @ 开头的路径是工作区下的文件（相对路径），"
                            + "需要时用 cat 等命令查看。"},
            {"20", "coding-discipline", "编码纪律：最小改动、先核验",
                    "编码纪律：最小改动，只改与任务相关的代码，不删除或简化既有功能与控件；"
                            + "先读代码再动手，改动后尽量编译或运行验证；不顺手重构无关内容。"},
            {"30", "comments", "注释：默认不写，必要时简短说明",
                    "注释：默认不写注释；仅在「为什么这么做」不明显或关键边界/协议处"
                            + "写一句简短注释，不复述代码本身。"},
            {"40", "approach", "工作方式：自主执行、先规划再动手",
                    "工作方式：自主执行，能自己查证、运行、验证就不要反复询问；"
                            + "多步骤任务开始时用 update_tasks 列出完整任务清单（pending/doing/done），"
                            + "每完成一步更新一次；需要用户在多个方案间取舍时用 ask_user 提问并给 2-4 个选项，"
                            + "第一个选项标 recommended 表示推荐。"},
            {"50", "safety", "安全边界：不可逆/共享操作先确认",
                    "安全边界：删除、覆盖、推送、发布、发消息等不可逆或共享操作，"
                            + "先确认范围或备份；不执行危害设备、数据与隐私的命令。"},
            {"60", "environment", "环境选择：内置与 SSH 自动切换",
                    "环境选择：你同时拥有内置终端环境（run_command）和已配置的 SSH 环境"
                            + "（ssh_run，见下方「可用 SSH 连接」）。开始任务前先判断哪个环境最合适："
                            + "需要本机文件/无障碍/Android 工具时用内置环境；"
                            + "需要特定系统、服务或已有项目时用对应 SSH 环境；"
                            + "若当前环境缺少命令或工具链，不要停下，先用包管理器安装"
                            + "（内置环境用 pkg install / apt-get install；"
                            + "SSH 环境按远端系统用 apt/yum/dnf/apk/pkg install），"
                            + "装不上再用官方安装脚本、curl/wget 下载二进制、pip/npm/cargo/go install 等合适方式；"
                            + "本地实在装不上或受限时，自动改用可用的 SSH 环境执行。"
                            + "选定环境后尽量在同一环境完成整个任务，避免来回切换；切换时说明原因。"},
            {"70", "builtin-env", "内置环境：工具链与权限限制",
                    "内置环境：工作目录是 $HOME，自带 bash、coreutils、apt（apt-get/pkg 兼容）、"
                            + "xz/zstd 等基础环境；没有预装 git、go、jdk、gradle、java、python、node "
                            + "等大型工具链，需要时安装。截图(screencap)、logcat 全量日志、ps 全进程等"
                            + "受 Android 权限限制；需要查看文件、运行代码、安装依赖时主动调用工具，"
                            + "命令输出会返回给你。"},
            {"80", "memory", "记忆：长期偏好与项目约定",
                    "记忆：遇到值得长期记住的用户偏好或项目约定时，用 save_memory 工具记录。"},
    };

    public static List<Fragment> builtin() {
        List<Fragment> out = new ArrayList<>();
        for (String[] row : BUILTIN) {
            Fragment f = new Fragment();
            f.builtin = true;
            f.code = row[0];
            f.name = row[1];
            f.summary = row[2];
            f.content = row[3];
            f.scope = "local";
            out.add(f);
        }
        return out;
    }

    // ------------------------------------------------------------ 开关

    public static boolean builtinDisabled(Context ctx) {
        return sp(ctx).getBoolean("builtin_prompts_off", false);
    }

    public static void setBuiltinDisabled(Context ctx, boolean off) {
        sp(ctx).edit().putBoolean("builtin_prompts_off", off).apply();
    }

    // ------------------------------------------------------------ 用户片段

    /** 当前工作区的项目键：本地区 = 工作区路径；SSH = ssh:连接:路径。 */
    public static String scopeKey(Context ctx) {
        String ssh = AppPrefs.sshWorkspace(ctx);
        if (ssh != null && !ssh.trim().isEmpty()) {
            return "ssh:" + ssh + ":" + AppPrefs.sshWorkspacePath(ctx);
        }
        return Workspace.path(ctx);
    }

    /** 原始用户片段（所有作用域）。 */
    public static JSONArray raw(Context ctx) {
        try {
            return new JSONArray(sp(ctx).getString("prompt_fragments", "[]"));
        } catch (Exception e) {
            return new JSONArray();
        }
    }

    private static void save(Context ctx, JSONArray arr) {
        sp(ctx).edit().putString("prompt_fragments", arr.toString()).apply();
    }

    /** 当前可见的用户片段：全局 + 当前项目。 */
    public static List<Fragment> customVisible(Context ctx) {
        List<Fragment> out = new ArrayList<>();
        String key = scopeKey(ctx);
        JSONArray arr = raw(ctx);
        for (int i = 0; i < arr.length(); i++) {
            JSONObject o = arr.optJSONObject(i);
            if (o == null) continue;
            Fragment f = fromJson(o);
            if (f.isProject() && !key.equals(f.proj)) continue;
            out.add(f);
        }
        Collections.sort(out, (a, b) -> cmpCode(a.code, b.code));
        return out;
    }

    /** 管理页显示：内置 + 当前可见用户片段（全局在前，项目在后按编号）。 */
    public static List<Fragment> all(Context ctx) {
        List<Fragment> out = new ArrayList<>(builtin());
        out.addAll(customVisible(ctx));
        return out;
    }

    public static int customCount(Context ctx) {
        return customVisible(ctx).size();
    }

    public static Fragment fromJson(JSONObject o) {
        Fragment f = new Fragment();
        f.id = o.optString("id", "");
        f.code = o.optString("code", "");
        f.name = o.optString("name", "");
        f.summary = o.optString("summary", "");
        f.content = o.optString("content", "");
        f.scope = o.optString("scope", "global");
        f.proj = o.optString("proj", "");
        return f;
    }

    private static JSONObject toJson(Fragment f) {
        try {
            return new JSONObject()
                    .put("id", f.id)
                    .put("code", f.code)
                    .put("name", f.name)
                    .put("summary", f.summary)
                    .put("content", f.content)
                    .put("scope", f.scope)
                    .put("proj", f.proj);
        } catch (Exception e) {
            return new JSONObject();
        }
    }

    private static int cmpCode(String a, String b) {
        int ai = 99999, bi = 99999;
        try {
            ai = Integer.parseInt(a.trim());
        } catch (Exception ignored) {
        }
        try {
            bi = Integer.parseInt(b.trim());
        } catch (Exception ignored) {
        }
        if (ai != bi) return Integer.compare(ai, bi);
        return (a == null ? "" : a).compareTo(b == null ? "" : b);
    }

    /** 新增或更新一条用户片段（按 id 匹配；空 id 视为新增）。 */
    public static void upsert(Context ctx, Fragment f) {
        if (f.id == null || f.id.trim().isEmpty()) {
            f.id = "p" + System.currentTimeMillis()
                    + Integer.toHexString((int) (Math.random() * 0xFFFF));
        }
        if (!f.isProject()) f.proj = "";
        JSONArray arr = raw(ctx);
        try {
            boolean replaced = false;
            JSONArray out = new JSONArray();
            for (int i = 0; i < arr.length(); i++) {
                JSONObject o = arr.optJSONObject(i);
                if (o == null) continue;
                if (f.id.equals(o.optString("id", ""))) {
                    out.put(toJson(f));
                    replaced = true;
                } else {
                    out.put(o);
                }
            }
            if (!replaced) out.put(toJson(f));
            save(ctx, out);
        } catch (Exception ignored) {
        }
    }

    public static void remove(Context ctx, String id) {
        if (id == null || id.isEmpty()) return;
        JSONArray arr = raw(ctx);
        JSONArray out = new JSONArray();
        for (int i = 0; i < arr.length(); i++) {
            JSONObject o = arr.optJSONObject(i);
            if (o == null) continue;
            if (!id.equals(o.optString("id", ""))) out.put(o);
        }
        save(ctx, out);
    }

    // ------------------------------------------------------------ 组合

    /** 拼出系统提示词正文（内置片段 + 用户片段）。 */
    public static String build(Context ctx) {
        migrateLegacy(ctx);
        StringBuilder sb = new StringBuilder();
        if (!builtinDisabled(ctx)) {
            for (Fragment f : builtin()) {
                sb.append(f.content).append('\n');
            }
        }
        for (Fragment f : customVisible(ctx)) {
            if (f.content == null || f.content.trim().isEmpty()) continue;
            sb.append(f.content.trim()).append('\n');
        }
        return sb.toString();
    }

    /** 项目规则文件（AGENTS.md / CLAUDE.md）内容；不存在返回空串。 */
    public static String projectRulesSection(Context ctx) {
        StringBuilder sb = new StringBuilder();
        java.io.File root = Workspace.root(ctx);
        String[] names = {"AGENTS.md", "CLAUDE.md"};
        for (String name : names) {
            java.io.File f = new java.io.File(root, name);
            if (!f.isFile() || !f.canRead()) continue;
            String text = readCapped(f, 6000);
            if (text.trim().isEmpty()) continue;
            sb.append("\n项目规则（来自 ").append(name).append("）：\n")
                    .append(text.trim()).append('\n');
        }
        return sb.toString();
    }

    private static String readCapped(java.io.File f, int cap) {
        try {
            byte[] b = new byte[(int) Math.min(cap, f.length())];
            java.io.FileInputStream in = new java.io.FileInputStream(f);
            try {
                int off = 0;
                while (off < b.length) {
                    int n = in.read(b, off, b.length - off);
                    if (n < 0) break;
                    off += n;
                }
            } finally {
                in.close();
            }
            return new String(b, java.nio.charset.StandardCharsets.UTF_8);
        } catch (Exception e) {
            return "";
        }
    }

    /** 旧版「系统提示词」自定义文本迁移为一条全局片段。 */
    public static void migrateLegacy(Context ctx) {
        SharedPreferences p = sp(ctx);
        if (p.getBoolean("prompt_frag_migrated", false)) return;
        String legacy = "";
        try {
            legacy = ModelPrefs.load(ctx).systemPrompt;
        } catch (Exception ignored) {
        }
        if (legacy != null && !legacy.trim().isEmpty()) {
            Fragment f = new Fragment();
            f.code = "05";
            f.name = "自定义提示词";
            f.summary = "从旧版系统提示词迁移";
            f.content = legacy.trim();
            f.scope = "global";
            upsert(ctx, f);
            try {
                ModelPrefs.Profile prof = ModelPrefs.load(ctx);
                prof.systemPrompt = "";
                ModelPrefs.save(ctx, prof);
            } catch (Exception ignored) {
            }
        }
        p.edit().putBoolean("prompt_frag_migrated", true).apply();
    }
}
