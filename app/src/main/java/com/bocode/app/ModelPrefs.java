package com.bocode.app;

import android.content.Context;
import android.content.SharedPreferences;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/** 模型配置中心：供应商、接口、模型目录（启用/图片/上下文）、推理等级、重试次数。 */
public final class ModelPrefs {

    /** 供应商条目：名称、默认接口、分组、图标字、图标底色。 */
    public static final class Provider {
        public final String name;
        public final String base;
        public final String group;
        public final String badge;
        public final int color;

        Provider(String name, String base, String group, String badge, int color) {
            this.name = name;
            this.base = base;
            this.group = group;
            this.badge = badge;
            this.color = color;
        }
    }

    /** 供应商列表：通用兼容 / 国产官方 / 本地推理，按组展示。 */
    public static final List<Provider> PROVIDERS = java.util.Arrays.asList(
            // ---------------------------------------------------------- 通用兼容
            new Provider("自定义", "", "通用兼容", "+", 0xFF2F6BFF),
            new Provider("OpenAI通用", "https://api.openai.com/v1",
                    "通用兼容", "◎", 0xFF10A37F),
            new Provider("OpenAI Responses通用", "https://api.openai.com/v1",
                    "通用兼容", "R", 0xFF0E8F73),
            new Provider("Gemini通用", "https://generativelanguage.googleapis.com/v1beta/openai",
                    "通用兼容", "✦", 0xFF4285F4),
            new Provider("Anthropic通用", "https://api.anthropic.com/v1",
                    "通用兼容", "A", 0xFFD97757),
            // ---------------------------------------------------------- 国产官方
            new Provider("DeepSeek", "https://api.deepseek.com/v1",
                    "国产官方", "D", 0xFF4D6BFE),
            new Provider("Kimi (Moonshot)", "https://api.moonshot.cn/v1",
                    "国产官方", "K", 0xFF7C5CFF),
            new Provider("智谱 GLM", "https://open.bigmodel.cn/api/paas/v4",
                    "国产官方", "G", 0xFF6E56CF),
            new Provider("通义千问", "https://dashscope.aliyuncs.com/compatible-mode/v1",
                    "国产官方", "Q", 0xFF615CED),
            new Provider("SiliconFlow", "https://api.siliconflow.cn/v1",
                    "国产官方", "S", 0xFF14B8A6),
            new Provider("OpenRouter", "https://openrouter.ai/api/v1",
                    "国产官方", "O", 0xFF1F2937),
            new Provider("豆包（火山方舟）", "https://ark.cn-beijing.volces.com/api/v3",
                    "国产官方", "豆", 0xFF3B82F6),
            new Provider("腾讯混元", "https://api.hunyuan.cloud.tencent.com/v1",
                    "国产官方", "混", 0xFF0EA5E9),
            new Provider("MiniMax", "https://api.minimax.chat/v1",
                    "国产官方", "M", 0xFFEF4444),
            // ---------------------------------------------------------- 本地推理
            new Provider("LM Studio（本地模型）", "http://127.0.0.1:1234/v1",
                    "本地推理", "LM", 0xFF111827),
            new Provider("Ollama（本地模型）", "http://127.0.0.1:11434/v1",
                    "本地推理", "O", 0xFF111827),
            new Provider("OpenAI兼容（本地模型）", "http://127.0.0.1:8080/v1",
                    "本地推理", "O", 0xFF4B5563),
            new Provider("MNN 本地推理", "http://127.0.0.1:8000/v1",
                    "本地推理", "M", 0xFF111827),
            new Provider("llama.cpp 本地推理", "http://127.0.0.1:8080/v1",
                    "本地推理", "ll", 0xFF111827)
    );

    public static Provider provider(String name) {
        for (Provider p : PROVIDERS) {
            if (p.name.equals(name)) return p;
        }
        return PROVIDERS.get(0);
    }

    public static final String[] EFFORTS = {"none", "low", "medium", "high", "max"};
    public static final String[] EFFORT_LABELS = {"无", "低", "中", "高", "Max"};

    public static final class ModelInfo {
        public String id = "";
        public boolean enabled = true;
        public boolean vision = false;
        /** 支持图片输出。 */
        public boolean imageOut = false;
        /** 支持语音输入。 */
        public boolean audio = false;
        /** 支持语音输出。 */
        public boolean audioOut = false;
        /** 支持视频输入。 */
        public boolean video = false;
        /** 支持视频输出。 */
        public boolean videoOut = false;
        /** 支持工具调用（展示用，OpenAI 兼容接口默认支持）。 */
        public boolean tools = true;
        /** 支持推理（思考）能力。 */
        public boolean reasoning = false;
        /** 可以关闭思考。 */
        public boolean disableThink = false;
        /** 支持的思考档位，逗号分隔：minimal,low,medium,high,xhigh,max。 */
        public String efforts = "";
        public int ctxIn = 128000;
        public int ctxOut = 32768;

        public ModelInfo() {
        }

        public ModelInfo(String id) {
            this.id = id;
            this.ctxIn = guessCtx(id);
        }
    }

    /** 一个供应商配置（可多份，按名称区分；名称即供应商名，模型分组也用它）。 */
    public static final class ProviderConfig {
        public String name = "";
        public boolean enabled = true;
        public String baseUrl = "";
        public String key = "";
        public String keys = "";
        public boolean keyPool = true;
        public String upstream = "OpenAI";
        public boolean fullUrl = false;
        public boolean insecureTLS = true;
        public String currentModel = "";
        public final List<ModelInfo> models = new ArrayList<>();
        public final java.util.Map<String, Integer> keyMarks = new java.util.LinkedHashMap<>();

        public List<String> keyList() {
            List<String> out = new ArrayList<>();
            String joined = (key.trim().isEmpty() ? keys : key.trim() + "\n" + keys);
            for (String part : joined.split("[,\\n]")) {
                String k = part.trim();
                if (!k.isEmpty() && !out.contains(k)) out.add(k);
            }
            return out;
        }

        public String firstKey() {
            List<String> ks = keyList();
            return ks.isEmpty() ? "" : ks.get(0);
        }
    }

    public static final class Profile {
        /** 供应商配置名（列表里显示的名称，模型分组也用它）。 */
        public String providerName = "";
        public String provider = "自定义";
        /** 供应商是否启用（列表状态）。 */
        public boolean enabled = true;
        /** 上游格式：OpenAI / Anthropic / Google（展示用）。 */
        public String upstream = "OpenAI";
        /** Base URL 即完整请求地址（不再拼接 /chat/completions）。 */
        public boolean fullUrl = false;
        public String baseUrl = "";
        /** 当前生效的 Key（兼容旧配置；多 Key 见 {@link #keys}）。 */
        public String key = "";
        /** 多个 API Key，逗号或换行分隔；请求 401/403/429 时内核自动切换下一个。 */
        public String keys = "";
        /** 使用 API 密钥池（多 Key 管理界面）。 */
        public boolean keyPool = true;
        /** 每个 Key 的测试状态：0 未测试，1 可用，2 不可用。 */
        public final java.util.Map<String, Integer> keyMarks = new java.util.LinkedHashMap<>();
        /** 跳过 TLS 证书校验（默认开启，兼容自建代理/自签证书）。 */
        public boolean insecureTLS = true;
        public String systemPrompt = "";
        public String currentModel = "";
        /** none/low/medium/high/max */
        public String effort = "medium";
        /** 失败自动重试次数（不含首次）。 */
        public int retry = 5;
        /** 工具调用轮数上限；-1 表示不限制。 */
        public int toolRounds = 600;
        /** 思考链翻译为中文（默认开）。 */
        public boolean translateThinking = true;
        /** 思考链翻译模型；空 = 跟随当前模型。 */
        public String thinkingModel = "";
        public final List<ModelInfo> models = new ArrayList<>();

        /** 解析全部 Key（key 在首位），去空去重。 */
        public List<String> keyList() {
            List<String> out = new ArrayList<>();
            String joined = (key.trim().isEmpty() ? keys : key.trim() + "\n" + keys);
            for (String part : joined.split("[,\\n]")) {
                String k = part.trim();
                if (!k.isEmpty() && !out.contains(k)) out.add(k);
            }
            return out;
        }
    }

    private ModelPrefs() {
    }

    private static File file(Context ctx) {
        File dir = new File(ctx.getFilesDir(), "model");
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        return new File(dir, "profile.json");
    }

    private static File providersFile(Context ctx) {
        File dir = new File(ctx.getFilesDir(), "model");
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        return new File(dir, "providers.json");
    }

    // ------------------------------------------------------------ 多供应商

    private static ProviderConfig fromJson(JSONObject o) {
        ProviderConfig pc = new ProviderConfig();
        pc.name = o.optString("name", "");
        pc.enabled = o.optBoolean("enabled", true);
        pc.baseUrl = o.optString("baseUrl", "");
        pc.key = o.optString("key", "");
        pc.keys = o.optString("keys", "");
        pc.keyPool = o.optBoolean("keyPool", true);
        pc.upstream = o.optString("upstream", "OpenAI");
        pc.fullUrl = o.optBoolean("fullUrl", false);
        pc.insecureTLS = o.optBoolean("insecureTLS", true);
        pc.currentModel = o.optString("currentModel", "");
        JSONObject marks = o.optJSONObject("keyMarks");
        if (marks != null) {
            java.util.Iterator<String> it = marks.keys();
            while (it.hasNext()) {
                String k = it.next();
                pc.keyMarks.put(k, marks.optInt(k, 0));
            }
        }
        JSONArray arr = o.optJSONArray("models");
        if (arr != null) {
            for (int i = 0; i < arr.length(); i++) {
                JSONObject m = arr.optJSONObject(i);
                if (m == null) continue;
                ModelInfo info = new ModelInfo();
                info.id = m.optString("id", "");
                info.enabled = m.optBoolean("enabled", true);
                info.vision = m.optBoolean("vision", false);
                info.imageOut = m.optBoolean("imageOut", false);
                info.audio = m.optBoolean("audio", false);
                info.audioOut = m.optBoolean("audioOut", false);
                info.videoOut = m.optBoolean("videoOut", false);
                info.video = m.optBoolean("video", false);
                info.tools = m.optBoolean("tools", true);
                info.reasoning = m.optBoolean("reasoning", false);
                info.disableThink = m.optBoolean("disableThink", false);
                info.efforts = m.optString("efforts", "");
                info.ctxIn = m.optInt("ctxIn", 128000);
                info.ctxOut = m.optInt("ctxOut", 32768);
                if (!info.id.isEmpty()) pc.models.add(info);
            }
        }
        return pc;
    }

    private static JSONObject toJson(ProviderConfig pc) throws org.json.JSONException {
        JSONArray arr = new JSONArray();
        for (ModelInfo m : pc.models) {
            arr.put(new JSONObject()
                    .put("id", m.id)
                    .put("enabled", m.enabled)
                    .put("vision", m.vision)
                    .put("imageOut", m.imageOut)
                    .put("audio", m.audio)
                    .put("audioOut", m.audioOut)
                    .put("videoOut", m.videoOut)
                    .put("video", m.video)
                    .put("tools", m.tools)
                    .put("reasoning", m.reasoning)
                    .put("disableThink", m.disableThink)
                    .put("efforts", m.efforts)
                    .put("ctxIn", m.ctxIn)
                    .put("ctxOut", m.ctxOut));
        }
        return new JSONObject()
                .put("name", pc.name)
                .put("enabled", pc.enabled)
                .put("baseUrl", pc.baseUrl)
                .put("key", pc.key)
                .put("keys", pc.keys)
                .put("keyPool", pc.keyPool)
                .put("upstream", pc.upstream)
                .put("fullUrl", pc.fullUrl)
                .put("insecureTLS", pc.insecureTLS)
                .put("currentModel", pc.currentModel)
                .put("keyMarks", new JSONObject(pc.keyMarks))
                .put("models", arr);
    }

    /** 读取供应商配置列表（只读，不触发生成；空表示还没迁移）。 */
    public static List<ProviderConfig> providers(Context ctx) {
        List<ProviderConfig> out = new ArrayList<>();
        File f = providersFile(ctx);
        if (!f.isFile()) return out;
        try {
            byte[] buf = new byte[(int) f.length()];
            FileInputStream in = new FileInputStream(f);
            try {
                int off = 0;
                while (off < buf.length) {
                    int n = in.read(buf, off, buf.length - off);
                    if (n < 0) break;
                    off += n;
                }
            } finally {
                in.close();
            }
            JSONObject o = new JSONObject(new String(buf, StandardCharsets.UTF_8));
            JSONArray arr = o.optJSONArray("list");
            if (arr != null) {
                for (int i = 0; i < arr.length(); i++) {
                    JSONObject e = arr.optJSONObject(i);
                    if (e != null) out.add(fromJson(e));
                }
            }
        } catch (Exception ignored) {
        }
        return out;
    }

    /** 当前活动供应商名。 */
    public static String activeName(Context ctx) {
        File f = providersFile(ctx);
        if (!f.isFile()) return "";
        try {
            byte[] buf = new byte[(int) f.length()];
            FileInputStream in = new FileInputStream(f);
            try {
                int off = 0;
                while (off < buf.length) {
                    int n = in.read(buf, off, buf.length - off);
                    if (n < 0) break;
                    off += n;
                }
            } finally {
                in.close();
            }
            JSONObject o = new JSONObject(new String(buf, StandardCharsets.UTF_8));
            return o.optString("active", "");
        } catch (Exception e) {
            return "";
        }
    }

    private static void writeProviders(Context ctx, List<ProviderConfig> list, String active) {
        try {
            JSONArray arr = new JSONArray();
            for (ProviderConfig pc : list) arr.put(toJson(pc));
            JSONObject o = new JSONObject().put("active", active).put("list", arr);
            File f = providersFile(ctx);
            File tmp = new File(f.getParentFile(), "providers.json.tmp");
            FileOutputStream out = new FileOutputStream(tmp);
            try {
                out.write(o.toString().getBytes(StandardCharsets.UTF_8));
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

    /** 把 Profile 的供应商相关字段写进一条 ProviderConfig。 */
    private static void fillProvider(ProviderConfig pc, Profile p) {
        pc.name = p.providerName == null || p.providerName.trim().isEmpty()
                ? (p.provider == null || p.provider.trim().isEmpty() ? "默认供应商" : p.provider)
                : p.providerName.trim();
        pc.enabled = p.enabled;
        pc.baseUrl = p.baseUrl;
        pc.key = p.key;
        pc.keys = p.keys;
        pc.keyPool = p.keyPool;
        pc.upstream = p.upstream;
        pc.fullUrl = p.fullUrl;
        pc.insecureTLS = p.insecureTLS;
        pc.currentModel = p.currentModel;
        pc.keyMarks.clear();
        pc.keyMarks.putAll(p.keyMarks);
        pc.models.clear();
        pc.models.addAll(p.models);
    }

    /** 用 ProviderConfig 覆盖 Profile 的供应商相关字段。 */
    private static void fillProfile(Profile p, ProviderConfig pc) {
        p.providerName = pc.name;
        p.provider = pc.name;
        p.enabled = pc.enabled;
        p.baseUrl = pc.baseUrl;
        p.key = pc.key;
        p.keys = pc.keys;
        p.keyPool = pc.keyPool;
        p.upstream = pc.upstream;
        p.fullUrl = pc.fullUrl;
        p.insecureTLS = pc.insecureTLS;
        p.currentModel = pc.currentModel;
        p.keyMarks.clear();
        p.keyMarks.putAll(pc.keyMarks);
        p.models.clear();
        p.models.addAll(pc.models);
    }

    /** 按供应商名构造 Profile（全局设置继承当前，供应商字段用该条配置）。 */
    public static Profile profileFor(Context ctx, String name) {
        Profile globals = load(ctx);
        if (name == null || name.trim().isEmpty()
                || name.equals(globals.providerName)) {
            return globals;
        }
        for (ProviderConfig pc : providers(ctx)) {
            if (pc.name.equals(name)) {
                Profile p = new Profile();
                p.systemPrompt = globals.systemPrompt;
                p.effort = globals.effort;
                p.retry = globals.retry;
                p.toolRounds = globals.toolRounds;
                p.translateThinking = globals.translateThinking;
                p.thinkingModel = globals.thinkingModel;
                fillProfile(p, pc);
                return p;
            }
        }
        return globals;
    }

    /** 切换活动供应商（把它的配置叠加到当前 Profile 并保存）。 */
    public static void activate(Context ctx, String name) {
        Profile base = load(ctx);
        if (name == null || name.isEmpty()) return;
        for (ProviderConfig pc : providers(ctx)) {
            if (pc.name.equals(name)) {
                fillProfile(base, pc);
                save(ctx, base);
                return;
            }
        }
    }

    /** 保存一条供应商配置（存在则替换，否则追加）；active 为空时设为它。 */
    public static void saveProvider(Context ctx, Profile providerProfile,
                                    boolean makeActive) {
        saveProvider(ctx, providerProfile, makeActive, null);
    }

    /** oldName 用于重命名：按旧名找到原条目再改成新名。 */
    public static void saveProvider(Context ctx, Profile providerProfile,
                                    boolean makeActive, String oldName) {
        List<ProviderConfig> list = providers(ctx);
        String active = activeName(ctx);
        String target = providerProfile.providerName == null
                ? "" : providerProfile.providerName.trim();
        if (target.isEmpty()) target = "未命名供应商";
        providerProfile.providerName = target;
        ProviderConfig pc = null;
        String match = oldName == null || oldName.trim().isEmpty() ? target : oldName.trim();
        for (ProviderConfig x : list) {
            if (x.name.equals(match)) {
                pc = x;
                break;
            }
        }
        if (pc == null) {
            for (ProviderConfig x : list) {
                if (x.name.equals(target)) {
                    pc = x;
                    break;
                }
            }
        }
        if (pc == null) {
            pc = new ProviderConfig();
            list.add(pc);
        }
        // 改名撞上另一条：合并到当前条目
        for (int i = list.size() - 1; i >= 0; i--) {
            if (list.get(i) != pc && list.get(i).name.equals(target)) list.remove(i);
        }
        String old = pc.name;
        fillProvider(pc, providerProfile);
        if ((!old.isEmpty() && active.equals(old)) || makeActive || active.isEmpty()) {
            active = pc.name;
        }
        writeProviders(ctx, list, active);
        if (active.equals(pc.name)) {
            Profile cur = load(ctx);
            fillProfile(cur, pc);
            save(ctx, cur);
        }
    }

    /** 删除供应商；活动项被删时自动切换到第一条。 */
    public static void deleteProviders(Context ctx, List<String> names) {
        List<ProviderConfig> list = providers(ctx);
        String active = activeName(ctx);
        for (int i = list.size() - 1; i >= 0; i--) {
            if (names.contains(list.get(i).name)) {
                if (list.get(i).name.equals(active)) active = "";
                list.remove(i);
            }
        }
        if (active.isEmpty() && !list.isEmpty()) active = list.get(0).name;
        writeProviders(ctx, list, active);
        Profile cur = load(ctx);
        if (active.isEmpty()) {
            cur.providerName = "";
            cur.provider = "自定义";
            cur.baseUrl = "";
            cur.key = "";
            cur.keys = "";
            cur.models.clear();
            cur.currentModel = "";
            save(ctx, cur);
        } else {
            for (ProviderConfig pc : list) {
                if (pc.name.equals(active)) {
                    fillProfile(cur, pc);
                    save(ctx, cur);
                    break;
                }
            }
        }
    }

    /** 设置供应商启用状态。 */
    public static void setProvidersEnabled(Context ctx, List<String> names, boolean enabled) {
        List<ProviderConfig> list = providers(ctx);
        for (ProviderConfig pc : list) {
            if (names.contains(pc.name)) pc.enabled = enabled;
        }
        writeProviders(ctx, list, activeName(ctx));
    }

    public static ProviderConfig findProvider(Context ctx, String name) {
        for (ProviderConfig pc : providers(ctx)) {
            if (pc.name.equals(name)) return pc;
        }
        return null;
    }

    /** 选中某个供应商下的模型（同时激活该供应商）。 */
    public static void setCurrentModel(Context ctx, String provider, String modelId) {
        List<ProviderConfig> list = providers(ctx);
        for (ProviderConfig pc : list) {
            if (pc.name.equals(provider)) {
                pc.currentModel = modelId;
                writeProviders(ctx, list, provider);
                activate(ctx, provider);
                return;
            }
        }
    }

    /** 修改/重命名一条模型配置。 */
    public static void updateModel(Context ctx, String provider, String oldId,
                                   ModelInfo info, String newId) {
        List<ProviderConfig> list = providers(ctx);
        for (ProviderConfig pc : list) {
            if (!pc.name.equals(provider)) continue;
            for (ModelInfo m : pc.models) {
                if (m.id.equals(oldId)) {
                    m.id = newId == null || newId.trim().isEmpty() ? oldId : newId.trim();
                    m.enabled = info.enabled;
                    m.vision = info.vision;
                    m.tools = info.tools;
                    m.ctxIn = info.ctxIn;
                    m.ctxOut = info.ctxOut;
                    if (oldId.equals(pc.currentModel)) pc.currentModel = m.id;
                    break;
                }
            }
            break;
        }
        writeProviders(ctx, list, activeName(ctx));
        if (provider.equals(activeName(ctx))) activate(ctx, provider);
    }

    public static void removeModel(Context ctx, String provider, String id) {
        List<ProviderConfig> list = providers(ctx);
        for (ProviderConfig pc : list) {
            if (!pc.name.equals(provider)) continue;
            for (int i = pc.models.size() - 1; i >= 0; i--) {
                if (pc.models.get(i).id.equals(id)) pc.models.remove(i);
            }
            if (id.equals(pc.currentModel)) {
                pc.currentModel = pc.models.isEmpty() ? "" : pc.models.get(0).id;
            }
            break;
        }
        writeProviders(ctx, list, activeName(ctx));
        if (provider.equals(activeName(ctx))) activate(ctx, provider);
    }

    /** 追加模型目录（导入用）。 */
    public static void addModels(Context ctx, String provider, List<String> ids) {
        List<ProviderConfig> list = providers(ctx);
        for (ProviderConfig pc : list) {
            if (!pc.name.equals(provider)) continue;
            for (String id : ids) {
                boolean has = false;
                for (ModelInfo m : pc.models) {
                    if (m.id.equals(id)) {
                        has = true;
                        break;
                    }
                }
                if (!has) pc.models.add(new ModelInfo(id));
            }
            if (pc.currentModel.isEmpty() && !pc.models.isEmpty()) {
                pc.currentModel = pc.models.get(0).id;
            }
            break;
        }
        writeProviders(ctx, list, activeName(ctx));
        if (provider.equals(activeName(ctx))) activate(ctx, provider);
    }

    /** 首次启动/旧版：把当前 Profile 迁成一条供应商配置，并用活动项覆盖。 */
    private static void overlayActive(Context ctx, Profile p) {
        List<ProviderConfig> list = providers(ctx);
        String active = activeName(ctx);
        if (list.isEmpty()) {
            ProviderConfig pc = new ProviderConfig();
            fillProvider(pc, p);
            list.add(pc);
            writeProviders(ctx, list, pc.name);
            p.providerName = pc.name;
            return;
        }
        ProviderConfig pick = null;
        for (ProviderConfig pc : list) {
            if (pc.name.equals(active)) {
                pick = pc;
                break;
            }
        }
        if (pick == null) pick = list.get(0);
        fillProfile(p, pick);
        if (!pick.name.equals(active)) {
            writeProviders(ctx, list, pick.name);
        }
    }

    public static Profile load(Context ctx) {
        Profile p = new Profile();
        File f = file(ctx);
        if (f.isFile()) {
            try {
                byte[] buf = new byte[(int) f.length()];
                FileInputStream in = new FileInputStream(f);
                try {
                    int off = 0;
                    while (off < buf.length) {
                        int n = in.read(buf, off, buf.length - off);
                        if (n < 0) break;
                        off += n;
                    }
                } finally {
                    in.close();
                }
                JSONObject o = new JSONObject(new String(buf, StandardCharsets.UTF_8));
                p.providerName = o.optString("providerName", "");
                p.provider = o.optString("provider", p.provider);
                p.enabled = o.optBoolean("enabled", true);
                p.upstream = o.optString("upstream", "OpenAI");
                p.fullUrl = o.optBoolean("fullUrl", false);
                p.baseUrl = o.optString("baseUrl", "");
                p.key = o.optString("key", "");
                p.keys = o.optString("keys", "");
                p.keyPool = o.optBoolean("keyPool", true);
                p.insecureTLS = o.optBoolean("insecureTLS", true);
                JSONObject marks = o.optJSONObject("keyMarks");
                if (marks != null) {
                    java.util.Iterator<String> it = marks.keys();
                    while (it.hasNext()) {
                        String k = it.next();
                        p.keyMarks.put(k, marks.optInt(k, 0));
                    }
                }
                p.systemPrompt = o.optString("systemPrompt", "");
                p.currentModel = o.optString("currentModel", "");
                p.effort = o.optString("effort", p.effort);
                p.retry = o.optInt("retry", 5);
                p.toolRounds = o.optInt("toolRounds", 600);
                if (p.toolRounds == 0 || p.toolRounds < -1) p.toolRounds = 600;
                p.translateThinking = o.optBoolean("translateThinking", true);
                p.thinkingModel = o.optString("thinkingModel", "");
                JSONArray arr = o.optJSONArray("models");
                if (arr != null) {
                    for (int i = 0; i < arr.length(); i++) {
                        JSONObject m = arr.getJSONObject(i);
                        ModelInfo info = new ModelInfo();
                        info.id = m.optString("id", "");
                        info.enabled = m.optBoolean("enabled", true);
                        info.vision = m.optBoolean("vision", false);
                        info.audioOut = m.optBoolean("audioOut", false);
                        info.videoOut = m.optBoolean("videoOut", false);
                        info.imageOut = m.optBoolean("imageOut", false);
                        info.audio = m.optBoolean("audio", false);
                        info.video = m.optBoolean("video", false);
                        info.tools = m.optBoolean("tools", true);
                        info.reasoning = m.optBoolean("reasoning", false);
                        info.disableThink = m.optBoolean("disableThink", false);
                        info.efforts = m.optString("efforts", "");
                        info.ctxIn = m.optInt("ctxIn", 128000);
                        info.ctxOut = m.optInt("ctxOut", 32768);
                        if (!info.id.isEmpty()) p.models.add(info);
                    }
                }
                overlayActive(ctx, p);
                migrateRetry(ctx, p);
                return p;
            } catch (Exception ignored) {
            }
        }
        migrate(ctx, p);
        overlayActive(ctx, p);
        migrateRetry(ctx, p);
        return p;
    }

    /** 一次性把旧默认重试次数 2 提升为新默认 5（并落盘）。 */
    private static void migrateRetry(Context ctx, Profile p) {
        SharedPreferences app = ctx.getSharedPreferences("app", Context.MODE_PRIVATE);
        if (!app.getBoolean("retry5_persisted", false)) {
            app.edit().putBoolean("retry5_persisted", true).apply();
            if (p.retry == 2) {
                p.retry = 5;
                save(ctx, p);
            }
        }
    }

    /** 旧版 api 偏好迁移成一份默认档案。 */
    private static void migrate(Context ctx, Profile p) {
        SharedPreferences old = ctx.getSharedPreferences("api", Context.MODE_PRIVATE);
        p.baseUrl = old.getString("baseUrl", "");
        p.key = old.getString("key", "");
        p.systemPrompt = old.getString("systemPrompt", "");
        String model = old.getString("model", "").trim();
        if (!model.isEmpty()) {
            p.models.add(new ModelInfo(model));
            p.currentModel = model;
        }
        if (!p.baseUrl.isEmpty() || !model.isEmpty()) save(ctx, p);
    }

    public static void save(Context ctx, Profile p) {
        try {
            JSONObject o = new JSONObject()
                    .put("providerName", p.providerName)
                    .put("provider", p.provider)
                    .put("enabled", p.enabled)
                    .put("upstream", p.upstream)
                    .put("fullUrl", p.fullUrl)
                    .put("baseUrl", p.baseUrl)
                    .put("key", p.key)
                    .put("keys", p.keys)
                    .put("keyPool", p.keyPool)
                    .put("insecureTLS", p.insecureTLS)
                    .put("keyMarks", new JSONObject(p.keyMarks))
                    .put("systemPrompt", p.systemPrompt)
                    .put("currentModel", p.currentModel)
                    .put("effort", p.effort)
                    .put("retry", p.retry)
                    .put("toolRounds", p.toolRounds)
                    .put("translateThinking", p.translateThinking)
                    .put("thinkingModel", p.thinkingModel);
            JSONArray arr = new JSONArray();
            for (ModelInfo m : p.models) {
                arr.put(new JSONObject()
                        .put("id", m.id)
                        .put("enabled", m.enabled)
                        .put("vision", m.vision)
                        .put("imageOut", m.imageOut)
                        .put("audioOut", m.audioOut)
                        .put("videoOut", m.videoOut)
                        .put("audio", m.audio)
                        .put("video", m.video)
                        .put("tools", m.tools)
                        .put("reasoning", m.reasoning)
                        .put("disableThink", m.disableThink)
                        .put("efforts", m.efforts)
                        .put("ctxIn", m.ctxIn)
                        .put("ctxOut", m.ctxOut));
            }
            o.put("models", arr);
            File f = file(ctx);
            File tmp = new File(f.getParentFile(), "profile.json.tmp");
            FileOutputStream out = new FileOutputStream(tmp);
            try {
                out.write(o.toString().getBytes(StandardCharsets.UTF_8));
            } finally {
                out.close();
            }
            //noinspection ResultOfMethodCallIgnored
            f.delete();
            //noinspection ResultOfMethodCallIgnored
            tmp.renameTo(f);
            syncProvider(ctx, p);
        } catch (Exception ignored) {
        }
    }

    /** 把 Profile 的供应商字段同步进 providers.json（不递归调用 load/save）。 */
    private static void syncProvider(Context ctx, Profile p) {
        if (p.providerName == null || p.providerName.trim().isEmpty()) return;
        List<ProviderConfig> list = providers(ctx);
        ProviderConfig pc = null;
        for (ProviderConfig x : list) {
            if (x.name.equals(p.providerName)) {
                pc = x;
                break;
            }
        }
        if (pc == null) {
            pc = new ProviderConfig();
            list.add(pc);
        }
        fillProvider(pc, p);
        writeProviders(ctx, list, pc.name);
    }

    public static boolean isEnabled(Profile p) {
        return p != null && !p.baseUrl.trim().isEmpty() && !currentId(p).isEmpty();
    }

    public static ModelInfo find(Profile p, String id) {
        for (ModelInfo m : p.models) {
            if (m.id.equals(id)) return m;
        }
        return null;
    }

    /** 当前模型：当前值不在目录里就退到第一个启用的，再退到第一个。 */
    public static ModelInfo current(Profile p) {
        if (p == null) return null;
        ModelInfo m = find(p, p.currentModel);
        if (m != null) return m;
        for (ModelInfo x : p.models) {
            if (x.enabled) return x;
        }
        return p.models.isEmpty() ? null : p.models.get(0);
    }

    public static String currentId(Profile p) {
        ModelInfo m = current(p);
        return m == null ? "" : m.id;
    }

    public static List<ModelInfo> enabled(Profile p) {
        List<ModelInfo> out = new ArrayList<>();
        if (p == null) return out;
        for (ModelInfo m : p.models) {
            if (m.enabled) out.add(m);
        }
        return out;
    }

    public static String effortLabel(String effort) {
        for (int i = 0; i < EFFORTS.length; i++) {
            if (EFFORTS[i].equals(effort)) return EFFORT_LABELS[i];
        }
        return effort;
    }

    /** 将 128k/1m 等人类可读容量转换为 token 数。 */
    public static int parseTokenValue(String raw, int def) {
        if (raw == null) return def;
        String s = raw.trim().toLowerCase();
        if (s.isEmpty()) return def;
        try {
            long multiplier = 1;
            if (s.endsWith("k")) {
                multiplier = 1000;
                s = s.substring(0, s.length() - 1).trim();
            } else if (s.endsWith("m")) {
                multiplier = 1000000;
                s = s.substring(0, s.length() - 1).trim();
            }
            double value = Double.parseDouble(s) * multiplier;
            if (value <= 0 || value > Integer.MAX_VALUE) return def;
            return (int) value;
        } catch (Exception ignored) {
            return def;
        }
    }

    /** token 数转回 128k/1m 风格的显示。 */
    public static String formatTokenValue(int tokens) {
        if (tokens > 0 && tokens % 1000000 == 0) return (tokens / 1000000) + "m";
        if (tokens > 0 && tokens % 1000 == 0) return (tokens / 1000) + "k";
        return String.valueOf(tokens);
    }

    /** 工具轮数解析：默认 600，-1 不限，非法值回退默认。 */
    public static int parseToolRounds(String raw) {
        if (raw == null) return 600;
        String s = raw.trim();
        if (s.isEmpty()) return 600;
        try {
            int v = Integer.parseInt(s);
            if (v == -1) return -1;
            if (v < 1) return 600;
            return Math.min(v, 100000);
        } catch (Exception ignored) {
            return 600;
        }
    }

    public static int guessCtx(String id) {
        String m = id == null ? "" : id.toLowerCase();
        if (m.contains("claude")) return 200000;
        if (m.contains("qwen") || m.contains("glm") || m.contains("kimi")
                || m.contains("moonshot")) return 131072;
        if (m.contains("gemini")) return 1000000;
        if (m.contains("deepseek")) {
            // DeepSeek v4 / flash / pro 系列是 1M 上下文
            if (m.contains("v4") || m.contains("flash") || m.contains("pro")) {
                return 1000000;
            }
            return 128000;
        }
        if (m.contains("gpt")) return 128000;
        return 128000;
    }
}