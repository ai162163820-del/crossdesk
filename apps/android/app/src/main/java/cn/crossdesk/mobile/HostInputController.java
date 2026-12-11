package cn.crossdesk.mobile;

import android.os.SystemClock;
import android.util.Log;

import org.json.JSONObject;

/**
 * Routes validated controller messages to the gesture mapper and the
 * accessibility service.
 *
 * <p>Messages arrive on the main thread from {@link NativeHostSession}. Pointer
 * messages are the same {@code mouse} actions the desktop controller already
 * sends; {@code mobile_command} carries the navigation buttons.
 */
final class HostInputController {
    interface Listener {
        /** Accessibility was turned off or revoked; the session is view-only. */
        void onInputUnavailable();

        /** The requested navigation command has no host-side implementation. */
        void onCommandRejected(int command);
    }

    // Keep in sync with ControlType in libs/wire/include/remote_action.h.
    private static final int TYPE_MOUSE = 0;
    private static final int TYPE_MOBILE_COMMAND = 17;

    // Keep in sync with MouseFlag in remote_action.h.
    private static final int FLAG_MOVE = 0;
    private static final int FLAG_LEFT_DOWN = 1;
    private static final int FLAG_LEFT_UP = 2;
    private static final int FLAG_RIGHT_DOWN = 3;
    private static final int FLAG_RIGHT_UP = 4;
    private static final int FLAG_WHEEL_VERTICAL = 7;

    private static final String TAG = "CrossDeskHostInputCtl";

    private final HostGestureMapper mapper = new HostGestureMapper();
    private Listener listener;
    private boolean reportedUnavailable;

    void setListener(Listener value) {
        listener = value;
    }

    void setViewport(int width, int height) {
        mapper.setViewport(width, height);
    }

    void setTouchSlopPx(float slopPx) {
        mapper.setTouchSlopPx(slopPx);
    }

    /** Called when the controller disconnects or capture stops. */
    void reset() {
        mapper.cancel();
        reportedUnavailable = false;
    }

    void handle(JSONObject message) {
        if (message == null) return;
        final int type = message.optInt("type", -1);
        final HostInputService service = HostInputService.instance();
        if (service == null) {
            // Keep the session usable for viewing, but tell the controller once.
            if (!reportedUnavailable) {
                reportedUnavailable = true;
                Log.w(TAG, "accessibility unavailable; pointer input dropped");
                Listener current = listener;
                if (current != null) current.onInputUnavailable();
            }
            return;
        }
        reportedUnavailable = false;
        if (type == TYPE_MOUSE) {
            handleMouse(service, message.optJSONObject("mouse"));
        } else if (type == TYPE_MOBILE_COMMAND) {
            handleCommand(service, message.optJSONObject("mobile_command"));
        }
    }

    private void handleMouse(HostInputService service, JSONObject mouse) {
        if (mouse == null) return;
        final float x = (float) mouse.optDouble("x", -1.0);
        final float y = (float) mouse.optDouble("y", -1.0);
        if (!(x >= 0.0f && x <= 1.0f && y >= 0.0f && y <= 1.0f)) return;
        final int flag = mouse.optInt("flag", -1);
        final long now = SystemClock.uptimeMillis();
        switch (flag) {
            case FLAG_MOVE:
                mapper.move(x, y, now);
                break;
            case FLAG_LEFT_DOWN:
                mapper.down(x, y, now);
                break;
            case FLAG_LEFT_UP:
                dispatch(service, mapper.up(x, y, now));
                break;
            case FLAG_RIGHT_DOWN:
                // Released on right-up so the press has a position.
                break;
            case FLAG_RIGHT_UP:
                dispatch(service, mapper.longPress(x, y));
                break;
            case FLAG_WHEEL_VERTICAL:
                dispatch(service, mapper.scroll(mouse.optInt("s", 0), x, y));
                break;
            default:
                // Middle button and horizontal wheel have no touch equivalent.
                break;
        }
    }

    private void handleCommand(HostInputService service, JSONObject command) {
        if (command == null) return;
        final int flag = command.optInt("command", -1);
        if (!service.perform(flag)) {
            Listener current = listener;
            if (current != null) current.onCommandRejected(flag);
        }
    }

    private void dispatch(HostInputService service, HostGestureMapper.Gesture gesture) {
        if (gesture == null || !gesture.valid()) return;
        if (!service.dispatch(gesture)) {
            Log.w(TAG, "gesture dispatch rejected, kind=" + gesture.kind);
        }
    }
}
