package com.bocode.app;

import android.content.Context;

import com.jcraft.jsch.ChannelExec;
import com.jcraft.jsch.ChannelSftp;
import com.jcraft.jsch.JSch;
import com.jcraft.jsch.Session;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Properties;

/** SSH 连接管理（files/ssh.json）与远程命令执行。 */
public final class Ssh {

    public static final class Conn {
        public String name = "";
        public String host = "";
        public int port = 22;
        public String privateKey = "";
        public String passphrase = "";
        public String user = "root";
        public String password = "";
        /** 多线程传输（SFTP 分块并行）。 */
        public boolean multiThread = true;
        /** 传输时同步文件权限（便于文件树展示）。 */
        public boolean syncPerm = true;
    }

    private Ssh() {
    }

    private static File file(Context ctx) {
        File dir = new File(ctx.getFilesDir(), "ssh");
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        return new File(dir, "conns.json");
    }

    public static List<Conn> list(Context ctx) {
        List<Conn> out = new ArrayList<>();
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
                    .optJSONArray("conns");
            if (arr != null) {
                for (int i = 0; i < arr.length(); i++) {
                    JSONObject o = arr.getJSONObject(i);
                    Conn c = new Conn();
                    c.name = o.optString("name", "");
                    c.host = o.optString("host", "");
                    c.port = o.optInt("port", 22);
                    c.user = o.optString("user", "root");
                    c.password = o.optString("password", "");
                    c.privateKey = o.optString("privateKey", "");
                    c.passphrase = o.optString("passphrase", "");
                    c.multiThread = o.optBoolean("multiThread", true);
                    c.syncPerm = o.optBoolean("syncPerm", true);
                    if (!c.host.isEmpty()) out.add(c);
                }
            }
        } catch (Exception ignored) {
        }
        return out;
    }

    public static void save(Context ctx, List<Conn> conns) {
        try {
            JSONArray arr = new JSONArray();
            for (Conn c : conns) {
                arr.put(new JSONObject()
                        .put("name", c.name)
                        .put("host", c.host)
                        .put("port", c.port)
                        .put("user", c.user)
                        .put("password", c.password)
                        .put("privateKey", c.privateKey)
                        .put("passphrase", c.passphrase)
                        .put("multiThread", c.multiThread)
                        .put("syncPerm", c.syncPerm));
            }
            File f = file(ctx);
            File tmp = new File(f.getParentFile(), "conns.json.tmp");
            FileOutputStream out = new FileOutputStream(tmp);
            try {
                out.write(new JSONObject().put("conns", arr)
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

    public static Conn find(List<Conn> conns, String name) {
        if (conns.isEmpty()) return null;
        if (name == null || name.trim().isEmpty()) return conns.get(0);
        for (Conn c : conns) {
            if (c.name.equalsIgnoreCase(name.trim())) return c;
        }
        return null;
    }

    public static String promptSection(Context ctx) {
        List<Conn> l = list(ctx);
        if (l.isEmpty()) return "";
        StringBuilder sb = new StringBuilder("\n可用 SSH 连接（用 ssh_run 工具，connection 参数填连接名）：\n");
        for (Conn c : l) {
            sb.append("- ").append(c.name).append(" (").append(c.user).append('@')
                    .append(c.host).append(':').append(c.port).append(")\n");
        }
        sb.append("选择环境原则：本机 Android 相关任务用内置终端；需要远端系统/项目时用对应 SSH。")
                .append("远端缺少命令时，按远端系统用 apt/yum/dnf/apk/pkg install 安装，")
                .append("或使用官方安装脚本、curl/wget、pip/npm/cargo/go install；不要因缺工具停下。\n");
        return sb.toString();
    }

    /** SFTP 列出远程目录；失败返回 null。目录项以 / 结尾。调用方放后台线程。 */
    public static List<String> listDir(Conn c, String path) {
        Session session = null;
        ChannelSftp ch = null;
        try {
            JSch jsch = new JSch();
            if (c.privateKey != null && !c.privateKey.trim().isEmpty()) {
                byte[] key = c.privateKey.trim().getBytes(StandardCharsets.UTF_8);
                byte[] phrase = c.passphrase == null || c.passphrase.isEmpty()
                        ? null : c.passphrase.getBytes(StandardCharsets.UTF_8);
                jsch.addIdentity("bocode-key", key, null, phrase);
            }
            session = jsch.getSession(c.user, c.host, c.port);
            if (c.password != null && !c.password.isEmpty()) {
                session.setPassword(c.password);
            }
            Properties cfg = new Properties();
            cfg.put("StrictHostKeyChecking", "no");
            session.setConfig(cfg);
            session.connect(10000);
            ch = (ChannelSftp) session.openChannel("sftp");
            ch.connect();
            java.util.Vector<ChannelSftp.LsEntry> list =
                    ch.ls(path == null || path.isEmpty() ? "." : path);
            List<String> out = new ArrayList<>();
            for (ChannelSftp.LsEntry e : list) {
                String n = e.getFilename();
                if (".".equals(n) || "..".equals(n)) continue;
                out.add(n + (e.getAttrs().isDir() ? "/" : ""));
                if (out.size() >= 300) break;
            }
            java.util.Collections.sort(out, (a, b) -> {
                boolean da = a.endsWith("/"), db = b.endsWith("/");
                if (da != db) return da ? -1 : 1;
                return a.compareToIgnoreCase(b);
            });
            return out;
        } catch (Exception e) {
            return null;
        } finally {
            if (ch != null) ch.disconnect();
            if (session != null) session.disconnect();
        }
    }

    /** 远程目录列表（含规范化后的绝对路径）。 */
    public static final class RemoteList {
        public String canonical = "";
        public List<String> names = new ArrayList<>();
    }

    /** SFTP 列出远程目录，返回规范化绝对路径 + 名称（目录以 / 结尾）。 */
    public static RemoteList list(Conn c, String path) {
        Session session = null;
        ChannelSftp ch = null;
        try {
            JSch jsch = new JSch();
            if (c.privateKey != null && !c.privateKey.trim().isEmpty()) {
                byte[] key = c.privateKey.trim().getBytes(StandardCharsets.UTF_8);
                byte[] phrase = c.passphrase == null || c.passphrase.isEmpty()
                        ? null : c.passphrase.getBytes(StandardCharsets.UTF_8);
                jsch.addIdentity("bocode-key", key, null, phrase);
            }
            session = jsch.getSession(c.user, c.host, c.port);
            if (c.password != null && !c.password.isEmpty()) {
                session.setPassword(c.password);
            }
            Properties cfg = new Properties();
            cfg.put("StrictHostKeyChecking", "no");
            session.setConfig(cfg);
            session.connect(10000);
            ch = (ChannelSftp) session.openChannel("sftp");
            ch.connect();
            String real = ch.realpath(path == null || path.isEmpty() ? "." : path);
            RemoteList out = new RemoteList();
            out.canonical = real;
            java.util.Vector<ChannelSftp.LsEntry> list = ch.ls(real);
            for (ChannelSftp.LsEntry e : list) {
                String n = e.getFilename();
                if (".".equals(n) || "..".equals(n)) continue;
                out.names.add(n + (e.getAttrs().isDir() ? "/" : ""));
                if (out.names.size() >= 300) break;
            }
            java.util.Collections.sort(out.names, (a, b) -> {
                boolean da = a.endsWith("/"), db = b.endsWith("/");
                if (da != db) return da ? -1 : 1;
                return a.compareToIgnoreCase(b);
            });
            return out;
        } catch (Exception e) {
            return null;
        } finally {
            if (ch != null) ch.disconnect();
            if (session != null) session.disconnect();
        }
    }

    /** 阻塞执行远程命令，合并 stderr。调用方负责放后台线程。 */
    public static String exec(Conn c, String command, int timeoutSec) {
        Session session = null;
        try {
            JSch jsch = new JSch();
            if (c.privateKey != null && !c.privateKey.trim().isEmpty()) {
                byte[] key = c.privateKey.trim().getBytes(StandardCharsets.UTF_8);
                byte[] phrase = c.passphrase == null || c.passphrase.isEmpty()
                        ? null : c.passphrase.getBytes(StandardCharsets.UTF_8);
                jsch.addIdentity("bocode-key", key, null, phrase);
            }
            session = jsch.getSession(c.user, c.host, c.port);
            if (c.password != null && !c.password.isEmpty()) {
                session.setPassword(c.password);
            }
            Properties cfg = new Properties();
            cfg.put("StrictHostKeyChecking", "no");
            session.setConfig(cfg);
            session.connect(10000);

            ChannelExec ch = (ChannelExec) session.openChannel("exec");
            ch.setCommand(command + " 2>&1");
            InputStream in = ch.getInputStream();
            ch.connect();

            ByteArrayOutputStream buf = new ByteArrayOutputStream();
            byte[] b = new byte[8192];
            long deadline = System.currentTimeMillis() + timeoutSec * 1000L;
            while (true) {
                while (in.available() > 0) {
                    int n = in.read(b);
                    if (n < 0) break;
                    if (buf.size() < 64 * 1024) buf.write(b, 0, Math.min(n, 64 * 1024 - buf.size()));
                }
                if (ch.isClosed()) break;
                if (System.currentTimeMillis() > deadline) {
                    ch.disconnect();
                    buf.write("\n[超时，已断开]".getBytes(StandardCharsets.UTF_8));
                    break;
                }
                Thread.sleep(50);
            }
            int exit = ch.getExitStatus();
            ch.disconnect();
            String out = new String(buf.toByteArray(), StandardCharsets.UTF_8);
            if (exit > 0) out += (out.isEmpty() ? "" : "\n") + "[退出码 " + exit + "]";
            return out.isEmpty() ? "(无输出)" : out;
        } catch (Exception e) {
            return "(SSH 失败: " + e.getMessage() + ")";
        } finally {
            if (session != null) session.disconnect();
        }
    }
}