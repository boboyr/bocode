package com.bocode.app;

import android.content.Context;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.net.URLEncoder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** 网页搜索后端：Bing RSS（免 Key）/ Tavily / Brave / SerpAPI / Bing / 自定义。 */
public final class WebSearch {

    public static final String[][] BACKENDS = {
            {"bing_rss", "Bing RSS Free"},
            {"tavily", "Tavily"},
            {"brave", "Brave Search"},
            {"serpapi", "SerpAPI"},
            {"bing", "Bing Search"},
            {"custom", "自定义"},
    };

    private WebSearch() {
    }

    public static String label(String id) {
        for (String[] b : BACKENDS) {
            if (b[0].equals(id)) return b[1];
        }
        return id;
    }

    public static String search(Context ctx, String query) {
        String backend = AppPrefs.searchBackend(ctx);
        String key = AppPrefs.searchKey(ctx).trim();
        try {
            switch (backend) {
                case "tavily":
                    return tavily(query, key);
                case "brave":
                    return brave(query, key);
                case "serpapi":
                    return serpapi(query, key);
                case "bing":
                    return bingApi(query, key);
                case "custom":
                    return custom(query, key, AppPrefs.searchUrl(ctx).trim());
                default:
                    return bingRss(query);
            }
        } catch (Exception e) {
            return "(搜索失败: " + e.getMessage() + ")";
        }
    }

    // ---------------------------------------------------------------- Bing RSS

    private static String bingRss(String q) throws Exception {
        String body = get("https://www.bing.com/search?format=rss&q=" + enc(q), null, null);
        List<String[]> items = new ArrayList<>();
        Matcher m = Pattern.compile("<item>(.*?)</item>", Pattern.DOTALL)
                .matcher(body);
        while (m.find() && items.size() < 6) {
            String item = m.group(1);
            String title = tag(item, "title");
            String link = tag(item, "link");
            String desc = strip(tag(item, "description"));
            items.add(new String[]{title, link, desc});
        }
        return format(items);
    }

    private static String tag(String xml, String name) {
        Matcher m = Pattern.compile("<" + name + ">(.*?)</" + name + ">", Pattern.DOTALL)
                .matcher(xml);
        if (!m.find()) return "";
        String v = m.group(1);
        v = v.replace("<![CDATA[", "").replace("]]>", "");
        return v.trim();
    }

    private static String strip(String s) {
        return s.replaceAll("<[^>]+>", "").replace("&amp;", "&").replace("&lt;", "<")
                .replace("&gt;", ">").replace("&quot;", "\"").replace("&#39;", "'").trim();
    }

    // ---------------------------------------------------------------- Tavily

    private static String tavily(String q, String key) throws Exception {
        JSONObject req = new JSONObject()
                .put("api_key", key)
                .put("query", q)
                .put("max_results", 5)
                .put("search_depth", "basic");
        JSONObject json = new JSONObject(postJson("https://api.tavily.com/search", req, null));
        List<String[]> items = new ArrayList<>();
        JSONArray arr = json.optJSONArray("results");
        if (arr != null) {
            for (int i = 0; i < arr.length(); i++) {
                JSONObject o = arr.getJSONObject(i);
                items.add(new String[]{o.optString("title"), o.optString("url"),
                        o.optString("content")});
            }
        }
        return format(items);
    }

    // ---------------------------------------------------------------- Brave

    private static String brave(String q, String key) throws Exception {
        String body = get("https://api.search.brave.com/res/v1/web/search?count=5&q=" + enc(q),
                key.isEmpty() ? null : "X-Subscription-Token", key);
        JSONObject json = new JSONObject(body);
        JSONObject web = json.optJSONObject("web");
        JSONArray arr = web == null ? null : web.optJSONArray("results");
        List<String[]> items = new ArrayList<>();
        if (arr != null) {
            for (int i = 0; i < arr.length() && i < 5; i++) {
                JSONObject o = arr.getJSONObject(i);
                items.add(new String[]{o.optString("title"), o.optString("url"),
                        o.optString("description")});
            }
        }
        return format(items);
    }

    // -------------------------------------------------------------- SerpAPI

    private static String serpapi(String q, String key) throws Exception {
        String body = get("https://serpapi.com/search.json?engine=google&num=5&q=" + enc(q)
                + "&api_key=" + enc(key), null, null);
        JSONObject json = new JSONObject(body);
        JSONArray arr = json.optJSONArray("organic_results");
        List<String[]> items = new ArrayList<>();
        if (arr != null) {
            for (int i = 0; i < arr.length() && i < 5; i++) {
                JSONObject o = arr.getJSONObject(i);
                items.add(new String[]{o.optString("title"), o.optString("link"),
                        o.optString("snippet")});
            }
        }
        return format(items);
    }

    // ------------------------------------------------------------- Bing API

    private static String bingApi(String q, String key) throws Exception {
        String body = get("https://api.bing.microsoft.com/v7.0/search?count=5&q=" + enc(q),
                "Ocp-Apim-Subscription-Key", key);
        JSONObject json = new JSONObject(body);
        JSONObject web = json.optJSONObject("webPages");
        JSONArray arr = web == null ? null : web.optJSONArray("value");
        List<String[]> items = new ArrayList<>();
        if (arr != null) {
            for (int i = 0; i < arr.length() && i < 5; i++) {
                JSONObject o = arr.getJSONObject(i);
                items.add(new String[]{o.optString("name"), o.optString("url"),
                        o.optString("snippet")});
            }
        }
        return format(items);
    }

    // -------------------------------------------------------------- 自定义

    private static String custom(String q, String key, String tpl) throws Exception {
        if (tpl.isEmpty()) return "(自定义搜索未配置 URL 模板)";
        String url = tpl.replace("{q}", enc(q));
        String body = get(url, key.isEmpty() ? null : "Authorization", "Bearer " + key);
        try {
            JSONObject json = new JSONObject(body);
            for (String k : new String[]{"results", "items", "organic_results", "data"}) {
                JSONArray arr = json.optJSONArray(k);
                if (arr == null) continue;
                List<String[]> items = new ArrayList<>();
                for (int i = 0; i < arr.length() && i < 5; i++) {
                    JSONObject o = arr.optJSONObject(i);
                    if (o == null) continue;
                    items.add(new String[]{o.optString("title", o.optString("name")),
                            o.optString("url", o.optString("link")),
                            o.optString("snippet", o.optString("description",
                                    o.optString("content")))});
                }
                if (!items.isEmpty()) return format(items);
            }
        } catch (Exception ignored) {
        }
        return body.length() > 2000 ? body.substring(0, 2000) : body;
    }

    private static String format(List<String[]> items) {
        if (items.isEmpty()) return "(没有搜索结果)";
        StringBuilder sb = new StringBuilder();
        int i = 1;
        for (String[] it : items) {
            sb.append(i++).append(". ").append(it[0]).append('\n');
            if (!it[1].isEmpty()) sb.append(it[1]).append('\n');
            if (!it[2].isEmpty()) {
                String d = it[2];
                if (d.length() > 300) d = d.substring(0, 300) + "…";
                sb.append(d).append('\n');
            }
            sb.append('\n');
        }
        return sb.toString().trim();
    }

    // ---------------------------------------------------------------- HTTP

    private static String enc(String s) throws Exception {
        return URLEncoder.encode(s, "UTF-8");
    }

    private static String get(String url, String header, String headerValue) throws Exception {
        HttpURLConnection conn = (HttpURLConnection) new URL(url).openConnection();
        conn.setConnectTimeout(10000);
        conn.setReadTimeout(15000);
        conn.setRequestProperty("User-Agent", "bocode/1.6");
        if (header != null && headerValue != null && !headerValue.isEmpty()) {
            conn.setRequestProperty(header, headerValue);
        }
        int code = conn.getResponseCode();
        String body = readAll(code >= 400 ? conn.getErrorStream() : conn.getInputStream());
        conn.disconnect();
        if (code != 200) throw new Exception("HTTP " + code + " " + cut(body));
        return body;
    }

    private static String postJson(String url, JSONObject body, String auth)
            throws Exception {
        HttpURLConnection conn = (HttpURLConnection) new URL(url).openConnection();
        conn.setConnectTimeout(10000);
        conn.setReadTimeout(20000);
        conn.setRequestMethod("POST");
        conn.setDoOutput(true);
        conn.setRequestProperty("Content-Type", "application/json");
        conn.setRequestProperty("User-Agent", "bocode/1.6");
        if (auth != null && !auth.isEmpty()) conn.setRequestProperty("Authorization", auth);
        OutputStream out = conn.getOutputStream();
        try {
            out.write(body.toString().getBytes(StandardCharsets.UTF_8));
        } finally {
            out.close();
        }
        int code = conn.getResponseCode();
        String resp = readAll(code >= 400 ? conn.getErrorStream() : conn.getInputStream());
        conn.disconnect();
        if (code != 200) throw new Exception("HTTP " + code + " " + cut(resp));
        return resp;
    }

    private static String readAll(InputStream in) throws Exception {
        if (in == null) return "";
        BufferedReader r = new BufferedReader(new InputStreamReader(in, StandardCharsets.UTF_8));
        StringBuilder sb = new StringBuilder();
        try {
            char[] buf = new char[8192];
            int n;
            while ((n = r.read(buf)) >= 0) sb.append(buf, 0, n);
        } finally {
            r.close();
        }
        return sb.toString();
    }

    private static String cut(String s) {
        return s.length() > 160 ? s.substring(0, 160) : s;
    }
}