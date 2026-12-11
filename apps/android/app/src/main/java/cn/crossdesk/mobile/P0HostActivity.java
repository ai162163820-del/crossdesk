package cn.crossdesk.mobile;

import android.app.Activity;
import android.content.Intent;
import android.media.projection.MediaProjectionManager;
import android.os.Bundle;
import android.util.Log;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

import org.json.JSONObject;

import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * 仅用于开发验收的入口：启动「Android 被控端」，让桌面端连上来并看到画面。
 *
 * <p>P1 会有正式的 HostCaptureService 界面入口；在那之前用 adb 触发：
 * {@code adb shell am start -n com.sixglive.desk/cn.crossdesk.mobile.P0HostActivity
 * --es id <本机ID>}。Release 包会直接 finish()，不会暴露该入口。
 */
public final class P0HostActivity extends Activity implements NativeHostSession.Listener {
    private static final String TAG = "P0Host";
    private static final int REQUEST_CAPTURE = 1001;

    // Native calls must stay on one thread; the encoder delivers from its own.
    private final ExecutorService send = Executors.newSingleThreadExecutor(runnable -> {
        Thread thread = new Thread(runnable, "CrossDesk HostSend");
        thread.setDaemon(true);
        return thread;
    });

    private volatile NativeHostSession session;
    private TextView status;
    private Button capture;
    private volatile int rotation;
    private int actionCount;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        if (!BuildConfig.DEBUG) {
            finish();
            return;
        }

        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        layout.setPadding(64, 160, 64, 64);
        status = new TextView(this);
        status.setTextSize(15);
        capture = new Button(this);
        capture.setText(L10n.tr("开始共享屏幕"));
        capture.setEnabled(false);
        capture.setOnClickListener(view -> {
            if (HostCaptureService.capturing()) HostCaptureService.stop(this);
            else requestCapture();
        });
        layout.addView(status);
        layout.addView(capture);
        setContentView(layout);

        String id = getIntent().getStringExtra("id");
        if (id == null || id.isEmpty()) {
            status.setText("missing --es id");
            return;
        }
        String host = getIntent().getStringExtra("server");
        if (host == null || host.isEmpty()) host = "desk.6glive.com";
        int port = getIntent().getIntExtra("port", 9099);
        String log = new java.io.File(getFilesDir(), "p0-host.log").getAbsolutePath();

        HostCaptureService.setSink(captureSink);
        // The native peer is created and started on the sender thread so every
        // MiniRTC call for this session happens on the same thread.
        final String serverName = host;
        final int serverPort = port;
        final String deviceId = id;
        final String logPath = log;
        send.execute(() -> {
            NativeHostSession created =
                    new NativeHostSession(serverName, serverPort, deviceId, logPath, this);
            session = created;
            final boolean started = created.valid() && created.start();
            Log.i(TAG, "start=" + started + " id=" + deviceId + " server="
                    + serverName + ":" + serverPort);
            runOnUiThread(() -> status.setText(
                    "host " + (started ? "started" : "failed") + ": " + deviceId
                            + "\nserver=" + serverName + ":" + serverPort));
        });
    }

    private void requestCapture() {
        MediaProjectionManager manager = getSystemService(MediaProjectionManager.class);
        if (manager == null) {
            show("屏幕共享不可用");
            return;
        }
        startActivityForResult(manager.createScreenCaptureIntent(), REQUEST_CAPTURE);
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != REQUEST_CAPTURE) return;
        if (result != RESULT_OK || data == null) {
            show("未授权屏幕共享");
            sendStatus(false, rotation);
            return;
        }
        HostCaptureService.setSink(captureSink);
        HostCaptureService.start(this, result, data);
    }

    private final HostCaptureService.Sink captureSink = new HostCaptureService.Sink() {
        @Override
        public void onFrame(byte[] data, long ptsUs, boolean keyFrame, int width, int height) {
            final NativeHostSession current = session;
            if (current == null) return;
            try {
                send.execute(() -> current.sendFrame(data, ptsUs, keyFrame, width, height));
            } catch (java.util.concurrent.RejectedExecutionException ignored) {
                // Activity is being destroyed; the remaining frames are moot.
            }
        }

        @Override
        public void onState(boolean capturing, int newRotation, String error) {
            rotation = newRotation;
            runOnUiThread(() -> {
                if (error != null) show("共享失败: " + error);
                else show(capturing ? "正在共享屏幕" : "已停止共享");
                capture.setEnabled(!capturing);
                capture.setText(L10n.tr(capturing ? "停止共享屏幕" : "开始共享屏幕"));
            });
            sendStatus(capturing, newRotation);
        }
    };

    private void sendStatus(boolean capturing, int rotationValue) {
        final NativeHostSession current = session;
        if (current == null) return;
        final int flag = capturing
                ? NativeHostSession.STATUS_SCREEN
                : NativeHostSession.STATUS_CONSENT_PENDING;
        send.execute(() -> current.sendStatus(flag, rotationValue, -1, false, capturing));
    }

    @Override
    public void signaling(int code) {
        show("signaling=" + code);
    }

    @Override
    public void connected(String remotePeerId) {
        final NativeHostSession current = session;
        if (current == null) return;
        send.execute(() -> {
            current.sendHostInfo(true, true, true, true);
            current.sendStatus(HostCaptureService.capturing()
                    ? NativeHostSession.STATUS_SCREEN
                    : NativeHostSession.STATUS_CONSENT_PENDING,
                    rotation, -1, false, HostCaptureService.capturing());
        });
        runOnUiThread(() -> {
            capture.setEnabled(true);
            show("connected: " + remotePeerId + "，点击开始共享");
        });
    }

    @Override
    public void disconnected() {
        runOnUiThread(() -> {
            capture.setEnabled(false);
            show("disconnected");
        });
    }

    @Override
    public void action(JSONObject message) {
        // Input actions arrive at pointer rate; only surface a sample so the
        // debug status view does not repaint on every mouse move.
        if ((++actionCount % 20) != 0) return;
        Log.i(TAG, "action: " + message);
        show("action: " + message);
    }

    private void show(String line) {
        Log.i(TAG, line);
        runOnUiThread(() -> status.setText(line));
    }

    @Override
    protected void onDestroy() {
        HostCaptureService.setSink(null);
        HostCaptureService.stop(this);
        final NativeHostSession current = session;
        session = null;
        send.execute(() -> {
            if (current != null) current.close();
        });
        send.shutdown();
        super.onDestroy();
    }
}
