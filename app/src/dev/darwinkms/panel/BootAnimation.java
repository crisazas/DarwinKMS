// SPDX-License-Identifier: GPL-3.0-or-later

package dev.darwinkms.panel;

import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;

/**
 * Original DarwinKMS boot splash animation: a minimal display frame with layered KMS
 * composition planes sliding into place, followed by a subtle scanline pulse while the
 * guest system finishes starting.
 */
final class BootAnimation {
    /** Seconds after which the intro settles into its idle scanline pulse. */
    static final float INTRO = 2.0f;
    /** Coordinate box matching PanelView's splash layout metrics. */
    static final float WIDTH = 232, TOP = -100, BOTTOM = 100;

    private static final int BEZEL_FILL = 0xFF111827;
    private static final int CYAN = 0xFF38BDF8;
    private static final int PLANE_BACK = 0xFF1E3A5F;
    private static final int PLANE_FRONT = 0xFF0EA5E9;
    private static final int SCANLINE = 0xFFE0F2FE;

    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint stroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF rect = new RectF();

    BootAnimation() {
        fill.setStyle(Paint.Style.FILL);
        stroke.setStyle(Paint.Style.STROKE);
        stroke.setStrokeCap(Paint.Cap.ROUND);
        stroke.setStrokeJoin(Paint.Join.ROUND);
    }

    private static float clamp01(float v) {
        return Math.max(0f, Math.min(1f, v));
    }

    private static float easeOut(float v) {
        float u = 1f - clamp01(v);
        return 1f - u * u * u;
    }

    void draw(Canvas c, float cx, float cy, float unit, float t) {
        c.save();
        c.translate(cx, cy);
        c.scale(unit, unit);

        float frameIn = easeOut(t / 0.55f);
        float plane1In = easeOut((t - 0.35f) / 0.55f);
        float plane2In = easeOut((t - 0.65f) / 0.60f);
        float pulse = t > INTRO ? 0.5f + 0.5f * (float) Math.sin((t - INTRO) * 2.4f) : easeOut((t - 1.15f) / 0.55f);

        // Outer display bezel
        int frameAlpha = Math.round(255 * frameIn);
        rect.set(-96f, -72f, 96f, 52f);
        fill.setColor(BEZEL_FILL);
        fill.setAlpha(frameAlpha);
        c.drawRoundRect(rect, 18f, 18f, fill);

        stroke.setColor(CYAN);
        stroke.setStrokeWidth(7.5f);
        stroke.setAlpha(frameAlpha);
        c.drawRoundRect(rect, 18f, 18f, stroke);

        // Back KMS plane sliding in from left
        if (plane1In > 0f) {
            float dx = -24f * (1f - plane1In);
            rect.set(-76f + dx, -50f, 34f + dx, 22f);
            fill.setColor(PLANE_BACK);
            fill.setAlpha(Math.round(255 * plane1In));
            c.drawRoundRect(rect, 9f, 9f, fill);
        }

        // Front KMS plane sliding in from right
        if (plane2In > 0f) {
            float dx = 24f * (1f - plane2In);
            rect.set(-34f + dx, -30f, 76f + dx, 36f);
            fill.setColor(PLANE_FRONT);
            fill.setAlpha(Math.round(255 * plane2In));
            c.drawRoundRect(rect, 9f, 9f, fill);
        }

        // Scanline sweep / idle glow
        if (pulse > 0f) {
            float sweepY = t > INTRO
                    ? -12f + 30f * (0.5f + 0.5f * (float) Math.sin((t - INTRO) * 1.8f))
                    : 3f;
            stroke.setColor(SCANLINE);
            stroke.setStrokeWidth(6f);
            stroke.setAlpha(Math.round(160 + 95 * pulse));
            c.drawLine(-18f, sweepY, 60f, sweepY, stroke);
        }

        // Minimal display stand
        stroke.setColor(CYAN);
        stroke.setStrokeWidth(7.5f);
        stroke.setAlpha(frameAlpha);
        c.drawLine(-34f, 74f, 34f, 74f, stroke);

        c.restore();
    }
}
