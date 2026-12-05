package cn.crossdesk.mobile;

import android.os.Handler;
import android.os.Looper;
import org.json.JSONObject;

/**
 * Android host (controlled side) bridge. Capture and encoding live in
 * HostCaptureService; this class only owns the MiniRTC peer, the wire messages
 * and the encoded-frame submission path.
 *
 * <p>All methods must be called from one thread (the RTC executor): the native
 * peer is not safe to use concurrently and teardown races the callbacks.
 */
final class NativeHostSession implements AutoCloseable {
    static { System.loadLibrary("crossdesk_android"); }

    // Keep in sync with EventType in host_bridge.cpp.
    static final int EVENT_SIGNAL = 1;
    static final int EVENT_CONNECTION = 2;
    static final int EVENT_ACTION = 3;

    // Keep in sync with MobileStatusFlag in libs/wire/include/remote_action.h.
    static final int STATUS_SCREEN = 0;
    static final int STATUS_SCREEN_OFF = 1;
    static final int STATUS_KEYGUARD_LOCKED = 2;
    static final int STATUS_CONSENT_PENDING = 3;
    static final int STATUS_CONSENT_DENIED = 4;
    static final int STATUS_ERROR = 5;

    interface Listener {
        /** MiniRtcSignalStatus value; 4 is connected in the desktop mapping. */
        void signaling(int status);
        /** A controller finished ICE/SRTP and may now receive frames. */
        void connected(String remotePeerId);
        void disconnected();
        /** Validated RemoteAction JSON from the controller. */
        void action(JSONObject message);
    }

    private final Handler main = new Handler(Looper.getMainLooper());
    private final Listener listener;
    private volatile long handle;

    NativeHostSession(String server, int port, String login, String logPath,
                      Listener listener) {
        this.listener = listener;
        this.handle = nCreateHost(this, server, port, login, logPath);
    }

    boolean valid() { return handle != 0; }

    /** Logs in with the real device ID and registers the outgoing streams. */
    boolean start() {
        long current = handle;
        return current != 0 && nStart(current);
    }

    boolean sendHostInfo(boolean touch, boolean key, boolean nav, boolean rotation) {
        long current = handle;
        return current != 0 && nSendHostInfo(current, touch, key, nav, rotation);
    }

    boolean sendStatus(int flag, int rotation, int battery, boolean charging,
                       boolean projectionActive) {
        long current = handle;
        return current != 0 && nSendStatus(current, flag, rotation, battery,
                charging, projectionActive);
    }

    /** One Annex-B access unit produced by MediaCodec. */
    boolean sendFrame(byte[] data, long ptsUs, boolean keyframe, int width,
                      int height) {
        long current = handle;
        return current != 0 && nSendFrame(current, data, ptsUs, keyframe,
                width, height);
    }

    @Override
    public void close() {
        long current = handle;
        handle = 0;
        if (current != 0) nDestroy(current);
    }

    /** Called from MiniRTC threads; hop to the main looper before dispatching. */
    @SuppressWarnings("unused")
    private void onHostEvent(int type, byte[] payload) {
        if (payload == null) return;
        final String text = new String(payload, java.nio.charset.StandardCharsets.UTF_8);
        final JSONObject message;
        try {
            message = new JSONObject(text);
        } catch (org.json.JSONException ignored) {
            return;
        }
        main.post(() -> {
            switch (type) {
                case EVENT_SIGNAL:
                    listener.signaling(message.optInt("status", -1));
                    break;
                case EVENT_CONNECTION: {
                    final int status = message.optInt("status", -1);
                    final String remote = message.optString("remote", "");
                    if (status == 4 && !remote.isEmpty()) listener.connected(remote);
                    else listener.disconnected();
                    break;
                }
                case EVENT_ACTION:
                    listener.action(message);
                    break;
                default:
                    break;
            }
        });
    }

    private static native long nCreateHost(Object owner, String server, int port,
                                           String login, String logPath);
    private static native boolean nStart(long handle);
    private static native boolean nSendHostInfo(long handle, boolean touch,
                                                boolean key, boolean nav,
                                                boolean rotation);
    private static native boolean nSendStatus(long handle, int flag, int rotation,
                                              int battery, boolean charging,
                                              boolean projectionActive);
    private static native boolean nSendFrame(long handle, byte[] data, long ptsUs,
                                             boolean keyframe, int width,
                                             int height);
    private static native void nDestroy(long handle);
}
