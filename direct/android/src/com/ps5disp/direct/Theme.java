package com.ps5disp.direct;

import android.content.Context;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.util.TypedValue;
import android.view.View;
import android.widget.TextView;

public final class Theme {
    // DESIGN.md — Calibrated Night-Room Monitor Wall tokens
    public static final int MIDNIGHT_GROUND = 0xFF0D121D;
    public static final int SLATE_SURFACE   = 0xFF141B2B;
    public static final int SLATE_CONTROL   = 0xFF1B2438;
    public static final int SLATE_HOVER     = 0xFF212C44;
    public static final int RULE_HAIRLINE   = 0xFF253149;
    public static final int RULE_STRONG     = 0xFF334361;
    public static final int CHALK_INK       = 0xFFE8EDF6;
    public static final int COOL_MUTED      = 0xFF9AA8C2;
    public static final int COOL_DIM        = 0xFF7F8EA9;

    public static final int SIGNAL_COBALT   = 0xFF5590F5;
    public static final int COBALT_PRESSED  = 0xFF6DA1FA;
    public static final int COBALT_TINT     = 0x265590F5;
    public static final int SIGNAL_EMERALD  = 0xFF34CC96;
    public static final int EMERALD_INK     = 0xFF82E8C3;
    public static final int EMERALD_TINT    = 0x2434CC96;
    public static final int NIGHT_AMBER     = 0xFFEFB04B;
    public static final int AMBER_INK       = 0xFFF7D08A;
    public static final int AMBER_TINT      = 0x24EFB04B;
    public static final int FAULT_CORAL     = 0xFFEE6565;
    public static final int CORAL_INK       = 0xFFF8A0A0;
    public static final int CORAL_TINT      = 0x24EE6565;
    public static final int QUICK_SCRIM     = 0xF0141B2B;

    public static int dp(Context ctx, float dp) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, dp, ctx.getResources().getDisplayMetrics()));
    }

    public static GradientDrawable box(int fill, int stroke, int strokePx, float radiusPx) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fill);
        if (strokePx > 0) d.setStroke(strokePx, stroke);
        d.setCornerRadius(radiusPx);
        return d;
    }

    public static StateListDrawable primaryButtonBg(Context ctx) {
        float r = dp(ctx, 5);
        int sw = Math.max(1, dp(ctx, 1));
        StateListDrawable s = new StateListDrawable();
        s.addState(new int[]{-android.R.attr.state_enabled},
                box(SLATE_CONTROL, RULE_HAIRLINE, sw, r));
        s.addState(new int[]{android.R.attr.state_pressed},
                box(COBALT_PRESSED, COBALT_PRESSED, sw, r));
        s.addState(new int[]{android.R.attr.state_focused},
                box(SIGNAL_COBALT, CHALK_INK, sw * 2, r));
        s.addState(new int[]{},
                box(SIGNAL_COBALT, SIGNAL_COBALT, sw, r));
        return s;
    }

    public static StateListDrawable secondaryButtonBg(Context ctx) {
        float r = dp(ctx, 5);
        int sw = Math.max(1, dp(ctx, 1));
        StateListDrawable s = new StateListDrawable();
        s.addState(new int[]{-android.R.attr.state_enabled},
                box(MIDNIGHT_GROUND, RULE_HAIRLINE, sw, r));
        s.addState(new int[]{android.R.attr.state_pressed},
                box(SLATE_HOVER, RULE_STRONG, sw, r));
        s.addState(new int[]{android.R.attr.state_focused},
                box(SLATE_CONTROL, SIGNAL_COBALT, sw * 2, r));
        s.addState(new int[]{},
                box(SLATE_CONTROL, RULE_STRONG, sw, r));
        return s;
    }

    public static StateListDrawable dangerOutlineBg(Context ctx) {
        float r = dp(ctx, 5);
        int sw = Math.max(1, dp(ctx, 1));
        StateListDrawable s = new StateListDrawable();
        s.addState(new int[]{android.R.attr.state_pressed},
                box(CORAL_TINT, FAULT_CORAL, sw, r));
        s.addState(new int[]{android.R.attr.state_focused},
                box(CORAL_TINT, CHALK_INK, sw * 2, r));
        s.addState(new int[]{},
                box(SLATE_CONTROL, FAULT_CORAL, sw, r));
        return s;
    }

    public static GradientDrawable segmentBg(Context ctx, boolean selected) {
        float r = dp(ctx, 4);
        int sw = Math.max(1, dp(ctx, 1));
        if (selected) return box(COBALT_TINT, SIGNAL_COBALT, sw, r);
        return box(Color.TRANSPARENT, Color.TRANSPARENT, 0, r);
    }

    public static void styleMono(TextView tv) {
        tv.setTypeface(Typeface.MONOSPACE);
        tv.setFontFeatureSettings("tnum");
    }

    public static void stylePill(Context ctx, TextView tv, int bg, int border, int ink) {
        tv.setBackground(box(bg, border, Math.max(1, dp(ctx, 1)), dp(ctx, 4)));
        tv.setTextColor(ink);
        tv.setPadding(dp(ctx, 10), dp(ctx, 4), dp(ctx, 10), dp(ctx, 4));
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        tv.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
    }

    public static void setEnabledAlpha(View v, boolean enabled) {
        v.setEnabled(enabled);
        v.setAlpha(enabled ? 1.0f : 0.50f);
    }

    private Theme() {}
}
