package com.bocode.app;

import android.app.Presentation;
import android.content.Context;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.os.Bundle;
import android.view.Display;
import android.view.Gravity;
import android.view.Window;
import android.widget.TextView;

import org.json.JSONObject;

/**
 * 虚拟屏：给 agent 一块自己的虚拟显示器（Presentation 私有屏），用
 * virtual_screen 工具 show/hide 文本内容。用于展示进度、日志、调试信息。
 * 普通应用无法在虚拟屏上运行第三方 App（需要系统权限），这是合规的替代。
 */
public final class VirtualScreen {

    private static VirtualDisplay sDisplay;
    private static VirtualPresentation sPresentation;

    private VirtualScreen() {
    }

    public static String dispatch(Context ctx, JSONObject args) {
        String action = args.optString("action", "show").trim();
        try {
            if ("hide".equals(action)) {
                return hide();
            }
            return show(ctx, args.optString("text", ""));
        } catch (Throwable t) {
            return "(虚拟屏失败: " + t.getMessage() + ")";
        }
    }

    /** 虚拟屏是否处于开启状态。 */
    public static synchronized boolean isRunning() {
        return sDisplay != null && sPresentation != null;
    }

    /** show：创建虚拟屏并把文本显示上去（重复 show 更新内容）。 */
    public static synchronized String show(Context ctx, String text) {
        DisplayManager dm = (DisplayManager)
                ctx.getSystemService(Context.DISPLAY_SERVICE);
        if (dm == null) return "(虚拟屏不可用)";

        if (sPresentation != null) {
            try {
                sPresentation.updateText(text);
                return "虚拟屏已更新内容";
            } catch (Throwable ignored) {
                // 窗口已失效，重建
            }
        }
        if (sDisplay == null) {
            sDisplay = dm.createVirtualDisplay("bocode-vscreen",
                    720, 1280, 160, null,
                    DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION
                            | DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY);
        }
        if (sDisplay == null) return "(虚拟屏创建失败)";
        Display display = dm.getDisplay(sDisplay.getDisplay().getDisplayId());
        if (display == null) {
            sDisplay.release();
            sDisplay = null;
            return "(虚拟屏显示器不可用)";
        }
        sPresentation = new VirtualPresentation(ctx, display, text);
        try {
            sPresentation.show();
        } catch (Throwable t) {
            return "(虚拟屏显示失败: " + t.getMessage() + ")";
        }
        return "虚拟屏已开启（720x1280），内容已显示";
    }

    public static synchronized String hide() {
        boolean had = false;
        if (sPresentation != null) {
            try {
                sPresentation.dismiss();
            } catch (Throwable ignored) {
            }
            sPresentation = null;
            had = true;
        }
        if (sDisplay != null) {
            try {
                sDisplay.release();
            } catch (Throwable ignored) {
            }
            sDisplay = null;
            had = true;
        }
        return had ? "虚拟屏已关闭" : "（虚拟屏未开启）";
    }

    /** 私有虚拟屏上的呈现窗口：纯文本展示区。 */
    private static final class VirtualPresentation extends Presentation {
        private final String text;
        private TextView body;

        VirtualPresentation(Context outerContext, Display display, String text) {
            super(outerContext, display);
            this.text = text;
        }

        @Override
        protected void onCreate(Bundle savedInstanceState) {
            super.onCreate(savedInstanceState);
            android.widget.ScrollView scroll = new android.widget.ScrollView(getContext());
            body = new TextView(getContext());
            body.setText(text.isEmpty() ? "（虚拟屏就绪，agent 可用 virtual_screen 工具更新内容）"
                    : text);
            body.setTextSize(14);
            body.setTextColor(0xFFE4E4E4);
            body.setBackgroundColor(0xFF0E0E12);
            body.setPadding(dp(20), dp(20), dp(20), dp(20));
            body.setTextIsSelectable(true);
            scroll.addView(body);
            setContentView(scroll);
            Window w = getWindow();
            if (w != null) {
                w.setGravity(Gravity.CENTER);
                w.setLayout(android.view.WindowManager.LayoutParams.MATCH_PARENT,
                        android.view.WindowManager.LayoutParams.MATCH_PARENT);
            }
        }

        void updateText(String newText) {
            if (body != null) {
                body.setText(newText.isEmpty()
                        ? "（内容已清空）" : newText);
            }
        }

        private int dp(int v) {
            return Math.round(getResources().getDisplayMetrics().density * v);
        }
    }
}
