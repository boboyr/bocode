package com.boterm.app;

import android.content.Intent;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Bundle;
import android.os.SystemClock;
import android.view.WindowInsets;

import com.boterm.lib.BotermNative;

import org.huxerui.HuxerUIActivity;

/**
 * bocode 内置终端页：HuxerUI（C++）合成的 boterm 终端。
 * 继承 HuxerUIActivity，界面全部由 libboterm.so 里的 C++ Runtime 合成。
 * Java 壳职责与 boterm 一致：生命周期粘贴到桥、系统交互、渲染卡死自愈。
 *
 * <p>从 bocode 聊天页启动：可带 {@code run} extra（在活动会话里执行，
 * 如 {@code cd "/sdcard/x"}）或 {@code adb_pair} extra（直接进 ADB 配对流程）。
 */
public final class TerminalActivity extends HuxerUIActivity {

    /** 只提示一次「所有文件访问」，之后从侧栏入口手动打开。 */
    static final String PREF_STORAGE = "storage_prompted";

    /** static：重建后新实例也要遵守限频，避免「卡死→重建→立刻再卡死」的循环。 */
    private static long sLastRecreateAt;

    static {
        // HuxerUI Runtime（静态链了 C++ 框架）+ usr.cpp 的 $USR 引导 JNI
        System.loadLibrary("boterm");
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        // 顺序很重要：HuxerUI Runtime 在 super.onCreate 里初始化，恢复数据与
        // 启动参数必须先推给桥（libboterm.so 已在 static 块加载），
        // C++ 侧 InstallApplication 钩子随后消费。
        // 重建（recreate / 进程恢复）时不要重复执行启动参数里的命令。
        BotermNative.initPaths(this);
        new Thread(() -> BotermNative.ensureUsr(this), "boterm-usr").start();
        deliverRestore(savedInstanceState);
        if (savedInstanceState == null) {
            deliverIntent(getIntent());
        } else {
            BotermBridge.nativeIntentChanged("", false, false);
        }
        super.onCreate(savedInstanceState);

        BotermBridge.activity = this;

        // 前台服务：通知栏常驻（会话数 / 唤醒锁 / 退出），后台与熄屏时命令继续跑。
        BotermKeepAliveService.start(this);

        // Android 13+ 通知需要运行时权限，前台服务通知才能在通知栏显示。
        if (Build.VERSION.SDK_INT >= 33
                && checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS)
                != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[]{android.Manifest.permission.POST_NOTIFICATIONS}, 1);
        }

        // 命令行触发：不跳开发者选项，配对对话框已打开时直接等 mDNS 弹通知栏输入框。
        if (getIntent() != null && getIntent().getBooleanExtra("adb_pair", false)) {
            getWindow().getDecorView().postDelayed(
                    () -> AdbPairManager.begin(this, false), 500);
        }
        consumePairCodeIntent(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        deliverIntent(intent);
        if (intent != null && intent.getBooleanExtra("adb_pair", false)) {
            AdbPairManager.begin(this, false);
        }
        consumePairCodeIntent(intent);
    }

    /** 点「ADB 配对」通知：通知栏 RemoteInput 没展开时，应用内弹 6 位码输入框。 */
    private void consumePairCodeIntent(Intent intent) {
        if (intent == null || !intent.getBooleanExtra("adb_pair_code", false)) {
            return;
        }
        intent.removeExtra("adb_pair_code");
        getWindow().getDecorView().postDelayed(this::showPairCodeDialog, 600);
    }

    private void showPairCodeDialog() {
        final android.widget.EditText input = new android.widget.EditText(this);
        input.setInputType(android.text.InputType.TYPE_CLASS_NUMBER);
        input.setHint("无线调试显示的 6 位配对码");
        input.setFilters(new android.text.InputFilter[]{
                new android.text.InputFilter.LengthFilter(6)});
        new android.app.AlertDialog.Builder(this)
                .setTitle("ADB 配对（无线调试）")
                .setMessage("在 无线调试 →「使用配对码配对设备」的对话框里查看 6 位数字。")
                .setView(input)
                .setPositiveButton("配对", (dialog, which) -> {
                    String code = input.getText() != null ? input.getText().toString() : "";
                    AdbPairManager.pairCodeReceived(this, code);
                })
                .setNegativeButton("取消", null)
                .show();
    }

    @Override
    protected void onResume() {
        super.onResume();
        // 刚因画面卡死重建过窗口：不再自动弹键盘，避免又一次 IME/resize 切换。
        boolean justRecovered = SystemClock.uptimeMillis() - sLastRecreateAt < 5000;
        if (!justRecovered) {
            getWindow().getDecorView().postDelayed(
                    BotermBridge::nativeFocusTerminal, 350);
        }
    }

    @Override
    protected void onDestroy() {
        if (BotermBridge.activity == this) {
            BotermBridge.activity = null;
        }
        super.onDestroy();
    }

    // ------------------------------------------------------------- 返回键

    @Override
    protected void onUnhandledBack() {
        if (BotermBridge.nativeBack()) {
            return;
        }
        super.onUnhandledBack();
    }

    @Override
    public void onBackPressed() {
        if (BotermBridge.nativeBack()) {
            return;
        }
        super.onBackPressed();
    }

    /** C++ 返回键处理的第二级：先收软键盘。由 BotermBridge 回调。 */
    boolean hideImeIfVisible() {
        if (Build.VERSION.SDK_INT < 30) {
            return false;
        }
        WindowInsets insets = getWindow().getDecorView().getRootWindowInsets();
        if (insets == null || !insets.isVisible(WindowInsets.Type.ime())) {
            return false;
        }
        android.view.inputmethod.InputMethodManager imm =
                (android.view.inputmethod.InputMethodManager)
                        getSystemService(INPUT_METHOD_SERVICE);
        if (imm != null) {
            imm.hideSoftInputFromWindow(getWindow().getDecorView().getWindowToken(), 0);
        }
        return true;
    }

    // ------------------------------------------------- 渲染卡死窗口自愈

    /** 「网格一直在变、画面却完全不再重绘」时的自愈（限频 + 保留会话 + recreate）。 */
    void recoverWindow() {
        long now = SystemClock.uptimeMillis();
        if (now - sLastRecreateAt < 15000) {
            return;
        }
        sLastRecreateAt = now;
        // 会话活在应用进程的 PtyHost 里（不随窗口销毁），重建窗口不会打断下载。
        recreate();
    }

    @Override
    protected void onSaveInstanceState(Bundle outState) {
        super.onSaveInstanceState(outState);
        int[] meta = BotermBridge.nativeCaptureMeta();
        if (meta == null || meta[0] == 0) {
            return;  // C++ 模型还没有会话（首帧前），保持空恢复态。
        }
        outState.putIntArray("session_ids", BotermBridge.nativeCaptureIds());
        outState.putStringArray("session_names", BotermBridge.nativeCaptureNames());
        outState.putInt("session_active", meta[1]);
        outState.putInt("session_counter", meta[2]);
    }

    // ------------------------------------------------- 桥交付（恢复数据 / 启动参数）

    /**
     * 把保存的会话现场解包后推给 C++（ids csv + \n 连接的名字 + 活动下标 +
     * 计数，格式与 BotermModel::RestoreSessions 对齐）。无会话时保持空恢复态。
     */
    private static void deliverRestore(Bundle state) {
        if (state == null) {
            return;
        }
        int[] ids = state.getIntArray("session_ids");
        if (ids == null || ids.length == 0) {
            return;
        }
        String[] names = state.getStringArray("session_names");
        StringBuilder idsCsv = new StringBuilder();
        StringBuilder namesJoined = new StringBuilder();
        for (int i = 0; i < ids.length; i++) {
            if (i > 0) {
                idsCsv.append(',');
                namesJoined.append('\n');
            }
            idsCsv.append(ids[i]);
            namesJoined.append(names != null && i < names.length && names[i] != null
                    ? names[i] : "会话" + (i + 1));
        }
        BotermBridge.nativeDeliverRestore(true, idsCsv.toString(), namesJoined.toString(),
                state.getInt("session_active", 0), state.getInt("session_counter", 0));
    }

    /** 启动参数 run/bench/drawer（extras 名与 boterm 一致，drawer 打开侧栏）。 */
    private static void deliverIntent(Intent intent) {
        if (intent == null) {
            return;
        }
        BotermBridge.nativeIntentChanged(intent.getStringExtra("run"),
                intent.getBooleanExtra("bench", false),
                intent.getBooleanExtra("drawer", false));
    }

    // ------------------------------------------------- 文件访问权限

    /** Android 11+ 看「所有文件访问」；更老的系统看 READ/WRITE_EXTERNAL_STORAGE。 */
    boolean storageGranted() {
        if (Build.VERSION.SDK_INT >= 30) {
            return android.os.Environment.isExternalStorageManager();
        }
        return checkSelfPermission(android.Manifest.permission.WRITE_EXTERNAL_STORAGE)
                == PackageManager.PERMISSION_GRANTED;
    }

    void openAllFilesSettings() {
        try {
            startActivity(new Intent(
                    android.provider.Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                    android.net.Uri.parse("package:" + getPackageName())));
        } catch (Exception e) {
            try {
                startActivity(new Intent(
                        android.provider.Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
            } catch (Exception ignored) {
                android.widget.Toast.makeText(this, "系统没有「所有文件访问」设置页",
                        android.widget.Toast.LENGTH_LONG).show();
            }
        }
    }
}
