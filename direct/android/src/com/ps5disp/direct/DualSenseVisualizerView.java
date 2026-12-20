package com.ps5disp.direct;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.util.TypedValue;
import android.view.View;

public final class DualSenseVisualizerView extends View {
    private final Paint mStroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint mFill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint mText = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF mRect = new RectF();

    private int mButtons = 0;
    private int mLx = 128, mLy = 128, mRx = 128, mRy = 128;
    private int mL2 = 0, mR2 = 0;
    private int mTouchCount = 0, mT0X = 0, mT0Y = 0;
    private boolean mConnected = false;

    public DualSenseVisualizerView(Context ctx) {
        super(ctx);
        mStroke.setStyle(Paint.Style.STROKE);
        mStroke.setStrokeWidth(Theme.dp(ctx, 1.5f));
        mStroke.setStrokeCap(Paint.Cap.ROUND);
        mFill.setStyle(Paint.Style.FILL);
        mText.setTypeface(Typeface.MONOSPACE);
        mText.setTextAlign(Paint.Align.CENTER);
        mText.setTextSize(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_SP, 11.5f, ctx.getResources().getDisplayMetrics()));
    }

    public void setConnected(boolean connected) {
        if (mConnected != connected) {
            mConnected = connected;
            invalidate();
        }
    }

    public void update(int buttons, int lx, int ly, int rx, int ry, int l2, int r2,
                       int touchCount, int t0x, int t0y) {
        mButtons = buttons;
        mLx = lx; mLy = ly; mRx = rx; mRy = ry;
        mL2 = l2; mR2 = r2;
        mTouchCount = touchCount; mT0X = t0x; mT0Y = t0y;
        invalidate();
    }

    private boolean isDown(int bit) {
        return (mButtons & bit) != 0;
    }

    @Override
    protected void onDraw(Canvas c) {
        super.onDraw(c);
        float w = getWidth();
        float h = getHeight();
        if (w < 10 || h < 10) return;

        float pad = w * 0.035f;
        float sw = Math.max(1.5f, h * 0.008f);
        mStroke.setStrokeWidth(sw);

        // Background well
        mFill.setColor(Theme.MIDNIGHT_GROUND);
        mRect.set(0, 0, w, h);
        float rad = h * 0.03f;
        c.drawRoundRect(mRect, rad, rad, mFill);
        mStroke.setColor(Theme.RULE_HAIRLINE);
        c.drawRoundRect(mRect, rad, rad, mStroke);

        // Top shoulders: L2 / L1 on left, R1 / R2 on right
        float barH = h * 0.075f;
        float topY = h * 0.09f;
        float trigW = w * 0.16f;
        drawAnalogBar(c, pad, topY, trigW, barH, mL2 / 255f, "L2");
        drawAnalogBar(c, w - pad - trigW, topY, trigW, barH, mR2 / 255f, "R2");

        float shW = w * 0.10f;
        drawButtonPill(c, pad + trigW + w * 0.02f, topY, shW, barH, "L1", isDown(DualSenseController.PS_L1));
        drawButtonPill(c, w - pad - trigW - w * 0.02f - shW, topY, shW, barH, "R1", isDown(DualSenseController.PS_R1));

        // Center Touchpad
        float tpW = w * 0.30f;
        float tpH = h * 0.24f;
        float tpX = (w - tpW) * 0.5f;
        float tpY = h * 0.22f;
        mRect.set(tpX, tpY, tpX + tpW, tpY + tpH);
        mFill.setColor(isDown(DualSenseController.PS_TOUCHPAD) ? Theme.COBALT_TINT : Theme.SLATE_SURFACE);
        c.drawRoundRect(mRect, rad, rad, mFill);
        mStroke.setColor(isDown(DualSenseController.PS_TOUCHPAD) ? Theme.SIGNAL_COBALT : Theme.RULE_STRONG);
        c.drawRoundRect(mRect, rad, rad, mStroke);
        mText.setColor(Theme.COOL_MUTED);
        c.drawText("TOUCHPAD", tpX + tpW * 0.5f, tpY + tpH * 0.58f, mText);

        if (mTouchCount > 0) {
            float fx = tpX + (mT0X / 1919f) * tpW;
            float fy = tpY + (mT0Y / 1079f) * tpH;
            mFill.setColor(Theme.SIGNAL_EMERALD);
            c.drawCircle(fx, fy, Math.max(5f, h * 0.025f), mFill);
        }

        // Create / PS / Options row
        float smallW = w * 0.06f;
        float smallH = barH * 0.72f;
        drawButtonPill(c, tpX - smallW - w * 0.015f, tpY + h * 0.01f, smallW, smallH, "CR", isDown(DualSenseController.PS_CREATE));
        drawButtonPill(c, tpX + tpW + w * 0.015f, tpY + h * 0.01f, smallW, smallH, "OP", isDown(DualSenseController.PS_OPTIONS));
        drawButtonPill(c, w * 0.5f - w * 0.045f, tpY + tpH + h * 0.05f, w * 0.09f, barH * 0.85f, "PS", isDown(DualSenseController.PS_PS));

        // Left D-Pad
        float dpadCx = w * 0.16f;
        float dpadCy = h * 0.44f;
        float dStep = Math.min(w, h) * 0.105f;
        float dSz = dStep * 0.78f;
        drawRoundBtn(c, dpadCx, dpadCy - dStep, dSz * 0.52f, "U", isDown(DualSenseController.PS_UP));
        drawRoundBtn(c, dpadCx, dpadCy + dStep, dSz * 0.52f, "D", isDown(DualSenseController.PS_DOWN));
        drawRoundBtn(c, dpadCx - dStep, dpadCy, dSz * 0.52f, "L", isDown(DualSenseController.PS_LEFT));
        drawRoundBtn(c, dpadCx + dStep, dpadCy, dSz * 0.52f, "R", isDown(DualSenseController.PS_RIGHT));

        // Right Face buttons
        float faceCx = w * 0.84f;
        float faceCy = h * 0.44f;
        drawRoundBtn(c, faceCx, faceCy - dStep, dSz * 0.52f, "T", isDown(DualSenseController.PS_TRIANGLE));
        drawRoundBtn(c, faceCx + dStep, faceCy, dSz * 0.52f, "O", isDown(DualSenseController.PS_CIRCLE));
        drawRoundBtn(c, faceCx, faceCy + dStep, dSz * 0.52f, "X", isDown(DualSenseController.PS_CROSS));
        drawRoundBtn(c, faceCx - dStep, faceCy, dSz * 0.52f, "S", isDown(DualSenseController.PS_SQUARE));

        // Left & Right Analog Sticks
        float stickR = Math.min(w * 0.092f, h * 0.155f);
        float stickY = h * 0.72f;
        drawStick(c, w * 0.33f, stickY, stickR, mLx, mLy, "L3", isDown(DualSenseController.PS_L3));
        drawStick(c, w * 0.67f, stickY, stickR, mRx, mRy, "R3", isDown(DualSenseController.PS_R3));

        // Subtle muted status if disconnected
        if (!mConnected) {
            mText.setColor(Theme.NIGHT_AMBER);
            c.drawText("PAIR OR CONNECT A CONTROLLER TO TEST INPUT", w * 0.5f, h * 0.945f, mText);
        } else {
            mText.setColor(Theme.COOL_MUTED);
            c.drawText(String.format("LX %3d  LY %3d   |   RX %3d  RY %3d", mLx, mLy, mRx, mRy),
                    w * 0.5f, h * 0.945f, mText);
        }
    }

    private void drawAnalogBar(Canvas c, float x, float y, float w, float h, float frac, String label) {
        mRect.set(x, y, x + w, y + h);
        float r = h * 0.25f;
        mFill.setColor(Theme.SLATE_SURFACE);
        c.drawRoundRect(mRect, r, r, mFill);
        if (frac > 0.02f) {
            mFill.setColor(Theme.SIGNAL_COBALT);
            mRect.set(x, y, x + w * Math.min(1f, frac), y + h);
            c.drawRoundRect(mRect, r, r, mFill);
        }
        mRect.set(x, y, x + w, y + h);
        mStroke.setColor(frac > 0.05f ? Theme.SIGNAL_COBALT : Theme.RULE_STRONG);
        c.drawRoundRect(mRect, r, r, mStroke);
        mText.setColor(frac > 0.45f ? Theme.MIDNIGHT_GROUND : Theme.CHALK_INK);
        c.drawText(label + " " + Math.round(frac * 100) + "%", x + w * 0.5f, y + h * 0.68f, mText);
    }

    private void drawButtonPill(Canvas c, float x, float y, float w, float h, String label, boolean active) {
        mRect.set(x, y, x + w, y + h);
        float r = h * 0.25f;
        mFill.setColor(active ? Theme.SIGNAL_EMERALD : Theme.SLATE_CONTROL);
        c.drawRoundRect(mRect, r, r, mFill);
        mStroke.setColor(active ? Theme.SIGNAL_EMERALD : Theme.RULE_STRONG);
        c.drawRoundRect(mRect, r, r, mStroke);
        mText.setColor(active ? Theme.MIDNIGHT_GROUND : Theme.CHALK_INK);
        c.drawText(label, x + w * 0.5f, y + h * 0.68f, mText);
    }

    private void drawRoundBtn(Canvas c, float cx, float cy, float r, String label, boolean active) {
        mFill.setColor(active ? Theme.SIGNAL_COBALT : Theme.SLATE_CONTROL);
        c.drawCircle(cx, cy, r, mFill);
        mStroke.setColor(active ? Theme.SIGNAL_COBALT : Theme.RULE_STRONG);
        c.drawCircle(cx, cy, r, mStroke);
        mText.setColor(active ? Theme.MIDNIGHT_GROUND : Theme.CHALK_INK);
        c.drawText(label, cx, cy + r * 0.28f, mText);
    }

    private void drawStick(Canvas c, float cx, float cy, float r, int ax, int ay, String label, boolean pressed) {
        mFill.setColor(Theme.SLATE_SURFACE);
        c.drawCircle(cx, cy, r, mFill);
        mStroke.setColor(pressed ? Theme.SIGNAL_EMERALD : Theme.RULE_STRONG);
        c.drawCircle(cx, cy, r, mStroke);
        // crosshair
        mStroke.setColor(Theme.RULE_HAIRLINE);
        c.drawLine(cx - r * 0.8f, cy, cx + r * 0.8f, cy, mStroke);
        c.drawLine(cx, cy - r * 0.8f, cx, cy + r * 0.8f, mStroke);
        // dot
        float dx = ((ax - 128) / 127f) * (r * 0.68f);
        float dy = ((ay - 128) / 127f) * (r * 0.68f);
        boolean moved = Math.abs(ax - 128) > 8 || Math.abs(ay - 128) > 8;
        mFill.setColor(pressed ? Theme.SIGNAL_EMERALD : (moved ? Theme.SIGNAL_COBALT : Theme.COOL_MUTED));
        c.drawCircle(cx + dx, cy + dy, r * 0.26f, mFill);
        mText.setColor(Theme.COOL_DIM);
        c.drawText(label, cx, cy - r - r * 0.22f, mText);
    }
}
