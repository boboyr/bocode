package com.boterm.lib;

import android.content.Context;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;

/**
 * $USR 环境的 Java 侧轻量入口（HuxerUI 版终端）。
 * $USR 引导（toolchains 解压、zcli 链接农场）全部由 libboterm.so 的 usr.cpp
 * 完成（{@link BotermNative#ensureUsr}）；这里只暴露路径与 zcli 调用，
 * 供 agent 命令执行器（ShellExec）与设置页使用。
 */
public final class CliRuntime {

    private static final String TAG = "CliRuntime";
    public static final String VERSION = "11";

    private CliRuntime() {
    }

    public static File usrDir(Context ctx) {
        return new File(ctx.getFilesDir(), "usr");
    }

    public static File binDir(Context ctx) {
        return new File(usrDir(ctx), "bin");
    }

    public static File libDir(Context ctx) {
        return new File(usrDir(ctx), "lib");
    }

    /** zcli 二进制（libzcli.so 由 PackageManager 解压到 nativeLibraryDir）。 */
    public static File zcli(Context ctx) {
        return new File(ctx.getApplicationInfo().nativeLibraryDir, "libzcli.so");
    }

    /** 幂等：登记路径 + 确保 $USR 就绪（首次解压较慢，放后台线程调）。 */
    public static void ensure(Context ctx) {
        try {
            BotermNative.initPaths(ctx);
            String report = BotermNative.ensureUsr(ctx);
            if (report != null && !report.isEmpty()) {
                saveReport(ctx, report);
            }
            ensurePkgShim(ctx);
            ensureToolBins(ctx);
            ensureAdbLink(ctx);
        } catch (Throwable t) {
            Log.w(TAG, "ensure failed", t);
        }
    }

    /** 把 android-sdk 包里的 adb 链到 $USR/bin，让 adb-pair 和终端都能直接 find 到。 */
    private static void ensureAdbLink(Context ctx) {
        try {
            File bin = binDir(ctx);
            if (!bin.isDirectory() && !bin.mkdirs()) return;
            File adb = new File(new File(usrDir(ctx), "home/Android/Sdk/platform-tools"), "adb");
            if (!adb.isFile()) {
                adb = new File(new File(usrDir(ctx), "opt/android-sdk/platform-tools"), "adb");
            }
            if (!adb.isFile()) return;
            File link = new File(bin, "adb");
            if (link.getCanonicalFile().equals(adb.getCanonicalFile()) && link.exists()) {
                return;
            }
            if (link.exists()) {
                //noinspection ResultOfMethodCallIgnored
                link.delete();
            }
            android.system.Os.symlink(adb.getAbsolutePath(), link.getAbsolutePath());
        } catch (Throwable ignored) {
        }
    }

    /** 归档基础工具：把 APK 里打包的 tar/gzip/zip/unzip 覆盖到 $USR/bin（替换 zcli 链接）。 */
    private static final String[] EXTRA_TOOLS = {"tar", "gzip", "zip", "unzip"};

    private static void ensureToolBins(Context ctx) {
        try {
            File bin = binDir(ctx);
            if (!bin.isDirectory() && !bin.mkdirs()) return;
            String libDir = ctx.getApplicationInfo().nativeLibraryDir;
            for (String name : EXTRA_TOOLS) {
                File src = new File(libDir, "lib" + name + ".so");
                if (!src.isFile() || src.length() <= 0) continue;
                File dst = new File(bin, name);
                if (dst.isFile() && !isLink(dst) && dst.length() == src.length()) continue;
                if (dst.exists() || isLink(dst)) {
                    //noinspection ResultOfMethodCallIgnored
                    dst.delete();
                }
                copyFile(src, dst);
                //noinspection ResultOfMethodCallIgnored
                dst.setExecutable(true, false);
            }
            // gzip 的别名（只有真实 gzip 覆盖成功时才改，x86 上保留 zcli 链接）
            File gzip = new File(bin, "gzip");
            if (gzip.isFile() && !isLink(gzip)) {
                writeAlias(bin, "gunzip", "gzip", "-d");
                writeAlias(bin, "zcat", "gzip", "-dc");
            }
            // bzip2 别名（bzip2 是移植命令；用相对路径脚本，避免任何 Termux 前缀）
            if (new File(bin, "bzip2").exists()) {
                writeAlias(bin, "bunzip2", "bzip2", "-d");
                writeAlias(bin, "bzcat", "bzip2", "-dc");
            }
        } catch (Throwable ignored) {
        }
    }

    private static boolean isLink(File f) {
        try {
            return !f.getCanonicalFile().equals(f.getAbsoluteFile());
        } catch (Exception e) {
            return false;
        }
    }

    private static void copyFile(File src, File dst) throws Exception {
        FileInputStream in = new FileInputStream(src);
        FileOutputStream out = new FileOutputStream(dst);
        try {
            byte[] buf = new byte[65536];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
        } finally {
            out.close();
            in.close();
        }
    }

    /** 写一个相对路径别名脚本：exec "${0%/*}/<target>" <args> "$@"（无硬编码前缀）。 */
    private static void writeAlias(File bin, String name, String target, String args) {
        try {
            File f = new File(bin, name);
            if (f.exists() || isLink(f)) {
                //noinspection ResultOfMethodCallIgnored
                f.delete();
            }
            String script = "#!/system/bin/sh\nexec \"${0%/*}/" + target + "\" "
                    + args + " \"$@\"\n";
            FileOutputStream out = new FileOutputStream(f);
            try {
                out.write(script.getBytes(StandardCharsets.UTF_8));
            } finally {
                out.close();
            }
            //noinspection ResultOfMethodCallIgnored
            f.setExecutable(true, false);
        } catch (Exception ignored) {
        }
    }

    /** 补一个 Termux 风格的 pkg 壳，映射到内置 apt/apt-cache。 */
    private static void ensurePkgShim(Context ctx) {
        try {
            File bin = binDir(ctx);
            if (!bin.isDirectory() && !bin.mkdirs()) return;
            File pkg = new File(bin, "pkg");
            String usr = usrDir(ctx).getAbsolutePath();
            String script = "#!/system/bin/sh\n"
                    + "USR=" + usr + "\n"
                    + "case \"$1\" in\n"
                    + "  install|add) shift; exec \"$USR/bin/apt-get\" install -y \"$@\";;\n"
                    + "  update) exec \"$USR/bin/apt-get\" update;;\n"
                    + "  upgrade) exec \"$USR/bin/apt-get\" upgrade -y;;\n"
                    + "  search) shift; exec \"$USR/bin/apt-cache\" search \"$@\";;\n"
                    + "  list-installed|list-all) exec \"$USR/bin/apt\" list --installed;;\n"
                    + "  *) exec \"$USR/bin/apt-get\" \"$@\";;\n"
                    + "esac\n";
            // zcli 农场会给 pkg 建软链；exists() 会跟随软链，不能拿它当“已就绪”判断。
            if (pkg.isFile() && !isLink(pkg)) {
                String existing = null;
                try (FileInputStream in = new FileInputStream(pkg)) {
                    byte[] buf = new byte[(int) pkg.length()];
                    int n = in.read(buf);
                    existing = n > 0 ? new String(buf, 0, n, StandardCharsets.UTF_8) : "";
                } catch (Exception ignored) {
                }
                if (script.equals(existing)) return;
            }
            if (pkg.exists() || isLink(pkg)) {
                //noinspection ResultOfMethodCallIgnored
                pkg.delete();
            }
            FileOutputStream out = new FileOutputStream(pkg);
            try {
                out.write(script.getBytes(StandardCharsets.UTF_8));
            } finally {
                out.close();
            }
            //noinspection ResultOfMethodCallIgnored
            pkg.setExecutable(true, false);
        } catch (Exception ignored) {
        }
    }

    /** 跑一次 zcli 子命令（自动 ensure），返回合并输出。 */
    public static String run(Context ctx, String... args) {
        ensure(ctx);
        try {
            String out = BotermNative.nativeUsrRunZcli(args);
            return out == null ? "" : out;
        } catch (Throwable t) {
            Log.w(TAG, "run failed", t);
            return "(zcli 执行失败: " + t.getMessage() + ")";
        }
    }

    /** 关于页报告：缓存的 $USR 引导报告 + 内核版本。 */
    public static String readReport(Context ctx) {
        String cached = readCachedReport(ctx);
        return "boterm 终端核心（HuxerUI）· $USR v" + VERSION
                + (cached.isEmpty() ? "\n$USR 尚未初始化（打开终端后自动解压工具链）" : cached);
    }

    private static File reportFile(Context ctx) {
        return new File(ctx.getFilesDir(), "usr-report.txt");
    }

    private static void saveReport(Context ctx, String report) {
        try {
            FileOutputStream out = new FileOutputStream(reportFile(ctx));
            try {
                out.write(report.getBytes(StandardCharsets.UTF_8));
            } finally {
                out.close();
            }
        } catch (Exception ignored) {
        }
    }

    private static String readCachedReport(Context ctx) {
        File f = reportFile(ctx);
        if (!f.isFile()) return "";
        try {
            FileInputStream in = new FileInputStream(f);
            byte[] b = new byte[(int) Math.min(f.length(), 4096)];
            int n = in.read(b);
            in.close();
            String s = n <= 0 ? "" : new String(b, 0, n, StandardCharsets.UTF_8).trim();
            return s.isEmpty() ? "" : "\n" + s;
        } catch (Exception e) {
            return "";
        }
    }
}
