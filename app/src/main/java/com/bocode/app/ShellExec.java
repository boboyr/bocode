package com.bocode.app;

import android.content.Context;
import android.util.Log;

import com.boterm.lib.CliRuntime;

import java.io.BufferedReader;
import java.io.File;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.TimeUnit;

/**
 * Agent 的命令执行器：与内置终端同一套环境（$USR 链接农场 + 移植命令），
 * 工作目录固定在终端的 $HOME，agent 看到的文件系统就是文件树里那棵。
 * （不是 agent 内核——内核是 Go 版的 {@link GoAgent}。）
 */
public final class ShellExec {

    private static final String TAG = "ShellExec";
    /** 返回给模型/界面的输出上限，防止 yes 之类的命令撑爆内存。 */
    private static final int MAX_OUTPUT = 64 * 1024;

    private ShellExec() {
    }

    public static File homeDir(Context ctx) {
        File home = new File(ctx.getFilesDir(), "home");
        //noinspection ResultOfMethodCallIgnored
        home.mkdirs();
        return home;
    }

    /** 阻塞执行，合并 stdout+stderr。调用方负责放后台线程；token 可中途取消。 */
    public static String exec(Context ctx, String command, int timeoutSec,
                              GoAgent.CancelToken token) {
        // 幂等且首次后极便宜；保证 agent 在没开过终端时也能用命令
        CliRuntime.ensure(ctx);

        File usr = CliRuntime.usrDir(ctx);
        File bin = CliRuntime.binDir(ctx);
        File home = homeDir(ctx);
        File work = Workspace.root(ctx);
        File tmp = new File(ctx.getFilesDir(), "tmp");
        //noinspection ResultOfMethodCallIgnored
        tmp.mkdirs();
        ProcessBuilder pb = new ProcessBuilder("/system/bin/sh", "-c", command)
                .directory(work)
                .redirectErrorStream(true);
        pb.environment().put("USR", usr.getAbsolutePath());
        pb.environment().put("PATH", bin.getAbsolutePath()
                + ":" + new File(usr, "sbin").getAbsolutePath()
                + ":" + new File(usr, "local/bin").getAbsolutePath()
                + ":" + ctx.getApplicationInfo().nativeLibraryDir
                + ":/system/bin:/system/xbin:/vendor/bin:/sbin");
        pb.environment().put("LD_LIBRARY_PATH", CliRuntime.libDir(ctx).getAbsolutePath());
        pb.environment().put("HOME", home.getAbsolutePath());
        pb.environment().put("TMPDIR", tmp.getAbsolutePath());
        pb.environment().put("TERM", "xterm-256color");
        pb.environment().put("LANG", "C.UTF-8");
        pb.environment().put("SHELL", new File(bin, "sh").getAbsolutePath());
        pb.environment().put("ZCLI", CliRuntime.zcli(ctx).getAbsolutePath());

        Process pr = null;
        try {
            pr = pb.start();
            final Process proc = pr;
            if (token != null) token.setProcess(proc);
            Thread watchdog = new Thread(() -> {
                try {
                    TimeUnit.SECONDS.sleep(timeoutSec);
                    proc.destroy();
                } catch (InterruptedException ignored) {
                }
            }, "agent-watchdog");
            watchdog.setDaemon(true);
            watchdog.start();

            StringBuilder sb = new StringBuilder();
            BufferedReader r = new BufferedReader(
                    new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8));
            char[] buf = new char[8192];
            int n;
            while ((n = r.read(buf)) >= 0) {
                if (sb.length() < MAX_OUTPUT) {
                    sb.append(buf, 0, Math.min(n, MAX_OUTPUT - sb.length()));
                }
                // 超限后继续排空管道，否则子进程会堵在写上
                if (token != null && token.isCancelled()) {
                    proc.destroy();
                    break;
                }
            }
            int exit = proc.waitFor();
            watchdog.interrupt();
            if (token != null) token.setProcess(null);

            String out = sb.toString();
            if (token != null && token.isCancelled()) {
                out += (out.isEmpty() ? "" : "\n") + "[已停止]";
                return out;
            }
            if (out.length() >= MAX_OUTPUT) out += "\n[输出过长，已截断]";
            if (exit != 0) out += (out.isEmpty() ? "" : "\n") + "[退出码 " + exit + "]";
            return out.isEmpty() ? "(无输出)" : out;
        } catch (Throwable t) {
            Log.w(TAG, "exec failed: " + command, t);
            if (pr != null) pr.destroy();
            return "(执行失败: " + t + ")";
        }
    }
}
