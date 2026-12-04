package com.bocode.app;

import android.content.Context;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * MCP（Model Context Protocol）客户端：管理 HTTP 服务器（files/mcp/servers.json），
 * 每次对话前拉取 tools/list，把工具以 mcp__<server>__<tool> 暴露给模型。
 * 采用无状态握手（initialize → tools/list / tools/call），兼容 streamable HTTP。
 */
public final class Mcp {

    public static final class Server {
        public String name = "";
        public String url = "";
    }

    public static final class ToolInfo {
        public String wire;
        public String server;
        public String tool;
        public String description;
        public JSONObject schema;
    }

    private static final Object LOCK = new Object();
    private static final List<ToolInfo> CACHE = new ArrayList<>();
    private static long cacheAt;

    private Mcp() {
    }

    // ------------------------------------------------------------------ 配置

    private static File file(Context ctx) {
        File dir = new File(ctx.getFilesDir(), "mcp");
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        return new File(dir, "servers.json");
    }

    public static List<Server> list(Context ctx) {
        List<Server> out = new ArrayList<>();
        File f = file(ctx);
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
            JSONArray arr = new JSONObject(new String(buf, StandardCharsets.UTF_8))
                    .optJSONArray("servers");
            if (arr != null) {
                for (int i = 0; i < arr.length(); i++) {
                    JSONObject o = arr.getJSONObject(i);
                    Server s = new Server();
                    s.name = o.optString("name", "");
                    s.url = o.optString("url", "");
                    if (!s.url.isEmpty()) out.add(s);
                }
            }
        } catch (Exception ignored) {
        }
        return out;
    }

    public static void save(Context ctx, List<Server> servers) {
        try {
            JSONArray arr = new JSONArray();
            for (Server s : servers) {
                arr.put(new JSONObject().put("name", s.name).put("url", s.url));
            }
            File f = file(ctx);
            File tmp = new File(f.getParentFile(), "servers.json.tmp");
            FileOutputStream out = new FileOutputStream(tmp);
            try {
                out.write(new JSONObject().put("servers", arr)
                        .toString().getBytes(StandardCharsets.UTF_8));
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

    public static void invalidateCache() {
        synchronized (LOCK) {
            CACHE.clear();
            cacheAt = 0;
        }
    }

    public static String promptSection(Context ctx) {
        List<Server> l = list(ctx);
        if (l.isEmpty()) return "";
        StringBuilder sb = new StringBuilder("\n已接入 MCP 服务器：");
        for (int i = 0; i < l.size(); i++) {
            if (i > 0) sb.append("、");
            sb.append(l.get(i).name);
        }
        return sb.append("。它们的工具以 mcp__ 开头，需要时直接调用。\n").toString();
    }

    // ------------------------------------------------------------------ 工具

    /** 汇总所有 MCP 服务器的工具（60 秒缓存）。阻塞，调用方放后台线程。 */
    public static List<ToolInfo> fetchTools(Context ctx) {
        synchronized (LOCK) {
            long now = System.currentTimeMillis();
            if (now - cacheAt < 60000 && !CACHE.isEmpty()) {
                return new ArrayList<>(CACHE);
            }
            List<ToolInfo> out = new ArrayList<>();
            for (Server s : list(ctx)) {
                try {
                    String sid = initialize(s.url);
                    JSONObject resp = rpc(s.url, sid,
                            request(2, "tools/list", new JSONObject()), null);
                    JSONObject result = resp == null ? null : resp.optJSONObject("result");
                    JSONArray tools = result == null ? null : result.optJSONArray("tools");
                    if (tools == null) continue;
                    for (int i = 0; i < tools.length(); i++) {
                        JSONObject t = tools.getJSONObject(i);
                        String tool = t.optString("name", "");
                        if (tool.isEmpty()) continue;
                        ToolInfo info = new ToolInfo();
                        info.server = s.name;
                        info.tool = tool;
                        info.wire = wire(s.name, tool);
                        info.description = "[" + s.name + "] " + t.optString("description", "");
                        info.schema = t.optJSONObject("inputSchema");
                        if (info.schema == null) {
                            info.schema = new JSONObject()
                                    .put("type", "object")
                                    .put("properties", new JSONObject());
                        }
                        out.add(info);
                    }
                } catch (Exception ignored) {
                    // 单个服务器不可用不影响其它服务器与本地工具
                }
            }
            CACHE.clear();
            CACHE.addAll(out);
            cacheAt = now;
            return new ArrayList<>(out);
        }
    }

    /** 按模型给出的 wire 名调用 MCP 工具。阻塞。 */
    public static String callToolByWire(Context ctx, String wire, JSONObject args) {
        Server server = null;
        String tool = null;
        for (ToolInfo t : fetchTools(ctx)) {
            if (t.wire.equals(wire)) {
                tool = t.tool;
                for (Server s : list(ctx)) {
                    if (s.name.equals(t.server)) server = s;
                }
                break;
            }
        }
        if (server == null || tool == null) {
            return "（未知 MCP 工具: " + wire + "）";
        }
        try {
            String sid = initialize(server.url);
            JSONObject params = new JSONObject()
                    .put("name", tool)
                    .put("arguments", args == null ? new JSONObject() : args);
            JSONObject resp = rpc(server.url, sid, request(3, "tools/call", params), null);
            if (resp == null) return "（MCP 无响应）";
            if (resp.has("error")) return "（MCP 错误: " + resp.optJSONObject("error") + "）";
            JSONObject result = resp.optJSONObject("result");
            if (result == null) return "（MCP 返回为空）";
            StringBuilder sb = new StringBuilder();
            JSONArray content = result.optJSONArray("content");
            if (content != null) {
                for (int i = 0; i < content.length(); i++) {
                    JSONObject c = content.optJSONObject(i);
                    if (c != null && "text".equals(c.optString("type"))) {
                        sb.append(c.optString("text", "")).append('\n');
                    }
                }
            }
            String text = sb.toString().trim();
            if (text.isEmpty()) {
                text = result.toString();
                if (text.length() > 800) text = text.substring(0, 800) + "…";
            }
            if (result.optBoolean("isError", false)) text = "[工具返回错误] " + text;
            return text;
        } catch (Exception e) {
            return "(MCP 调用失败: " + e.getMessage() + ")";
        }
    }

    /** 菜单里的「测试」：握手 + tools/list，返回摘要；失败抛异常。 */
    public static String test(Server s) throws Exception {
        String sid = initialize(s.url);
        JSONObject resp = rpc(s.url, sid, request(2, "tools/list", new JSONObject()), null);
        if (resp == null) throw new IOException("无响应");
        if (resp.has("error")) throw new IOException("错误: " + resp.optJSONObject("error"));
        JSONObject result = resp.optJSONObject("result");
        JSONArray tools = result == null ? null : result.optJSONArray("tools");
        int n = tools == null ? 0 : tools.length();
        StringBuilder sb = new StringBuilder("连接成功，共 ").append(n).append(" 个工具：");
        for (int i = 0; i < Math.min(n, 8); i++) {
            sb.append("\n- ").append(tools.getJSONObject(i).optString("name", ""));
        }
        if (n > 8) sb.append("\n…");
        return sb.toString();
    }

    private static String wire(String server, String tool) {
        return "mcp__" + sanitize(server) + "__" + sanitize(tool);
    }

    private static String sanitize(String s) {
        return s.replaceAll("[^A-Za-z0-9_-]", "_");
    }

    // ---------------------------------------------------------------- JSON-RPC

    private static JSONObject request(int id, String method, JSONObject params)
            throws JSONException {
        return new JSONObject()
                .put("jsonrpc", "2.0")
                .put("id", id)
                .put("method", method)
                .put("params", params);
    }

    private static String initialize(String url) throws Exception {
        String[] sid = new String[1];
        JSONObject init = request(1, "initialize", new JSONObject()
                .put("protocolVersion", "2024-11-05")
                .put("capabilities", new JSONObject())
                .put("clientInfo", new JSONObject()
                        .put("name", "bocode")
                        .put("version", "1.3.0")));
        JSONObject resp = rpc(url, null, init, sid);
        if (resp == null) throw new IOException("initialize 无响应");
        if (resp.has("error")) throw new IOException("initialize 失败: " + resp.optJSONObject("error"));
        try {
            rpc(url, sid[0], new JSONObject()
                    .put("jsonrpc", "2.0")
                    .put("method", "notifications/initialized"), null);
        } catch (Exception ignored) {
        }
        return sid[0];
    }

    private static JSONObject rpc(String url, String sessionId, JSONObject body,
                                  String[] sidOut) throws Exception {
        HttpURLConnection conn = (HttpURLConnection) new URL(url).openConnection();
        conn.setConnectTimeout(8000);
        conn.setReadTimeout(30000);
        conn.setRequestMethod("POST");
        conn.setDoOutput(true);
        conn.setRequestProperty("Content-Type", "application/json");
        conn.setRequestProperty("Accept", "application/json, text/event-stream");
        conn.setRequestProperty("Accept-Encoding", "identity");
        if (sessionId != null) {
            conn.setRequestProperty("Mcp-Session-Id", sessionId);
        }
        OutputStream out = conn.getOutputStream();
        try {
            out.write(body.toString().getBytes(StandardCharsets.UTF_8));
        } finally {
            out.close();
        }
        int code = conn.getResponseCode();
        String sid = conn.getHeaderField("Mcp-Session-Id");
        if (sid != null && sidOut != null) sidOut[0] = sid;
        if (code != 200 && code != 202) {
            String err = readAll(conn.getErrorStream());
            throw new IOException("HTTP " + code + ": "
                    + (err.length() > 200 ? err.substring(0, 200) : err));
        }
        String ct = conn.getContentType();
        String resp;
        try {
            resp = readAll(conn.getInputStream());
        } catch (Exception e) {
            resp = "";
        }
        if (resp.trim().isEmpty()) return null;
        if (ct != null && ct.toLowerCase().contains("text/event-stream")) {
            JSONObject last = null;
            for (String line : resp.split("\n")) {
                line = line.trim();
                if (!line.startsWith("data:")) continue;
                String payload = line.substring(5).trim();
                if (payload.isEmpty()) continue;
                try {
                    JSONObject o = new JSONObject(payload);
                    Object want = body.opt("id");
                    Object got = o.opt("id");
                    if (want != null && got != null && String.valueOf(want).equals(String.valueOf(got))) {
                        return o;
                    }
                    last = o;
                } catch (JSONException ignored) {
                }
            }
            return last;
        }
        return new JSONObject(resp);
    }

    private static String readAll(InputStream in) throws IOException {
        if (in == null) return "";
        StringBuilder sb = new StringBuilder();
        java.io.BufferedReader r = new java.io.BufferedReader(
                new java.io.InputStreamReader(in, StandardCharsets.UTF_8));
        try {
            char[] buf = new char[8192];
            int n;
            while ((n = r.read(buf)) >= 0) sb.append(buf, 0, n);
        } finally {
            r.close();
        }
        return sb.toString();
    }
}