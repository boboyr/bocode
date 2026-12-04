package com.bocode.app;

import android.content.Context;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.ViewGroup;
import android.widget.FrameLayout;

/**
 * Hand-rolled left drawer: this app has no AndroidX ({@code useAndroidX=false}
 * and offline builds), so {@code DrawerLayout} is not available.
 *
 * <p>Opening is a horizontal drag that <em>starts inside the left edge strip</em>
 * (so normal terminal tapping/touch-to-type is untouched); closing is a drag
 * left anywhere over the content, or a tap on the scrim.
 */
public final class SidePanel extends FrameLayout {

    public interface Listener {
        void onPanelOpen();
    }

    private final View content;
    private final View panel;
    private final View scrim;
    private final int edgePx;
    private final int slop;

    private int panelWidth;
    private boolean open;
    private boolean tracking, dragging;
    private float downX, downY, startTx;
    private Listener listener;

    public SidePanel(Context ctx, View content_, View panel_) {
        super(ctx);
        content = content_;
        panel = panel_;
        scrim = new View(ctx);
        scrim.setBackgroundColor(0x99000000);
        scrim.setAlpha(0f);
        scrim.setVisibility(INVISIBLE);

        panelWidth = Math.min(dp(ctx, 300),
                (int) (getResources().getDisplayMetrics().widthPixels * 0.78f));

        LayoutParams fill = new LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT);
        addView(content, fill);
        addView(scrim, new LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        addView(panel, new LayoutParams(panelWidth, ViewGroup.LayoutParams.MATCH_PARENT));
        panel.setTranslationX(-panelWidth);
        scrim.setOnClickListener(v -> close());

        int density = (int) ctx.getResources().getDisplayMetrics().density;
        edgePx = Math.max(dp(ctx, 20), density * 8);
        slop = ViewConfiguration.get(ctx).getScaledTouchSlop();
        setClickable(true);
        // 面板实际测得的宽度优先（内容可能更窄/更宽），动画按它算。
        panel.post(() -> {
            if (panel.getWidth() > 0) panelWidth = panel.getWidth();
        });
    }

    public void setListener(Listener l) {
        listener = l;
    }

    public boolean isOpen() {
        return open;
    }

    public void toggle() {
        if (open) close(); else open();
    }

    public void open() {
        open = true;
        scrim.setVisibility(VISIBLE);
        scrim.animate().alpha(1f).setDuration(180).start();
        panel.animate().translationX(0f).setDuration(220).start();
        if (listener != null) listener.onPanelOpen();
    }

    public void close() {
        open = false;
        scrim.animate().alpha(0f).setDuration(180).withEndAction(() -> scrim.setVisibility(INVISIBLE)).start();
        panel.animate().translationX(-panelWidth).setDuration(220).start();
    }

    // ------------------------------------------------------------------ gestures

    @Override
    public boolean onInterceptTouchEvent(MotionEvent ev) {
        switch (ev.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                if (open) {
                    // 面板内的触摸交给面板；内容区（含遮罩）由本层接手做关闭
                    tracking = ev.getX() > panelWidth;
                } else {
                    tracking = ev.getX() <= edgePx;
                }
                downX = ev.getX();
                downY = ev.getY();
                startTx = panel.getTranslationX();
                dragging = false;
                return false;
            case MotionEvent.ACTION_MOVE:
                if (!tracking) return false;
                float dx = ev.getX() - downX;
                float dy = ev.getY() - downY;
                if (Math.abs(dx) <= Math.abs(dy) || Math.abs(dx) < slop) return false;
                if (open ? dx < 0 : dx > 0) {
                    dragging = true;
                    scrim.setVisibility(VISIBLE);
                    return true;
                }
                return false;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL:
                tracking = false;
                dragging = false;
                return false;
            default:
                return false;
        }
    }

    @Override
    public boolean onTouchEvent(MotionEvent ev) {
        if (!dragging && !open) return false;
        switch (ev.getActionMasked()) {
            case MotionEvent.ACTION_MOVE: {
                float dx = ev.getX() - downX;
                if (!dragging) {
                    if (Math.abs(dx) < slop) return true;
                    dragging = true;
                    scrim.setVisibility(VISIBLE);
                }
                float tx = Math.max(-panelWidth, Math.min(0f, startTx + dx));
                panel.setTranslationX(tx);
                scrim.setAlpha(1f - (-tx / panelWidth));
                return true;
            }
            case MotionEvent.ACTION_UP: {
                float tx = panel.getTranslationX();
                boolean wantOpen = tx > -panelWidth * 0.5f;
                dragging = false;
                tracking = false;
                if (wantOpen != open) {
                    open = wantOpen;
                    if (open) {
                        panel.animate().translationX(0f).setDuration(170).start();
                        scrim.animate().alpha(1f).setDuration(170).start();
                        if (listener != null) listener.onPanelOpen();
                    } else {
                        panel.animate().translationX(-panelWidth).setDuration(170).start();
                        scrim.animate().alpha(0f).setDuration(170)
                                .withEndAction(() -> scrim.setVisibility(INVISIBLE)).start();
                    }
                } else if (!open && Math.abs(ev.getX() - downX) < slop) {
                    // 内容区的一次轻点 = 关闭抽屉
                    close();
                } else if (open && downX > panelWidth
                        && Math.abs(ev.getX() - downX) < slop) {
                    // 点在遮罩（内容区）上：关闭；点在面板内部的空白处：不关
                    close();
                } else {
                    settle();
                }
                return true;
            }
            case MotionEvent.ACTION_CANCEL:
                dragging = false;
                tracking = false;
                settle();
                return true;
            default:
                return false;
        }
    }

    private void settle() {
        if (open) {
            panel.animate().translationX(0f).setDuration(150).start();
            scrim.animate().alpha(1f).setDuration(150).start();
        } else {
            panel.animate().translationX(-panelWidth).setDuration(150).start();
            scrim.animate().alpha(0f).setDuration(150)
                    .withEndAction(() -> scrim.setVisibility(INVISIBLE)).start();
        }
    }

    private static int dp(Context ctx, int v) {
        return Math.round(ctx.getResources().getDisplayMetrics().density * v);
    }
}