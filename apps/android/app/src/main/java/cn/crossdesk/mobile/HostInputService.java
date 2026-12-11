package cn.crossdesk.mobile;

import android.accessibilityservice.AccessibilityService;
import android.accessibilityservice.GestureDescription;
import android.content.Intent;
import android.graphics.Path;
import android.util.Log;
import android.view.accessibility.AccessibilityEvent;

/**
 * Accessibility service that injects the controller's touch and system-navigation
 * actions into this device.
 *
 * <p>It requests only the gesture capability: no window content, no text
 * reading. The instance is system-managed, so availability is tracked through
 * connect/unbind and surfaced to the host session, which reports a read-only
 * session when the user turns the switch off.
 */
public final class HostInputService extends AccessibilityService {
    interface Listener {
        void onInputAvailabilityChanged(boolean available);
    }

    private static final String TAG = "CrossDeskHostInput";

    private static volatile HostInputService instance;
    private static volatile Listener listener;

    static boolean available() {
        return instance != null;
    }

    static HostInputService instance() {
        return instance;
    }

    static void setListener(Listener value) {
        listener = value;
        if (value != null) value.onInputAvailabilityChanged(available());
    }

    @Override
    protected void onServiceConnected() {
        super.onServiceConnected();
        instance = this;
        Log.i(TAG, "accessibility service connected");
        notifyAvailability();
    }

    @Override
    public void onAccessibilityEvent(AccessibilityEvent event) {
        // Injection only; window events are not observed.
    }

    @Override
    public void onInterrupt() {
    }

    @Override
    public boolean onUnbind(Intent intent) {
        instance = null;
        notifyAvailability();
        return super.onUnbind(intent);
    }

    @Override
    public void onDestroy() {
        instance = null;
        notifyAvailability();
        super.onDestroy();
    }

    private static void notifyAvailability() {
        Listener current = listener;
        if (current != null) current.onInputAvailabilityChanged(available());
    }

    /** Dispatches one synthesized gesture; false when the system refused it. */
    boolean dispatch(HostGestureMapper.Gesture gesture) {
        if (gesture == null || !gesture.valid()) return false;
        Path path = new Path();
        path.moveTo(gesture.xs[0], gesture.ys[0]);
        if (gesture.xs.length == 1) {
            // A zero-length path can be dropped; nudge it by a subpixel.
            path.lineTo(gesture.xs[0] + 0.5f, gesture.ys[0] + 0.5f);
        } else {
            for (int index = 1; index < gesture.xs.length; ++index) {
                path.lineTo(gesture.xs[index], gesture.ys[index]);
            }
        }
        GestureDescription description = new GestureDescription.Builder()
                .addStroke(new GestureDescription.StrokeDescription(
                        path, 0, Math.max(1, gesture.durationMs)))
                .build();
        return dispatchGesture(description, null, null);
    }

    /**
     * Runs one navigation command (MobileCommandFlag). Commands without a
     * global-action equivalent are reported as rejected, not silently dropped.
     */
    boolean perform(int command) {
        switch (command) {
            case 0:  // back
                return performGlobalAction(GLOBAL_ACTION_BACK);
            case 1:  // home
                return performGlobalAction(GLOBAL_ACTION_HOME);
            case 2:  // recents
                return performGlobalAction(GLOBAL_ACTION_RECENTS);
            case 3:  // notifications
                return performGlobalAction(GLOBAL_ACTION_NOTIFICATIONS);
            default:
                Log.i(TAG, "no global action for command " + command);
                return false;
        }
    }
}
