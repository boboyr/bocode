package com.bocode.app;

import android.content.Context;

import java.io.File;

/** 工作区目录：默认 /sdcard/bocode，不可读时回退应用 Home。 */
public final class Workspace {

    private Workspace() {
    }

    public static File root(Context ctx) {
        File f = new File(AppPrefs.workspace(ctx));
        if (!f.exists()) {
            //noinspection ResultOfMethodCallIgnored
            f.mkdirs();
        }
        if (f.isDirectory() && f.canRead()) return f;
        // /sdcard/bocode 建不出来时退回 /sdcard（仍可读写）
        if (f.getParentFile() != null && f.getParentFile().isDirectory()
                && f.getParentFile().canRead()) {
            return f.getParentFile();
        }
        return ShellExec.homeDir(ctx);
    }

    public static String path(Context ctx) {
        return root(ctx).getAbsolutePath();
    }

    public static void set(Context ctx, String path) {
        AppPrefs.setWorkspace(ctx, path == null ? "" : path.trim());
    }

    /** @引用：相对工作区，绝对路径直接用。 */
    public static File resolve(Context ctx, String token) {
        File f = new File(token);
        if (f.isAbsolute()) return f;
        return new File(root(ctx), token);
    }
}