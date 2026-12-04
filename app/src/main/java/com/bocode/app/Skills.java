package com.bocode.app;

import android.content.Context;
import android.content.SharedPreferences;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * 技能库：全局 files/skills/<name>/SKILL.md，项目 <工作区>/.bocode/skills/<name>/SKILL.md。
 * 支持 md / zip 导入、GitHub 导入、新建、启停与删除。
 */
public final class Skills {

    public static final class Skill {
        public String name;
        public String desc;
        public File file;
        public boolean global;
        public boolean enabled;
    }

    private Skills() {
    }

    public static File globalDir(Context ctx) {
        File d = new File(ctx.getFilesDir(), "skills");
        //noinspection ResultOfMethodCallIgnored
        d.mkdirs();
        return d;
    }

    public static File projectDir(Context ctx) {
        File d = new File(Workspace.root(ctx), ".bocode/skills");
        //noinspection ResultOfMethodCallIgnored
        d.mkdirs();
        return d;
    }

    private static SharedPreferences prefs(Context ctx) {
        return ctx.getSharedPreferences("skills", Context.MODE_PRIVATE);
    }

    public static List<Skill> list(Context ctx) {
        List<Skill> out = new ArrayList<>();
        scan(globalDir(ctx), true, ctx, out);
        scan(projectDir(ctx), false, ctx, out);
        out.sort((a, b) -> {
            if (a.global != b.global) return a.global ? -1 : 1;
            return a.name.compareToIgnoreCase(b.name);
        });
        return out;
    }

    private static void scan(File root, boolean global, Context ctx, List<Skill> out) {
        File[] dirs = root.listFiles();
        if (dirs == null) return;
        for (File d : dirs) {
            File md = new File(d, "SKILL.md");
            if (!d.isDirectory() || !md.isFile()) continue;
            Skill s = new Skill();
            s.name = d.getName();
            s.file = md;
            s.global = global;
            s.desc = description(md);
            s.enabled = !prefs(ctx).getBoolean("off_" + md.getAbsolutePath(), false);
            out.add(s);
        }
    }

    private static String description(File md) {
        try {
            byte[] b = new byte[(int) Math.min(md.length(), 4096)];
            FileInputStream in = new FileInputStream(md);
            try {
                int n = in.read(b);
                if (n <= 0) return "";
            } finally {
                in.close();
            }
            for (String line : new String(b, StandardCharsets.UTF_8).split("\n")) {
                String t = line.trim();
                if (t.isEmpty() || t.startsWith("#")) continue;
                return t.length() > 80 ? t.substring(0, 80) : t;
            }
        } catch (Exception ignored) {
        }
        return "";
    }

    public static void setEnabled(Context ctx, Skill s, boolean on) {
        prefs(ctx).edit().putBoolean("off_" + s.file.getAbsolutePath(), !on).apply();
        s.enabled = on;
    }

    /** 该技能是否允许对话中自动进化（默认关闭）。 */
    public static boolean isEvolveOn(Context ctx, Skill s) {
        return prefs(ctx).getBoolean("evolve_" + s.file.getAbsolutePath(), false);
    }

    public static void setEvolve(Context ctx, Skill s, boolean on) {
        prefs(ctx).edit().putBoolean("evolve_" + s.file.getAbsolutePath(), on).apply();
    }

    /** 用新内容覆盖技能文件（自动进化用）。 */
    public static boolean updateContent(Context ctx, String name, String content) {
        if (name == null || content == null || content.trim().isEmpty()) return false;
        for (Skill s : list(ctx)) {
            if (s.name.equalsIgnoreCase(name.trim())) {
                try {
                    FileOutputStream out = new FileOutputStream(s.file);
                    try {
                        out.write(content.getBytes(StandardCharsets.UTF_8));
                    } finally {
                        out.close();
                    }
                    return true;
                } catch (Exception e) {
                    return false;
                }
            }
        }
        return false;
    }

    public static String importFile(Context ctx, File src, boolean global) {
        try {
            if (src.isDirectory()) {
                return importDir(ctx, src, 0, global);
            }
            String n = src.getName().toLowerCase();
            if (n.endsWith(".zip")) return importZip(ctx, new FileInputStream(src), src.getName(), global);
            return writeMd(ctx, mdName(src), readText(src), global);
        } catch (Exception e) {
            return null;
        }
    }

    /** 目录导入：自身或向下两层找 SKILL.md，找到第一个。 */
    private static String importDir(Context ctx, File dir, int depth, boolean global)
            throws Exception {
        File md = new File(dir, "SKILL.md");
        if (md.isFile()) {
            return writeMd(ctx, sanitize(dir.getName()), readText(md), global);
        }
        if (depth >= 2) return null;
        File[] subs = dir.listFiles();
        if (subs == null) return null;
        for (File s : subs) {
            if (!s.isDirectory()) continue;
            String r = importDir(ctx, s, depth + 1, global);
            if (r != null) return r;
        }
        return null;
    }

    public static String importStream(Context ctx, String nameHint, InputStream in,
                                      boolean global) {
        try {
            File tmp = new File(ctx.getCacheDir(), "skill-import.tmp");
            FileOutputStream out = new FileOutputStream(tmp);
            try {
                byte[] buf = new byte[8192];
                int n;
                while ((n = in.read(buf)) >= 0) out.write(buf, 0, n);
            } finally {
                out.close();
            }
            String name = importFile(ctx, tmp, global);
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
            if (name == null && nameHint != null) {
                String hint = nameHint.toLowerCase();
                if (hint.endsWith(".zip")) return null;
            }
            return name;
        } catch (Exception e) {
            return null;
        }
    }

    private static String mdName(File f) {
        String n = f.getName();
        int dot = n.lastIndexOf('.');
        if (dot > 0) n = n.substring(0, dot);
        if ("skill".equalsIgnoreCase(n) && f.getParentFile() != null) {
            n = f.getParentFile().getName();
        }
        return sanitize(n);
    }

    private static String sanitize(String name) {
        String n = name == null ? "" : name.trim()
                .replaceAll("[^a-zA-Z0-9_\\-\\u4e00-\\u9fa5]", "_");
        return n.isEmpty() ? "skill" : n;
    }

    public static String create(Context ctx, String name, String content, boolean global) {
        try {
            return writeMd(ctx, sanitize(name), content, global);
        } catch (Exception e) {
            return null;
        }
    }

    /** 读取某个技能当前的 SKILL.md 内容（找不到返回空串）。 */
    public static String readContent(Context ctx, String name) {
        File md = new File(new File(globalDir(ctx), sanitize(name)), "SKILL.md");
        if (!md.isFile()) md = new File(new File(projectDir(ctx), sanitize(name)), "SKILL.md");
        if (!md.isFile()) return "";
        try {
            return readText(md);
        } catch (Exception e) {
            return "";
        }
    }

    /** 合并追加到技能末尾（不存在则创建带 frontmatter 的新技能）。 */
    public static String appendToSkill(Context ctx, String name, String section) {
        String base = readContent(ctx, name);
        String text;
        if (base.isEmpty()) {
            text = "---\nname: " + name + "\ndescription: >-\n  " + name + " 的自动沉淀经验。\n"
                    + "---\n\n# " + name + "\n\n" + section + "\n";
        } else {
            text = base + "\n\n" + section + "\n";
        }
        return create(ctx, name, text, true);
    }

    private static String writeMd(Context ctx, String name, String content, boolean global)
            throws Exception {
        File dir = new File(global ? globalDir(ctx) : projectDir(ctx), name);
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        File md = new File(dir, "SKILL.md");
        FileOutputStream out = new FileOutputStream(md);
        try {
            out.write(content.getBytes(StandardCharsets.UTF_8));
        } finally {
            out.close();
        }
        return name;
    }

    /** zip：找到最浅的 SKILL.md，把它所在目录整体解压成技能。 */
    private static String importZip(Context ctx, InputStream in, String hint, boolean global)
            throws Exception {
        Map<String, byte[]> entries = new HashMap<>();
        int total = 0;
        ZipInputStream zip = new ZipInputStream(in);
        try {
            ZipEntry e;
            byte[] buf = new byte[8192];
            while ((e = zip.getNextEntry()) != null) {
                if (e.isDirectory()) continue;
                ByteArrayOutputStream bo = new ByteArrayOutputStream();
                int n;
                while ((n = zip.read(buf)) >= 0) bo.write(buf, 0, n);
                byte[] data = bo.toByteArray();
                total += data.length;
                if (total > 20 * 1024 * 1024) throw new Exception("zip 过大");
                entries.put(e.getName().replace('\\', '/'), data);
            }
        } finally {
            zip.close();
        }
        String skillPath = null;
        for (String p : entries.keySet()) {
            if (p.equals("SKILL.md") || p.endsWith("/SKILL.md")) {
                if (skillPath == null
                        || p.split("/").length < skillPath.split("/").length) {
                    skillPath = p;
                }
            }
        }
        if (skillPath == null) return null;
        String prefix = skillPath.equals("SKILL.md")
                ? "" : skillPath.substring(0, skillPath.length() - "SKILL.md".length());
        String name;
        if (prefix.isEmpty()) {
            name = sanitize(hint.replaceAll("\\.zip$", ""));
        } else {
            String[] parts = prefix.split("/");
            name = sanitize(parts[0]);
        }
        File dir = new File(global ? globalDir(ctx) : projectDir(ctx), name);
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        for (Map.Entry<String, byte[]> en : entries.entrySet()) {
            String p = en.getKey();
            if (!prefix.isEmpty() && !p.startsWith(prefix)) continue;
            String rel = prefix.isEmpty() ? p : p.substring(prefix.length());
            if (rel.isEmpty()) continue;
            File out = new File(dir, rel);
            File parent = out.getParentFile();
            if (parent != null) {
                //noinspection ResultOfMethodCallIgnored
                parent.mkdirs();
            }
            FileOutputStream fo = new FileOutputStream(out);
            try {
                fo.write(en.getValue());
            } finally {
                fo.close();
            }
        }
        return name;
    }

    /** 从 URL 导入：.md 直链或 GitHub 仓库（尝试 main/master 的 SKILL.md）。 */
    public static String importUrl(Context ctx, String url, boolean global) {
        try {
            String u = url.trim();
            if (u.endsWith(".zip")) {
                InputStream in = openUrl(u);
                String name = importZip(ctx, in, "skill", global);
                in.close();
                return name;
            }
            if (!u.endsWith(".md")) {
                if (u.matches("https?://github\\.com/[^/]+/[^/]+/?.*")) {
                    String base = u.replaceAll("/+$", "");
                    if (base.endsWith(".git")) base = base.substring(0, base.length() - 4);
                    String path = base.substring("https://github.com/".length());
                    String[] seg = path.split("/");
                    String repo = "https://raw.githubusercontent.com/" + seg[0] + "/"
                            + seg[1] + "/";
                    for (String branch : new String[]{"main", "master"}) {
                        for (String file : new String[]{"SKILL.md", "skills/SKILL.md"}) {
                            try {
                                String content = readUrl(repo + branch + "/" + file);
                                return create(ctx, seg[1], content, global);
                            } catch (Exception ignored) {
                            }
                        }
                    }
                    return null;
                }
                // Gitee 仓库：可能是多技能仓库，按 API 树逐个 SKILL.md 安装
                if (u.matches("https?://gitee\\.com/[^/]+/[^/]+/?.*")) {
                    String base = u.replaceAll("/+$", "");
                    if (base.endsWith(".git")) base = base.substring(0, base.length() - 4);
                    String path = base.substring(base.indexOf("gitee.com/")
                            + "gitee.com/".length());
                    String[] seg = path.split("/");
                    if (seg.length < 2) return null;
                    String multi = importGiteeRepo(ctx, seg[0], seg[1], global);
                    if (multi != null) return multi;
                    // 回退：根目录 / skills 目录
                    String repo = "https://gitee.com/" + seg[0] + "/" + seg[1] + "/raw/";
                    for (String branch : new String[]{"master", "main"}) {
                        for (String file : new String[]{"SKILL.md", "skills/SKILL.md"}) {
                            try {
                                String content = readUrl(repo + branch + "/" + file);
                                return create(ctx, seg[1], content, global);
                            } catch (Exception ignored) {
                            }
                        }
                    }
                    return null;
                }
                String content = readUrl(u);
                String name = "skill";
                int slash = u.lastIndexOf('/');
                if (slash >= 0) name = u.substring(slash + 1).replaceAll("\\.md$", "");
                return create(ctx, name, content, global);
            }
            return create(ctx, "skill", readUrl(u), global);
        } catch (Exception e) {
            return null;
        }
    }

    private static InputStream openUrl(String url) throws Exception {
        java.net.HttpURLConnection c = (java.net.HttpURLConnection)
                new java.net.URL(url).openConnection();
        c.setConnectTimeout(10000);
        c.setReadTimeout(20000);
        c.setRequestProperty("User-Agent", "bocode/1.6");
        return c.getInputStream();
    }

    /** Gitee 多技能仓库：通过 API 树找到所有 SKILL.md 并逐个安装。 */
    private static String importGiteeRepo(Context ctx, String owner, String repo,
                                          boolean global) {
        for (String branch : new String[]{"master", "main"}) {
            try {
                String api = "https://gitee.com/api/v5/repos/" + owner + "/" + repo
                        + "/git/trees/" + branch + "?recursive=1";
                String body = readUrl(api);
                org.json.JSONObject root = new org.json.JSONObject(body);
                org.json.JSONArray tree = root.optJSONArray("tree");
                if (tree == null) continue;
                int imported = 0;
                String firstName = null;
                for (int i = 0; i < tree.length(); i++) {
                    org.json.JSONObject node = tree.optJSONObject(i);
                    if (node == null) continue;
                    String p = node.optString("path", "");
                    if (!p.endsWith("SKILL.md")) continue;
                    String dir = p.contains("/")
                            ? p.substring(0, p.lastIndexOf('/')) : "";
                    String name = dir.isEmpty() ? repo
                            : dir.substring(dir.lastIndexOf('/') + 1);
                    try {
                        String content = readUrl("https://gitee.com/" + owner + "/"
                                + repo + "/raw/" + branch + "/" + p);
                        String out = create(ctx, name, content, global);
                        if (out != null) {
                            imported++;
                            if (firstName == null) firstName = out;
                        }
                    } catch (Exception ignored) {
                    }
                }
                if (imported > 0) return firstName;
            } catch (Exception ignored) {
            }
        }
        return null;
    }

    private static String readUrl(String url) throws Exception {
        InputStream in = openUrl(url);
        try {
            ByteArrayOutputStream bo = new ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) >= 0) bo.write(buf, 0, n);
            return new String(bo.toByteArray(), StandardCharsets.UTF_8);
        } finally {
            in.close();
        }
    }

    private static String readText(File f) throws Exception {
        byte[] buf = new byte[(int) Math.min(f.length(), 1024 * 1024)];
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
        return new String(buf, StandardCharsets.UTF_8);
    }

    public static void delete(Skill s) {
        File d = s.file.getParentFile();
        File[] files = d.listFiles();
        if (files != null) {
            for (File f : files) {
                //noinspection ResultOfMethodCallIgnored
                f.delete();
            }
        }
        //noinspection ResultOfMethodCallIgnored
        d.delete();
    }

    public static String promptSection(Context ctx) {
        List<Skill> all = list(ctx);
        StringBuilder sb = new StringBuilder();
        int n = 0;
        for (Skill s : all) {
            if (!s.enabled) continue;
            if (n == 0) {
                sb.append("\n可用技能（需要时用 cat 读取对应 SKILL.md 并按其步骤执行）：\n");
            }
            sb.append("- ").append(s.name).append(s.global ? "[全局]" : "[项目]")
                    .append(": ").append(s.desc.isEmpty() ? "（无描述）" : s.desc)
                    .append("  路径 ").append(s.file.getAbsolutePath()).append('\n');
            n++;
        }
        return sb.toString();
    }
}