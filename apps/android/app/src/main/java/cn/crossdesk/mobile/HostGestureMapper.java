package cn.crossdesk.mobile;

import java.util.ArrayList;
import java.util.List;

/**
 * Turns the controller's normalized pointer stream into discrete Android
 * gestures.
 *
 * <p>Accessibility injection cannot stream a moving contact: {@code
 * dispatchGesture} takes one complete gesture per call. The mapper therefore
 * buffers the pointer path between press and release, then classifies it:
 * short and still becomes a tap, long and still a long press, anything that
 * moved becomes a swipe whose path is replayed as a single gesture. Dragging
 * consequently takes effect when the controller releases, not while it moves.
 *
 * <p>Deliberately free of Android types so the classification can be tested on
 * a plain JVM.
 */
final class HostGestureMapper {
    static final int KIND_NONE = 0;
    static final int KIND_TAP = 1;
    static final int KIND_LONG_PRESS = 2;
    static final int KIND_SWIPE = 3;

    /** Below this the controller meant a click, above it a drag. */
    static final long TAP_MAX_MS = 300;
    /** Held longer than this without moving: Android's own long-press window. */
    static final long HOLD_LONG_PRESS_MS = 550;
    static final long TAP_DURATION_MS = 60;
    static final long LONG_PRESS_DURATION_MS = 650;
    static final long SWIPE_MIN_MS = 80;
    static final long SWIPE_MAX_MS = 1500;
    static final long SCROLL_DURATION_MS = 140;

    static final class Gesture {
        final int kind;
        final float[] xs;
        final float[] ys;
        final long durationMs;

        private Gesture(int kind, float[] xs, float[] ys, long durationMs) {
            this.kind = kind;
            this.xs = xs;
            this.ys = ys;
            this.durationMs = durationMs;
        }

        boolean valid() {
            return kind != KIND_NONE && xs.length > 0 && xs.length == ys.length;
        }

        int points() {
            return xs.length;
        }
    }

    private static final Gesture NONE = new Gesture(KIND_NONE, new float[0], new float[0], 0);

    private final List<float[]> samples = new ArrayList<>();
    private int width = 1;
    private int height = 1;
    private float touchSlopPx = 16.0f;
    private boolean pressing;
    private long pressStartMs;
    private float startX;
    private float startY;
    private float lastX;
    private float lastY;
    private float maxDistancePx;

    void setViewport(int width, int height) {
        this.width = Math.max(1, width);
        this.height = Math.max(1, height);
    }

    void setTouchSlopPx(float slop) {
        this.touchSlopPx = Math.max(1.0f, slop);
    }

    boolean pressing() {
        return pressing;
    }

    /** Drops a half-finished press, for example when the controller disconnects. */
    void cancel() {
        pressing = false;
        samples.clear();
    }

    Gesture down(float nx, float ny, long nowMs) {
        cancel();
        pressing = true;
        pressStartMs = nowMs;
        startX = lastX = toX(nx);
        startY = lastY = toY(ny);
        maxDistancePx = 0.0f;
        samples.add(new float[]{startX, startY});
        return NONE;
    }

    /** Hover moves outside a press carry no touch meaning and are ignored. */
    Gesture move(float nx, float ny, long nowMs) {
        if (!pressing) return NONE;
        final float x = toX(nx);
        final float y = toY(ny);
        final float dx = x - lastX;
        final float dy = y - lastY;
        if (dx * dx + dy * dy < 1.0f) return NONE;
        lastX = x;
        lastY = y;
        samples.add(new float[]{x, y});
        final float fromStartX = x - startX;
        final float fromStartY = y - startY;
        maxDistancePx = Math.max(maxDistancePx,
                (float) Math.hypot(fromStartX, fromStartY));
        return NONE;
    }

    Gesture up(float nx, float ny, long nowMs) {
        if (!pressing) return NONE;
        pressing = false;
        final float x = toX(nx);
        final float y = toY(ny);
        if (x != lastX || y != lastY) {
            samples.add(new float[]{x, y});
            lastX = x;
            lastY = y;
        }
        final float fromStartX = x - startX;
        final float fromStartY = y - startY;
        maxDistancePx = Math.max(maxDistancePx,
                (float) Math.hypot(fromStartX, fromStartY));
        final long elapsed = Math.max(0, nowMs - pressStartMs);

        if (maxDistancePx >= touchSlopPx) {
            return build(KIND_SWIPE, clamp(elapsed, SWIPE_MIN_MS, SWIPE_MAX_MS));
        }
        if (elapsed >= HOLD_LONG_PRESS_MS) {
            return longPressAt(startX, startY);
        }
        if (elapsed <= TAP_MAX_MS) {
            return build(KIND_TAP, TAP_DURATION_MS);
        }
        // Held between the tap and long-press windows: still a deliberate press.
        return longPressAt(startX, startY);
    }

    /** Right click has no direct Android equivalent; use the context-menu gesture. */
    Gesture longPress(float nx, float ny) {
        return longPressAt(toX(nx), toY(ny));
    }

    /**
     * Wheel input becomes one vertical swipe. A positive delta means "scroll
     * content up", so the finger travels upward.
     */
    Gesture scroll(int amount, float nx, float ny) {
        if (amount == 0) return NONE;
        final float x = toX(nx);
        final float y = toY(ny);
        final float distance = Math.min(420.0f,
                Math.max(96.0f, Math.abs(amount) * 48.0f));
        final float endY = clamp(amount > 0 ? y - distance : y + distance,
                0.0f, height - 1.0f);
        if (Math.abs(endY - y) < 24.0f) return NONE;
        return new Gesture(KIND_SWIPE, new float[]{x, x},
                new float[]{y, endY}, SCROLL_DURATION_MS);
    }

    private Gesture longPressAt(float x, float y) {
        return new Gesture(KIND_LONG_PRESS, new float[]{x}, new float[]{y},
                LONG_PRESS_DURATION_MS);
    }

    private Gesture build(int kind, long durationMs) {
        final int count = samples.size();
        final float[] xs = new float[count];
        final float[] ys = new float[count];
        for (int index = 0; index < count; ++index) {
            xs[index] = samples.get(index)[0];
            ys[index] = samples.get(index)[1];
        }
        return new Gesture(kind, xs, ys, durationMs);
    }

    private float toX(float normalized) {
        return clamp(normalized, 0.0f, 1.0f) * (width - 1);
    }

    private float toY(float normalized) {
        return clamp(normalized, 0.0f, 1.0f) * (height - 1);
    }

    private static long clamp(long value, long min, long max) {
        return Math.max(min, Math.min(max, value));
    }

    private static float clamp(float value, float min, float max) {
        return Math.max(min, Math.min(max, value));
    }
}
