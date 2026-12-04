package com.bocode.app;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;
import android.view.View;

/** 圆环进度控件（上下文使用率）。 */
public final class RingView extends View {

    private final Paint trackPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint barPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF rect = new RectF();
    private float progress;
    private float stroke = 10f;

    public RingView(Context ctx) {
        super(ctx);
        trackPaint.setStyle(Paint.Style.STROKE);
        trackPaint.setStrokeCap(Paint.Cap.ROUND);
        barPaint.setStyle(Paint.Style.STROKE);
        barPaint.setStrokeCap(Paint.Cap.ROUND);
        trackPaint.setColor(Palette.light ? 0x1F000000 : 0x26FFFFFF);
        barPaint.setColor(Palette.accent);
    }

    public void setStrokeWidth(float px) {
        stroke = px;
        invalidate();
    }

    public void setProgress(float pct) {
        progress = Math.max(0f, Math.min(1f, pct));
        invalidate();
    }

    public void setBarColor(int color) {
        barPaint.setColor(color);
        invalidate();
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        float pad = stroke / 2f + 1f;
        rect.set(pad, pad, getWidth() - pad, getHeight() - pad);
        trackPaint.setStrokeWidth(stroke);
        barPaint.setStrokeWidth(stroke);
        canvas.drawArc(rect, -90f, 360f, false, trackPaint);
        if (progress > 0.001f) {
            canvas.drawArc(rect, -90f, progress * 360f, false, barPaint);
        }
    }
}