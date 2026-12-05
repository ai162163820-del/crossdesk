package cn.crossdesk.mobile;

import android.app.Activity;
import android.os.Bundle;
import android.util.Log;
import android.widget.TextView;

import org.json.JSONObject;

/**
 * 仅用于开发验收的入口：启动「Android 被控端」P0 骨架，让桌面端连上来。
 *
 * <p>P1 会有正式的 HostCaptureService 与界面入口；在那之前用 adb 触发：
 * {@code adb shell am start -n com.sixglive.desk/cn.crossdesk.mobile.P0HostActivity
 * --es id <本机ID>}。Release 包会直接 finish()，不会暴露该入口。
 */
public final class P0HostActivity extends Activity implements NativeHostSession.Listener {
    private static final String TAG = "P0Host";

    private NativeHostSession session;
    private TextView status;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        if (!BuildConfig.DEBUG) {
            finish();
            return;
        }
        status = new TextView(this);
        status.setTextSize(15);
        status.setPadding(48, 160, 48, 48);
        setContentView(status);

        String id = getIntent().getStringExtra("id");
        if (id == null || id.isEmpty()) {
            status.setText("missing --es id");
            return;
        }
        String host = getIntent().getStringExtra("server");
        if (host == null || host.isEmpty()) host = "desk.6glive.com";
        int port = getIntent().getIntExtra("port", 9099);
        String log = new java.io.File(getFilesDir(), "p0-host.log").getAbsolutePath();

        session = new NativeHostSession(host, port, id, log, this);
        boolean started = session.valid() && session.start();
        status.setText("host " + (started ? "started" : "failed") + ": " + id
                + "\nserver=" + host + ":" + port);
        Log.i(TAG, "start=" + started + " id=" + id + " server=" + host + ":" + port);
    }

    @Override
    public void signaling(int code) {
        show("signaling=" + code);
    }

    @Override
    public void connected(String remotePeerId) {
        show("connected: " + remotePeerId);
    }

    @Override
    public void disconnected() {
        show("disconnected");
    }

    @Override
    public void action(JSONObject message) {
        show("action: " + message);
    }

    private void show(String line) {
        Log.i(TAG, line);
        runOnUiThread(() -> status.setText(line));
    }

    @Override
    protected void onDestroy() {
        if (session != null) {
            session.close();
            session = null;
        }
        super.onDestroy();
    }
}
