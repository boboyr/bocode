package com.bocode.app;

import android.content.Context;
import android.graphics.Typeface;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.File;
import java.util.Arrays;

/**
 * 抽屉里的文件树：目录点击展开/收起（孩子懒构建），文件点击交给宿主预览，
 * 支持本地工作区 + SSH 远程工作区（SFTP 懒加载）。
 */
public final class FileTree {

    public interface Callback {
        void onFile(File f);

        void onDirTerminal(File d);

        /** 长按文件：重命名 / 删除 / 其他应用打开等。 */
        default void onFileLong(File f) {
        }

        /** 长按文件夹：重命名 / 新建 / 删除 / 添加到工作区等。 */
        default void onDirLong(File d) {
        }
    }

    /** SSH 远程节点回调。 */
    public interface RemoteCallback {
        void onRemoteFile(Ssh.Conn conn, String path);

        void onRemoteTerminal(Ssh.Conn conn);

        /** 长按 SSH 连接：设置/编辑/删除等。 */
        default void onRemoteLong(Ssh.Conn conn) {
        }

        /** 长按远程文件夹：添加到工作区 / 在终端打开。 */
        default void onRemoteDirLong(Ssh.Conn conn, String path) {
        }
    }

    private static final int MAX_ENTRIES = 300;
    private static final int CHEV_W = 24;
    private static final int CHEV_W_DP = 22;

    private FileTree() {
    }

    public static void populate(Context ctx, LinearLayout container, File root, Callback cb) {
        populate(ctx, container, root, cb, null, null, null, null, null);
    }

    public static void populate(Context ctx, LinearLayout container, File root, Callback cb,
                                java.util.List<Ssh.Conn> ssh, RemoteCallback rcb) {
        populate(ctx, container, root, cb, ssh, rcb, null, null, null);
    }

    /** 带顶部「⋯ 上一级」行、可选 SSH 节点自动展开。 */
    public static void populate(Context ctx, LinearLayout container, File root, Callback cb,
                                java.util.List<Ssh.Conn> ssh, RemoteCallback rcb,
                                String headerLabel, Runnable onUp, String expandSshName) {
        container.removeAllViews();
        if (headerLabel != null) {
            LinearLayout head = rowBase(ctx, 0);
            ImageView hi = icon(ctx, R.drawable.ic_folder_filled);
            head.addView(hi, new LinearLayout.LayoutParams(dp(ctx, 20), dp(ctx, 20)));
            TextView up = new TextView(ctx);
            up.setText("⋯  " + headerLabel);
            up.setTextSize(13);
            up.setTextColor(0xFF8AB4F8);
            up.setTypeface(Typeface.DEFAULT_BOLD);
            up.setSingleLine(true);
            up.setEllipsize(android.text.TextUtils.TruncateAt.MIDDLE);
            LinearLayout.LayoutParams ulp = new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            ulp.leftMargin = dp(ctx, 8);
            head.addView(up, ulp);
            if (onUp != null) head.setOnClickListener(v -> onUp.run());
            container.addView(head);
        }
        if (!root.isDirectory()) {
            container.addView(note(ctx, "（根目录不存在）", 0));
        } else {
            addChildren(ctx, container, root, 0, cb);
        }
        if (ssh != null && !ssh.isEmpty() && rcb != null) {
            TextView head = note(ctx, "SSH 工作区", 0);
            head.setTextColor(0xFF8AB4F8);
            head.setTypeface(Typeface.DEFAULT_BOLD);
            container.addView(head);
            for (Ssh.Conn c : ssh) {
                LinearLayout r = addSshConn(ctx, container, c, rcb, 1);
                if (expandSshName != null && expandSshName.equals(c.name)) {
                    r.post(r::performClick);
                }
            }
        }
    }

    // ------------------------------------------------------------ 本地

    private static void addChildren(Context ctx, LinearLayout parent, File dir,
                                    int depth, Callback cb) {
        File[] files = dir.listFiles();
        if (files == null) {
            parent.addView(note(ctx, "（无法读取）", depth + 1));
            return;
        }
        if (files.length == 0) {
            parent.addView(note(ctx, "（空）", depth + 1));
            return;
        }
        Arrays.sort(files, (a, b) -> {
            if (a.isDirectory() != b.isDirectory()) return a.isDirectory() ? -1 : 1;
            return a.getName().compareToIgnoreCase(b.getName());
        });
        int n = Math.min(files.length, MAX_ENTRIES);
        for (int i = 0; i < n; i++) {
            File f = files[i];
            if (f.isDirectory()) {
                addDirRow(ctx, parent, f, depth, cb);
            } else {
                addFileRow(ctx, parent, f, depth, cb);
            }
        }
        if (files.length > n) {
            parent.addView(note(ctx, "… 还有 " + (files.length - n) + " 项", depth + 1));
        }
    }

    private static void addDirRow(Context ctx, LinearLayout parent, final File dir,
                                  int depth, Callback cb) {
        LinearLayout row = rowBase(ctx, depth);
        final TextView chev = chevron(ctx, false);
        row.addView(chev, new LinearLayout.LayoutParams(dp(ctx, CHEV_W_DP), dp(ctx, CHEV_W_DP)));
        ImageView icon = icon(ctx, R.drawable.ic_folder_filled);
        row.addView(icon, new LinearLayout.LayoutParams(dp(ctx, 20), dp(ctx, 20)));
        TextView name = nameView(ctx, dir.getName(), 0xFFBFD3FF, true);
        row.addView(name, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        final LinearLayout children = new LinearLayout(ctx);
        children.setOrientation(LinearLayout.VERTICAL);
        children.setVisibility(View.GONE);
        final boolean[] loaded = {false};

        row.setOnClickListener(v -> {
            boolean opening = children.getVisibility() != View.VISIBLE;
            if (opening && !loaded[0]) {
                loaded[0] = true;
                addChildren(ctx, children, dir, depth + 1, cb);
            }
            children.setVisibility(opening ? View.VISIBLE : View.GONE);
            chev.setText(opening ? "⌄" : "›");
        });
        row.setOnLongClickListener(v -> {
            cb.onDirLong(dir);
            return true;
        });
        parent.addView(row);
        parent.addView(children, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
    }

    private static void addFileRow(Context ctx, LinearLayout parent, final File f,
                                   int depth, Callback cb) {
        LinearLayout row = rowBase(ctx, depth);
        row.addView(new View(ctx), new LinearLayout.LayoutParams(dp(ctx, CHEV_W_DP), 1));
        ImageView icon = icon(ctx, R.drawable.ic_file_filled);
        row.addView(icon, new LinearLayout.LayoutParams(dp(ctx, 20), dp(ctx, 20)));
        TextView name = nameView(ctx, f.getName(), 0xFFD6D6DE, false);
        row.addView(name, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        row.setOnClickListener(v -> cb.onFile(f));
        row.setOnLongClickListener(v -> {
            cb.onFileLong(f);
            return true;
        });
        parent.addView(row);
    }

    // ------------------------------------------------------------ SSH 远程

    private static LinearLayout addSshConn(Context ctx, LinearLayout parent, final Ssh.Conn conn,
                                           RemoteCallback rcb, int depth) {
        LinearLayout row = rowBase(ctx, depth);
        final TextView chev = chevron(ctx, false);
        row.addView(chev, new LinearLayout.LayoutParams(dp(ctx, CHEV_W_DP), dp(ctx, CHEV_W_DP)));
        ImageView icon = icon(ctx, R.drawable.ic_terminal);
        try {
            icon.setColorFilter(0xFF7FD6A4);
        } catch (Throwable ignored) {
        }
        row.addView(icon, new LinearLayout.LayoutParams(dp(ctx, 20), dp(ctx, 20)));
        TextView name = nameView(ctx, conn.name, 0xFFBFD3FF, true);
        row.addView(name, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        final LinearLayout children = new LinearLayout(ctx);
        children.setOrientation(LinearLayout.VERTICAL);
        children.setVisibility(View.GONE);
        final boolean[] loaded = {false};
        row.setOnClickListener(v -> {
            boolean opening = children.getVisibility() != View.VISIBLE;
            if (opening && !loaded[0]) {
                loaded[0] = true;
                loadRemoteList(ctx, children, conn, ".", depth + 1, rcb);
            }
            children.setVisibility(opening ? View.VISIBLE : View.GONE);
            chev.setText(opening ? "⌄" : "›");
        });
        row.setOnLongClickListener(v -> {
            rcb.onRemoteLong(conn);
            return true;
        });
        parent.addView(row);
        parent.addView(children, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return row;
    }

    private static void addRemoteEntry(Context ctx, LinearLayout parent, final Ssh.Conn conn,
                                       final String path, boolean isDir, int depth,
                                       RemoteCallback rcb) {
        final String name = lastSegment(path);
        if (!isDir) {
            LinearLayout row = rowBase(ctx, depth);
            row.addView(new View(ctx), new LinearLayout.LayoutParams(dp(ctx, CHEV_W_DP), 1));
            ImageView icon = icon(ctx, R.drawable.ic_file_filled);
            row.addView(icon, new LinearLayout.LayoutParams(dp(ctx, 20), dp(ctx, 20)));
            TextView tv = nameView(ctx, name, 0xFFD6D6DE, false);
            row.addView(tv, new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            row.setOnClickListener(v -> rcb.onRemoteFile(conn, path));
            parent.addView(row);
            return;
        }
        LinearLayout row = rowBase(ctx, depth);
        final TextView chev = chevron(ctx, false);
        row.addView(chev, new LinearLayout.LayoutParams(dp(ctx, CHEV_W_DP), dp(ctx, CHEV_W_DP)));
        ImageView icon = icon(ctx, R.drawable.ic_folder_filled);
        row.addView(icon, new LinearLayout.LayoutParams(dp(ctx, 20), dp(ctx, 20)));
        TextView tv = nameView(ctx, name, 0xFFBFD3FF, true);
        row.addView(tv, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        final LinearLayout children = new LinearLayout(ctx);
        children.setOrientation(LinearLayout.VERTICAL);
        children.setVisibility(View.GONE);
        final boolean[] loaded = {false};
        row.setOnClickListener(v -> {
            boolean opening = children.getVisibility() != View.VISIBLE;
            if (opening && !loaded[0]) {
                loaded[0] = true;
                loadRemoteList(ctx, children, conn, path, depth + 1, rcb);
            }
            children.setVisibility(opening ? View.VISIBLE : View.GONE);
            chev.setText(opening ? "⌄" : "›");
        });
        row.setOnLongClickListener(v -> {
            rcb.onRemoteDirLong(conn, path);
            return true;
        });
        parent.addView(row);
        parent.addView(children, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
    }

    /** 加载远程目录到一个容器：首行「..」返回真正的上级目录（可连续返回）。 */
    private static void loadRemoteList(Context ctx, final LinearLayout children,
                                       final Ssh.Conn conn, final String path,
                                       final int depth, final RemoteCallback rcb) {
        children.removeAllViews();
        children.addView(note(ctx, "读取中…", depth));
        new Thread(() -> {
            final Ssh.RemoteList rl = Ssh.list(conn, path);
            children.post(() -> {
                children.removeAllViews();
                if (rl == null) {
                    children.addView(note(ctx, "（无法读取）", depth));
                    return;
                }
                final String parent = parentRemote(rl.canonical);
                if (parent != null) {
                    LinearLayout up = rowBase(ctx, depth);
                    up.addView(new View(ctx),
                            new LinearLayout.LayoutParams(dp(ctx, CHEV_W_DP), 1));
                    ImageView uicon = icon(ctx, R.drawable.ic_folder_filled);
                    up.addView(uicon, new LinearLayout.LayoutParams(dp(ctx, 20), dp(ctx, 20)));
                    TextView ut = nameView(ctx, "..", 0xFF9AA4B2, true);
                    up.addView(ut, new LinearLayout.LayoutParams(0,
                            ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
                    up.setOnClickListener(v -> loadRemoteList(ctx, children, conn,
                            parent, depth, rcb));
                    children.addView(up);
                }
                if (rl.names.isEmpty()) {
                    children.addView(note(ctx, "（空）", depth));
                    return;
                }
                for (String n : rl.names) {
                    boolean dir = n.endsWith("/");
                    String name = dir ? n.substring(0, n.length() - 1) : n;
                    addRemoteEntry(ctx, children, conn,
                            joinRemote(rl.canonical, name), dir, depth, rcb);
                }
            });
        }, "ssh-ls").start();
    }

    private static String lastSegment(String path) {
        String p = path == null ? "" : path.replace('\\', '/');
        if (p.endsWith("/")) p = p.substring(0, p.length() - 1);
        int i = p.lastIndexOf('/');
        return i >= 0 ? p.substring(i + 1) : p;
    }

    private static String joinRemote(String base, String name) {
        if (base == null || base.isEmpty()) return name;
        return base.endsWith("/") ? base + name : base + "/" + name;
    }

    /** 远程绝对路径的上一级；到根返回 null。 */
    private static String parentRemote(String canonical) {
        if (canonical == null) return null;
        String p = canonical.replace('\\', '/');
        if (p.equals("/")) return null;
        if (p.matches("^[A-Za-z]:/$")) return "/";
        while (p.length() > 1 && p.endsWith("/")) {
            p = p.substring(0, p.length() - 1);
        }
        if (p.matches("^[A-Za-z]:$")) return "/";
        int i = p.lastIndexOf('/');
        if (i < 0) return "/";
        if (i == 0) return "/";
        if (i == 2 && p.charAt(1) == ':') return p.substring(0, 3);
        return p.substring(0, i);
    }

    // ------------------------------------------------------------ 行样式

    private static LinearLayout rowBase(Context ctx, int depth) {
        LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(ctx, 4) + depth * dp(ctx, 16), dp(ctx, 7), dp(ctx, 6), dp(ctx, 7));
        return row;
    }

    private static TextView chevron(Context ctx, boolean open) {
        TextView chev = new TextView(ctx);
        chev.setText(open ? "⌄" : "›");
        chev.setTextSize(16);
        chev.setTypeface(Typeface.DEFAULT_BOLD);
        chev.setTextColor(0xFFC9C9D4);
        chev.setGravity(Gravity.CENTER);
        return chev;
    }

    private static ImageView icon(Context ctx, int res) {
        ImageView iv = new ImageView(ctx);
        iv.setImageResource(res);
        return iv;
    }

    private static TextView nameView(Context ctx, String text, int color, boolean bold) {
        TextView tv = new TextView(ctx);
        tv.setText(text);
        tv.setTextSize(13);
        tv.setTextColor(color);
        if (bold) tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setSingleLine(true);
        tv.setEllipsize(android.text.TextUtils.TruncateAt.MIDDLE);
        tv.setPadding(dp(ctx, 8), 0, 0, 0);
        return tv;
    }

    private static TextView note(Context ctx, String text, int depth) {
        TextView row = new TextView(ctx);
        row.setText(text);
        row.setTextSize(12);
        row.setTextColor(0xFF7A7A86);
        row.setSingleLine(true);
        row.setPadding(dp(ctx, 4) + depth * dp(ctx, 16), dp(ctx, 6), dp(ctx, 6), dp(ctx, 6));
        return row;
    }

    private static int dp(Context ctx, int v) {
        return Math.round(ctx.getResources().getDisplayMetrics().density * v);
    }
}
