package cn.crossdesk.mobile;

import android.app.Activity;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.graphics.Point;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.projection.MediaProjection;
import android.media.projection.MediaProjectionManager;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.util.Log;
import android.view.Display;

/**
 * Foreground service that mirrors the screen into {@link ScreenEncoder} while
 * the phone acts as the controlled side.
 *
 * <p>Android only allows capture while a foreground service of type
 * {@code mediaProjection} is running, and the user must approve every session,
 * so this service is started from an activity with the consent result. The
 * notification is also the only place the user can confirm capture is active.
 */
public final class HostCaptureService extends Service {
    private static final String TAG = "CrossDeskHostCapture";
    private static final String ACTION_START = "cn.crossdesk.mobile.HOST_CAPTURE_START";
    private static final String ACTION_STOP = "cn.crossdesk.mobile.HOST_CAPTURE_STOP";
    private static final String EXTRA_RESULT_CODE = "result_code";
    private static final String EXTRA_RESULT_DATA = "result_data";
    private static final String CHANNEL = "crossdesk-host-capture";
    private static final int NOTIFICATION = 0x484f5354;

    /** Receives encoded frames and capture state changes. */
    interface Sink {
        void onFrame(byte[] data, long ptsUs, boolean keyFrame, int width, int height);
        void onState(boolean capturing, int rotation, String error);
    }

    // P1 will hand this to the host session manager instead of an activity.
    private static volatile Sink sink;
    private static volatile boolean hostCapturing;

    private final Handler main = new Handler(Looper.getMainLooper());
    private final DisplayManager.DisplayListener displayListener =
            new DisplayManager.DisplayListener() {
                @Override public void onDisplayAdded(int displayId) {}
                @Override public void onDisplayRemoved(int displayId) {}
                @Override public void onDisplayChanged(int displayId) {
                    if (displayId == Display.DEFAULT_DISPLAY) main.post(checkDisplaySize);
                }
            };

    private MediaProjection projection;
    private VirtualDisplay virtualDisplay;
    private ScreenEncoder encoder;
    private DisplayManager displayManager;
    private int width;
    private int height;
    private int densityDpi;

    static void setSink(Sink value) {
        sink = value;
    }

    static boolean capturing() {
        return hostCapturing;
    }

    /** Starts capture with the consent result from createScreenCaptureIntent(). */
    static void start(Context context, int resultCode, Intent data) {
        Intent intent = new Intent(context, HostCaptureService.class)
                .setAction(ACTION_START)
                .putExtra(EXTRA_RESULT_CODE, resultCode)
                .putExtra(EXTRA_RESULT_DATA, data);
        try {
            context.startForegroundService(intent);
        } catch (RuntimeException error) {
            Log.w(TAG, "could not start capture service", error);
            Sink current = sink;
            if (current != null) current.onState(false, 0, "start");
        }
    }

    static void stop(Context context) {
        context.stopService(new Intent(context, HostCaptureService.class));
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public void onCreate() {
        super.onCreate();
        displayManager = getSystemService(DisplayManager.class);
        if (displayManager != null) {
            displayManager.registerDisplayListener(displayListener, main);
        }
        getSystemService(NotificationManager.class).createNotificationChannel(
                new NotificationChannel(CHANNEL, L10n.tr("屏幕共享"),
                        NotificationManager.IMPORTANCE_LOW));
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent == null) return START_NOT_STICKY;
        if (ACTION_STOP.equals(intent.getAction())) {
            stopSelf();
            return START_NOT_STICKY;
        }
        if (projection != null) return START_NOT_STICKY;

        // Android 14+ requires the foreground service to be running with the
        // mediaProjection type before the projection is created.
        try {
            startForegroundCompat();
        } catch (RuntimeException error) {
            Log.w(TAG, "foreground promotion failed", error);
            fail("foreground");
            return START_NOT_STICKY;
        }

        int resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED);
        Intent data = resultData(intent);
        if (resultCode != Activity.RESULT_OK || data == null) {
            fail("consent");
            return START_NOT_STICKY;
        }
        MediaProjectionManager manager = getSystemService(MediaProjectionManager.class);
        if (manager == null) {
            fail("unsupported");
            return START_NOT_STICKY;
        }
        try {
            projection = manager.getMediaProjection(resultCode, data);
        } catch (RuntimeException error) {
            Log.w(TAG, "projection rejected", error);
            projection = null;
        }
        if (projection == null) {
            fail("projection");
            return START_NOT_STICKY;
        }
        projection.registerCallback(projectionCallback, main);
        startCapture();
        return START_NOT_STICKY;
    }

    @Override
    public void onDestroy() {
        if (displayManager != null) {
            try {
                displayManager.unregisterDisplayListener(displayListener);
            } catch (RuntimeException ignored) {
            }
        }
        teardownCapture();
        MediaProjection current = projection;
        projection = null;
        if (current != null) {
            try {
                current.unregisterCallback(projectionCallback);
            } catch (RuntimeException ignored) {
            }
            try {
                current.stop();
            } catch (RuntimeException error) {
                Log.w(TAG, "projection stop failed", error);
            }
        }
        hostCapturing = false;
        notifyState(0, null);
        super.onDestroy();
    }

    private static Intent resultData(Intent intent) {
        if (Build.VERSION.SDK_INT >= 33) {
            return intent.getParcelableExtra(EXTRA_RESULT_DATA, Intent.class);
        }
        return intent.getParcelableExtra(EXTRA_RESULT_DATA);
    }

    private void startForegroundCompat() {
        Notification notification = notification();
        if (Build.VERSION.SDK_INT >= 29) {
            startForeground(NOTIFICATION, notification,
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION);
        } else {
            startForeground(NOTIFICATION, notification);
        }
    }

    private void startCapture() {
        if (displayManager == null) {
            fail("display");
            return;
        }
        Display display = displayManager.getDisplay(Display.DEFAULT_DISPLAY);
        if (display == null) {
            fail("display");
            return;
        }
        Point size = new Point();
        display.getRealSize(size);
        densityDpi = getResources().getDisplayMetrics().densityDpi;
        width = size.x;
        height = size.y;
        encoder = new ScreenEncoder(width, height, encoderSink);
        if (!encoder.start()) {
            encoder = null;
            fail("encoder");
            return;
        }
        virtualDisplay = projection.createVirtualDisplay("CrossDeskHost", width,
                height, densityDpi, DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
                encoder.surface(), null, main);
        if (virtualDisplay == null) {
            teardownCapture();
            fail("virtual_display");
            return;
        }
        hostCapturing = true;
        Log.i(TAG, "capture started " + width + "x" + height + " dpi=" + densityDpi);
        notifyState(display.getRotation(), null);
    }

    private void teardownCapture() {
        hostCapturing = false;
        VirtualDisplay display = virtualDisplay;
        virtualDisplay = null;
        if (display != null) {
            try {
                display.release();
            } catch (RuntimeException error) {
                Log.w(TAG, "virtual display release failed", error);
            }
        }
        ScreenEncoder current = encoder;
        encoder = null;
        if (current != null) current.stop();
    }

    /**
     * Rotation and multi-window resizes change the mirrored size; the encoder
     * surface has a fixed geometry, so both sides are rebuilt and the desktop
     * receives a fresh SPS/PPS with the next key frame.
     */
    private final Runnable checkDisplaySize = () -> {
        if (projection == null || encoder == null || displayManager == null) return;
        Display display = displayManager.getDisplay(Display.DEFAULT_DISPLAY);
        if (display == null) return;
        Point size = new Point();
        display.getRealSize(size);
        if (size.x == width && size.y == height) return;
        Log.i(TAG, "display resized " + width + "x" + height + " -> "
                + size.x + "x" + size.y);
        teardownCapture();
        startCapture();
    };

    private final MediaProjection.Callback projectionCallback =
            new MediaProjection.Callback() {
                @Override
                public void onStop() {
                    Log.i(TAG, "projection stopped by the system or the user");
                    teardownCapture();
                    notifyState(0, "projection");
                    stopSelf();
                }
            };

    private final ScreenEncoder.Sink encoderSink = new ScreenEncoder.Sink() {
        @Override
        public void onFrame(byte[] data, long ptsUs, boolean keyFrame, int w, int h) {
            Sink current = sink;
            if (current != null) current.onFrame(data, ptsUs, keyFrame, w, h);
        }

        @Override
        public void onError(String message) {
            Log.w(TAG, "encoder failure: " + message);
            teardownCapture();
            notifyState(0, message);
            stopSelf();
        }
    };

    private void notifyState(int rotation, String error) {
        Sink current = sink;
        if (current != null) current.onState(hostCapturing, rotation, error);
    }

    private void fail(String reason) {
        Log.w(TAG, "capture unavailable: " + reason);
        notifyState(0, reason);
        hostCapturing = false;
        stopSelf();
    }

    private Notification notification() {
        PendingIntent open = PendingIntent.getActivity(this, 0,
                new Intent(this, MainActivity.class).addFlags(
                        Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP),
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        PendingIntent stop = PendingIntent.getService(this, 1,
                new Intent(this, HostCaptureService.class).setAction(ACTION_STOP),
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        return new Notification.Builder(this, CHANNEL)
                .setSmallIcon(R.drawable.ic_remote_session)
                .setContentTitle(L10n.tr("CrossDesk 正在共享屏幕"))
                .setContentText(L10n.tr("桌面端可以看到并操作这台设备"))
                .setContentIntent(open).setOngoing(true).setOnlyAlertOnce(true)
                .setShowWhen(false).setCategory(Notification.CATEGORY_SERVICE)
                .setVisibility(Notification.VISIBILITY_PRIVATE)
                .addAction(new Notification.Action.Builder(null, L10n.tr("停止共享"), stop).build())
                .build();
    }
}
