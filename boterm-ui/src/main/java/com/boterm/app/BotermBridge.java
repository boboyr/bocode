package com.boterm.app;

import com.boterm.lib.BotermNative;

/**
 * Java ⇄ C++（libboterm.so 里的 HuxerUI Runtime）的薄 JNI 层。
 *
 * 方向约定：
 * - Java → C++：直接 native 调用（恢复数据、启动参数、仓库结果、焦点请求）。
 * - C++ → Java：C++ 在 UI 线程通过 JNI 调本类的静态私有方法
 *   （requestRepo / applyRepo / recoverWindow / hideImeIfVisible /
 *    openStorageSettings）。
 *
 * 所有 native 方法都在 libboterm.so 里实现（app/src/main/cpp/bridge.cpp）。
 */
public final class BotermBridge {
    private BotermBridge() {
    }

    /** 当前 TerminalActivity；C++ 通过本类回调 Activity 能力（recoverWindow 等）。 */
    public static TerminalActivity activity;

    // ------------------------------------------------------------------
    // Java → C++
    // ------------------------------------------------------------------

    /**
     * 交付窗口/进程恢复数据（TerminalActivity.onCreate 在 super 之前从
     * savedInstanceState 解出）。C++ 侧缓存，InstallApplication 钩子消费。
     */
    public static native void nativeDeliverRestore(
            boolean hasRestore, String idsCsv, String namesJoined, int activeIndex, int counter);

    /** 交付启动参数 run/bench/drawer（首次启动与 onNewIntent）。 */
    public static native void nativeIntentChanged(String run, boolean bench, boolean drawer);

    /** 返回键逐级上交（C++：侧栏 → 软键盘 → 交给系统）。 */
    public static native boolean nativeBack();

    /** 唤醒软键盘（onResume 自动弹出）。 */
    public static native void nativeFocusTerminal();

    /** onSaveInstanceState：从 C++ 模型取会话快照；无会话返回 null。 */
    static native int[] nativeCaptureIds();

    static native String[] nativeCaptureNames();

    /** 返回 [会话数, activeIdx, counter]；无会话返回 null。 */
    static native int[] nativeCaptureMeta();

    /** apt -repo 读取完成（UI 线程回调）。 */
    static native void nativeRepoResult(String text);

    /** apt -repo <url> 应用完成（UI 线程回调）。 */
    static native void nativeRepoApplied(boolean ok, String message);

    /** 顶栏状态文字（ADB 配对结果等）。 */
    static native void nativeStatus(String text);

    /** 当前未退出的会话数（前台通知启动时取一次初始值）。 */
    static native int nativeSessionCount();

    // ------------------------------------------------------------------
    // C++ → Java（HuxerUI UI 线程，线程已 attach）
    // ------------------------------------------------------------------

    /** C++ 侧栏打开/切源后都要回显仓库地址：读 apt -repo。 */
    @SuppressWarnings("unused")
    private static void requestRepo() {
        final TerminalActivity host = activity;
        if (host == null) {
            return;
        }
        new Thread(() -> {
            final String out;
            try {
                BotermNative.initPaths(host);
                out = BotermNative.nativeUsrRunZcli(new String[]{"apt", "-repo"});
            } catch (Throwable error) {
                host.runOnUiThread(() -> nativeRepoResult("读取失败：" + error.getMessage()));
                return;
            }
            host.runOnUiThread(() -> nativeRepoResult(out.trim()));
        }, "boterm-bridge-repo").start();
    }

    /** 应用新软件源：nativeUsrRunZcli 走 zcli apt -repo <url>，完成后回读。 */
    @SuppressWarnings("unused")
    private static void applyRepo(String url) {
        final TerminalActivity host = activity;
        if (host == null || url == null || url.trim().isEmpty()) {
            return;
        }
        final String trimmed = url.trim();
        new Thread(() -> {
            boolean ok;
            String message;
            try {
                BotermNative.initPaths(host);
                String out = BotermNative.nativeUsrRunZcli(
                        new String[]{"apt", "-repo", trimmed});
                ok = out != null && !out.trim().isEmpty();
                message = ok ? "软件源已切换" : "切换失败";
            } catch (Throwable error) {
                ok = false;
                message = "切换失败：" + error.getMessage();
            }
            final boolean success = ok;
            final String shown = message;
            host.runOnUiThread(() -> {
                nativeRepoApplied(success, shown);
                requestRepo();
            });
        }, "boterm-bridge-repo").start();
    }

    /** 终端渲染卡死的窗口自愈（限频在 Activity 内）。 */
    @SuppressWarnings("unused")
    private static void recoverWindow() {
        if (activity != null) {
            activity.recoverWindow();
        }
    }

    /** 返回键第二优先级：收起软键盘。返回是否处理了。 */
    @SuppressWarnings("unused")
    private static boolean hideImeIfVisible() {
        return activity != null && activity.hideImeIfVisible();
    }

    /** 侧栏「ADB 配对」：打开开发者选项，等配对服务并弹通知栏输入框。 */
    @SuppressWarnings("unused")
    private static void requestAdbPair() {
        TerminalActivity host = activity;
        if (host != null) {
            AdbPairManager.begin(host);
        }
    }

    /** 后台线程更新顶栏状态（native 模型只能在 UI 线程读写）。 */
    static void setStatus(String text) {
        if (text == null) {
            return;
        }
        new android.os.Handler(android.os.Looper.getMainLooper())
                .post(() -> nativeStatus(text));
    }

    /** C++ 会话数变化：刷新前台服务通知（服务未启动时忽略）。 */
    @SuppressWarnings("unused")
    static void updateKeepAlive(int count) {
        BotermKeepAliveService.setSessions(count);
    }

    /** 侧栏「文件权限」入口：跳系统「所有文件访问」设置页。 */
    @SuppressWarnings("unused")
    private static void openStorageSettings() {
        if (activity != null) {
            activity.openAllFilesSettings();
        }
    }

    /** 侧栏打开时查询授权状态（Android 11+ 看「所有文件访问」）。 */
    @SuppressWarnings("unused")
    private static boolean storageGranted() {
        TerminalActivity host = activity;
        if (host == null) {
            return false;
        }
        return host.storageGranted();
    }
}
