package com.bocode.app;

import android.accessibilityservice.AccessibilityService;
import android.accessibilityservice.GestureDescription;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.Path;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.provider.Settings;
import android.util.DisplayMetrics;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.view.accessibility.AccessibilityEvent;
import android.view.accessibility.AccessibilityNodeInfo;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

/**
 * bocode 的无障碍服务：agent 操控手机的执行端
 * （点击/滑动/返回/主屏/填文本），并在屏幕右侧常驻一个
 * 可拖拽、松手自动吸附边缘的无障碍悬浮菜单。
 * 无障碍设置列表里显示为「bocode」，与主应用同包同 APK。
 */
public final class BocodeAccessibilityService extends AccessibilityService {

    /** 当前已连接的服务实例；未开启时为 null。 */
    public static volatile BocodeAccessibilityService instance;

    private WindowManager windowManager;

    /** 右侧悬浮条：图标 + 开/关角标 + 关闭 ×。 */
    private View bubbleView;
    private TextView badgeView;
    private WindowManager.LayoutParams bubbleParams;
    private boolean menuActive = true;

    /** 展开的快捷菜单。 */
    private View menuRoot;
    private boolean menuShowing;

    @Override
    protected void onServiceConnected() {
        super.onServiceConnected();
        instance = this;
        windowManager = (WindowManager) getSystemService(WINDOW_SERVICE);
        if (AppPrefs.floatingMenuOn(this)) {
            showBubble();
        }
        android.widget.Toast.makeText(this, "bocode 无障碍已开启",
                android.widget.Toast.LENGTH_SHORT).show();
    }

    @Override
    public boolean onUnbind(Intent intent) {
        hideFloating();
        if (instance == this) {
            instance = null;
        }
        return super.onUnbind(intent);
    }

    @Override
    public void onDestroy() {
        hideFloating();
        if (instance == this) {
            instance = null;
        }
        super.onDestroy();
    }

    @Override
    public void onAccessibilityEvent(AccessibilityEvent event) {
        // 只做手势执行端，不监听内容
    }

    @Override
    public void onInterrupt() {
    }

    // ---------------------------------------------------------------- 状态

    /** 本应用的无障碍服务组件名。 */
    public static ComponentName component(Context ctx) {
        return new ComponentName(ctx, BocodeAccessibilityService.class);
    }

    /** 无障碍服务是否已在系统设置里开启。 */
    public static boolean isEnabled(Context ctx) {
        try {
            String enabled = Settings.Secure.getString(ctx.getContentResolver(),
                    Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES);
            if (enabled == null || enabled.isEmpty()) return false;
            String flat = component(ctx).flattenToString();
            String shortFlat = component(ctx).flattenToShortString();
            return enabled.contains(flat) || enabled.contains(shortFlat);
        } catch (Throwable ignored) {
            return false;
        }
    }

    /** 服务实例是否已连接（可执行手势）。 */
    public static boolean isConnected() {
        return instance != null;
    }

    /** 设置页开关：显示/隐藏右侧悬浮菜单。 */
    public void setFloatingMenuEnabled(boolean on) {
        if (on) {
            showBubble();
        } else {
            hideFloating();
        }
    }

    // ---------------------------------------------------------------- 悬浮钮

    private void showBubble() {
        if (bubbleView != null) return;
        if (windowManager == null) {
            windowManager = (WindowManager) getSystemService(WINDOW_SERVICE);
        }
        if (windowManager == null) return;
        menuActive = AppPrefs.floatingMenuActive(this);

        final int w = dp(68);
        final int h = dp(112);
        final int iconSize = dp(52);
        final int edge = dp(2);
        DisplayMetrics dm = getResources().getDisplayMetrics();
        final int screenW = dm.widthPixels;
        final int screenH = dm.heightPixels;

        FrameLayout root = new FrameLayout(this);

        // 白色圆角应用图标
        final FrameLayout iconBox = new FrameLayout(this);
        GradientDrawable iconBg = new GradientDrawable();
        iconBg.setColor(0xF2FFFFFF);
        iconBg.setCornerRadius(dp(16));
        iconBg.setStroke(dp(1), 0x33000000);
        iconBox.setBackground(iconBg);
        try {
            android.graphics.drawable.Drawable icon =
                    getPackageManager().getApplicationIcon(getPackageName());
            android.widget.ImageView iv = new android.widget.ImageView(this);
            iv.setImageDrawable(icon);
            int p = dp(8);
            iv.setPadding(p, p, p, p);
            iconBox.addView(iv, new FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT,
                    FrameLayout.LayoutParams.MATCH_PARENT));
        } catch (Throwable ignored) {
            TextView t = new TextView(this);
            t.setText(">_");
            t.setTextColor(0xFF1B2230);
            t.setTextSize(14);
            t.setTypeface(android.graphics.Typeface.MONOSPACE,
                    android.graphics.Typeface.BOLD);
            t.setGravity(Gravity.CENTER);
            iconBox.addView(t, new FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT,
                    FrameLayout.LayoutParams.MATCH_PARENT));
        }
        FrameLayout.LayoutParams iconLp = new FrameLayout.LayoutParams(iconSize, iconSize);
        iconLp.leftMargin = dp(8);
        iconLp.topMargin = dp(18);
        root.addView(iconBox, iconLp);

        // 开/关角标
        badgeView = new TextView(this);
        badgeView.setTextSize(10);
        badgeView.setTextColor(Color.WHITE);
        badgeView.setGravity(Gravity.CENTER);
        badgeView.setPadding(dp(4), 0, dp(4), 0);
        badgeView.setOnClickListener(v -> {
            menuActive = !menuActive;
            AppPrefs.setFloatingMenuActive(this, menuActive);
            updateBadge();
            if (!menuActive) dismissMenu();
        });
        FrameLayout.LayoutParams badgeLp = new FrameLayout.LayoutParams(dp(34), dp(20));
        badgeLp.leftMargin = dp(32);
        badgeLp.topMargin = dp(10);
        root.addView(badgeView, badgeLp);
        updateBadge();

        // 下方关闭 ×
        TextView close = new TextView(this);
        close.setText("×");
        close.setTextSize(16);
        close.setTextColor(0xFF555A66);
        close.setGravity(Gravity.CENTER);
        GradientDrawable closeBg = new GradientDrawable();
        closeBg.setShape(GradientDrawable.OVAL);
        closeBg.setColor(0xE6FFFFFF);
        closeBg.setStroke(dp(1), 0x22000000);
        close.setBackground(closeBg);
        close.setContentDescription("关闭悬浮菜单图标");
        close.setOnClickListener(v -> {
            AppPrefs.setFloatingMenuOn(this, false);
            hideFloating();
            android.widget.Toast.makeText(this,
                    "已隐藏悬浮菜单，可在 bocode 设置里重新开启",
                    android.widget.Toast.LENGTH_SHORT).show();
        });
        FrameLayout.LayoutParams closeLp = new FrameLayout.LayoutParams(dp(28), dp(28));
        closeLp.leftMargin = dp(20);
        closeLp.topMargin = dp(76);
        root.addView(close, closeLp);

        bubbleParams = new WindowManager.LayoutParams(
                w, h,
                Build.VERSION.SDK_INT >= 22
                        ? WindowManager.LayoutParams.TYPE_ACCESSIBILITY_OVERLAY
                        : WindowManager.LayoutParams.TYPE_PHONE,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
                PixelFormat.TRANSLUCENT);
        bubbleParams.gravity = Gravity.TOP | Gravity.START;
        bubbleParams.x = screenW - w - edge;
        bubbleParams.y = Math.max(dp(120), screenH / 2 - h / 2);

        final float slop = dp(5);
        iconBox.setOnTouchListener(new View.OnTouchListener() {
            private float downRawX, downRawY;
            private int downX, downY;
            private boolean moved;

            @Override
            public boolean onTouch(View v, MotionEvent event) {
                switch (event.getActionMasked()) {
                    case MotionEvent.ACTION_DOWN:
                        downRawX = event.getRawX();
                        downRawY = event.getRawY();
                        downX = bubbleParams.x;
                        downY = bubbleParams.y;
                        moved = false;
                        return true;
                    case MotionEvent.ACTION_MOVE: {
                        float dx = event.getRawX() - downRawX;
                        float dy = event.getRawY() - downRawY;
                        if (Math.abs(dx) > slop || Math.abs(dy) > slop) moved = true;
                        bubbleParams.x = clamp(downX + (int) dx, 0, screenW - w);
                        bubbleParams.y = clamp(downY + (int) dy, 0, screenH - h);
                        try {
                            windowManager.updateViewLayout(bubbleView, bubbleParams);
                        } catch (Throwable ignored) {
                        }
                        return true;
                    }
                    case MotionEvent.ACTION_UP:
                    case MotionEvent.ACTION_CANCEL:
                        if (!moved) {
                            if (menuActive) {
                                toggleMenu();
                            } else {
                                android.widget.Toast.makeText(BocodeAccessibilityService.this,
                                        "悬浮菜单已关闭，点右上角「开」恢复",
                                        android.widget.Toast.LENGTH_SHORT).show();
                            }
                        } else {
                            bubbleParams.x = (bubbleParams.x + w / 2 < screenW / 2)
                                    ? edge : screenW - w - edge;
                            bubbleParams.y = clamp(bubbleParams.y, dp(80), screenH - h - dp(80));
                            try {
                                windowManager.updateViewLayout(bubbleView, bubbleParams);
                            } catch (Throwable ignored) {
                            }
                        }
                        return true;
                }
                return false;
            }
        });

        try {
            windowManager.addView(root, bubbleParams);
            bubbleView = root;
        } catch (Throwable ignored) {
            bubbleView = null;
            badgeView = null;
        }
    }

    private void updateBadge() {
        if (badgeView == null) return;
        badgeView.setText(menuActive ? "开" : "关");
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(10));
        bg.setColor(menuActive ? 0xFF16A34A : 0xFF9CA3AF);
        badgeView.setBackground(bg);
        badgeView.setContentDescription(menuActive ? "点击关闭悬浮菜单" : "点击开启悬浮菜单");
    }

    private void hideFloating() {
        dismissMenu();
        if (bubbleView != null && windowManager != null) {
            try {
                windowManager.removeView(bubbleView);
            } catch (Throwable ignored) {
            }
        }
        bubbleView = null;
        badgeView = null;
    }

    private static int clamp(int v, int min, int max) {
        return v < min ? min : (v > max ? max : v);
    }

    // ---------------------------------------------------------------- 快捷菜单

    private void toggleMenu() {
        if (menuShowing) {
            dismissMenu();
        } else {
            showMenu();
        }
    }

    private void showMenu() {
        if (windowManager == null) {
            windowManager = (WindowManager) getSystemService(WINDOW_SERVICE);
        }
        if (windowManager == null) return;
        dismissMenu();

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(0x33000000);
        root.setOnClickListener(v -> dismissMenu());

        LinearLayout panel = new LinearLayout(this);
        panel.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xF01B2230);
        bg.setCornerRadius(dp(18));
        panel.setBackground(bg);
        panel.setPadding(dp(8), dp(8), dp(8), dp(8));
        panel.setOnClickListener(v -> { });

        panel.addView(item("←  返回", () -> {
            dismissMenu();
            global(AccessibilityService.GLOBAL_ACTION_BACK);
        }));
        panel.addView(item("◉  桌面", () -> {
            dismissMenu();
            global(AccessibilityService.GLOBAL_ACTION_HOME);
        }));
        panel.addView(item("▤  通知栏", () -> {
            dismissMenu();
            global(AccessibilityService.GLOBAL_ACTION_NOTIFICATIONS);
        }));
        panel.addView(item("▣  最近任务", () -> {
            dismissMenu();
            global(AccessibilityService.GLOBAL_ACTION_RECENTS);
        }));
        panel.addView(item(">_  打开 bocode", () -> {
            dismissMenu();
            openBocode();
        }));
        panel.addView(item("×  关闭菜单", this::dismissMenu));

        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT);
        lp.gravity = Gravity.END | Gravity.CENTER_VERTICAL;
        lp.rightMargin = dp(64);
        root.addView(panel, lp);

        WindowManager.LayoutParams params = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.MATCH_PARENT,
                Build.VERSION.SDK_INT >= 22
                        ? WindowManager.LayoutParams.TYPE_ACCESSIBILITY_OVERLAY
                        : WindowManager.LayoutParams.TYPE_PHONE,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN,
                PixelFormat.TRANSLUCENT);
        try {
            windowManager.addView(root, params);
            menuRoot = root;
            menuShowing = true;
        } catch (Throwable ignored) {
            menuRoot = null;
            menuShowing = false;
        }
    }

    private TextView item(String label, Runnable action) {
        TextView t = new TextView(this);
        t.setText(label);
        t.setTextSize(14);
        t.setTextColor(Color.WHITE);
        t.setGravity(Gravity.CENTER_VERTICAL);
        t.setPadding(dp(16), dp(10), dp(16), dp(10));
        t.setOnClickListener(v -> action.run());
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0x22FFFFFF);
        bg.setCornerRadius(dp(10));
        t.setBackground(bg);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                dp(160), LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(6);
        t.setLayoutParams(lp);
        return t;
    }

    private void dismissMenu() {
        if (!menuShowing || menuRoot == null) {
            menuShowing = false;
            return;
        }
        try {
            windowManager.removeView(menuRoot);
        } catch (Throwable ignored) {
        }
        menuRoot = null;
        menuShowing = false;
    }

    private void openBocode() {
        try {
            Intent i = new Intent(this, MainActivity.class);
            i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                    | Intent.FLAG_ACTIVITY_REORDER_TO_FRONT);
            startActivity(i);
        } catch (Throwable ignored) {
        }
    }

    private int dp(int v) {
        return Math.round(getResources().getDisplayMetrics().density * v);
    }

    // ---------------------------------------------------------------- 动作

    public boolean tap(int x, int y) {
        return gesture(x, y, x, y, 60);
    }

    public boolean swipe(int x1, int y1, int x2, int y2, long ms) {
        return gesture(x1, y1, x2, y2, ms);
    }

    public boolean global(int action) {
        try {
            return performGlobalAction(action);
        } catch (Throwable ignored) {
            return false;
        }
    }

    public boolean inputText(String text) {
        try {
            AccessibilityNodeInfo root = getRootInActiveWindow();
            if (root == null) return false;
            AccessibilityNodeInfo focus = root.findFocus(AccessibilityNodeInfo.FOCUS_INPUT);
            if (focus == null || !focus.isEditable()) {
                focus = findEditable(root);
            }
            if (focus == null) return false;
            android.os.Bundle args = new android.os.Bundle();
            args.putCharSequence(AccessibilityNodeInfo.ACTION_ARGUMENT_SET_TEXT_CHARSEQUENCE, text);
            return focus.performAction(AccessibilityNodeInfo.ACTION_SET_TEXT, args);
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static AccessibilityNodeInfo findEditable(AccessibilityNodeInfo node) {
        if (node == null) return null;
        if (node.isEditable()) return node;
        for (int i = 0; i < node.getChildCount(); i++) {
            AccessibilityNodeInfo hit = findEditable(node.getChild(i));
            if (hit != null) return hit;
        }
        return null;
    }

    private boolean gesture(int x1, int y1, int x2, int y2, long ms) {
        if (Build.VERSION.SDK_INT < 24) return false;
        try {
            Path path = new Path();
            path.moveTo(x1, y1);
            if (x1 != x2 || y1 != y2) {
                path.lineTo(x2, y2);
            }
            GestureDescription.Builder b = new GestureDescription.Builder();
            b.addStroke(new GestureDescription.StrokeDescription(path, 0, Math.max(1, ms)));
            return dispatchGesture(b.build(), null, null);
        } catch (Throwable ignored) {
            return false;
        }
    }
}
