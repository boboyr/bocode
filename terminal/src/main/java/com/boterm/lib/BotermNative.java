package com.boterm.lib;

import android.content.Context;
import android.content.res.AssetManager;

/**
 * $USR 引导的 JNI 声明（实现全在 app/src/main/cpp/usr.cpp，编进 libboterm.so）。
 *
 * <p>终端本身（PTY、VT 网格、绘制、按键、输入法）已经全在 C++ 里，由
 * {@code PtyHost} 用 dlsym 直接调 Zig 核心，不再需要这里的 PTY 声明 ——
 * 这个类现在只剩「启动时准备 $USR」这一件事：
 * <ol>
 *   <li>{@link #initPaths}：Application.onCreate 里同步登记路径；</li>
 *   <li>{@link #ensureUsr}：后台线程解 toolchains.tar.xz、建 zcli 链接农场；</li>
 *   <li>{@link #nativeUsrRunZcli}：侧栏换源时跑一次 {@code zcli apt -repo}。</li>
 * </ol>
 */
public final class BotermNative {

    static {
        System.loadLibrary("boterm");
    }

    private BotermNative() {
    }

    /** 只登记路径（不解压）：终端控件靠它拿到 $USR/$HOME 的绝对路径。 */
    public static native void nativeUsrSetPaths(String filesDir, String nativeLibraryDir);

    /** 初始化 $USR（幂等）：解 toolchains、建链接农场，返回报告字符串。 */
    private static native String nativeUsrEnsure(String filesDir, String nativeLibraryDir,
                                                 AssetManager assets);

    /** 跑一次 zcli 并返回合并后的输出。 */
    public static native String nativeUsrRunZcli(String[] args);

    /** 从 Context 取路径与 AssetManager 再走 nativeUsrEnsure。 */
    public static String ensureUsr(Context context) {
        return nativeUsrEnsure(context.getFilesDir().getAbsolutePath(),
                context.getApplicationInfo().nativeLibraryDir, context.getAssets());
    }

    public static void initPaths(Context context) {
        nativeUsrSetPaths(context.getFilesDir().getAbsolutePath(),
                context.getApplicationInfo().nativeLibraryDir);
    }
}
