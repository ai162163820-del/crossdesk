package cn.crossdesk.mobile;

import android.content.SharedPreferences;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.net.URLEncoder;
import java.nio.charset.StandardCharsets;

/**
 * 会员门户的极简 HTTP 客户端：邮箱登录、拉取额度与消息、兑换卡密。
 *
 * <p>门户用的是会话 Cookie（不是 token），所以这里把 {@code Set-Cookie} 存进
 * SharedPreferences，后续请求带上。所有方法都在后台线程执行，回调切回主线程。
 */
final class AccountClient {
    interface Callback<T> { void onResult(T result, String error); }

    private final SharedPreferences preferences;
    private final String host;
    private final int port;

    AccountClient(SharedPreferences preferences, String host, int port) {
        this.preferences = preferences;
        this.host = host;
        this.port = port;
    }

    String email() { return preferences.getString("account_email", ""); }
    boolean signedIn() { return !preferences.getString("account_cookie", "").isEmpty(); }

    void signOut() {
        preferences.edit().remove("account_cookie").remove("account_email").apply();
    }

    /** 门户跑在 443（HTTPS），和信令端口（默认 9099）不是同一个服务。 */
    private String baseUrl() {
        int portalPort = preferences.getInt("portal_port", 443);
        String hostPart = portalPort == 443 ? host : host + ":" + portalPort;
        return "https://" + hostPart;
    }

    private void run(Callback<String> callback, Request request) {
        Thread worker = new Thread(() -> {
            String result = null;
            String error = null;
            try {
                result = request.execute();
            } catch (Exception failure) {
                error = failure.getMessage() == null ? "网络错误" : failure.getMessage();
            }
            final String fResult = result;
            final String fError = error;
            new android.os.Handler(android.os.Looper.getMainLooper())
                    .post(() -> callback.onResult(fResult, fError));
        }, "6glive-account");
        worker.setDaemon(true);
        worker.start();
    }

    interface Request { String execute() throws Exception; }

    private HttpURLConnection open(String path, String method) throws Exception {
        HttpURLConnection connection = (HttpURLConnection) new URL(baseUrl() + path).openConnection();
        connection.setRequestMethod(method);
        connection.setConnectTimeout(8000);
        connection.setReadTimeout(12000);
        connection.setUseCaches(false);
        connection.setInstanceFollowRedirects(false);
        String cookie = preferences.getString("account_cookie", "");
        if (!cookie.isEmpty()) connection.setRequestProperty("Cookie", cookie);
        return connection;
    }

    private static String readAll(InputStream input) throws Exception {
        if (input == null) return "";
        try (BufferedReader reader = new BufferedReader(new InputStreamReader(input, StandardCharsets.UTF_8))) {
            StringBuilder text = new StringBuilder();
            String line;
            while ((line = reader.readLine()) != null) text.append(line).append('\n');
            return text.toString();
        }
    }

    /** 门户的会话 Cookie 名是 portal_session；这里按 name=value 原样保存。 */
    private void rememberCookie(HttpURLConnection connection) {
        String raw = connection.getHeaderField("Set-Cookie");
        if (raw == null || raw.isEmpty()) return;
        String cookie = raw.split(";", 2)[0].trim();
        if (cookie.contains("=") && !cookie.startsWith("=")) {
            preferences.edit().putString("account_cookie", cookie).apply();
        }
    }

    /** 邮箱登录：成功返回账号邮箱，失败返回错误信息。 */
    void login(String email, String password, Callback<String> callback) {
        run(callback, () -> {
            HttpURLConnection connection = open("/login", "POST");
            connection.setDoOutput(true);
            connection.setRequestProperty("Content-Type", "application/x-www-form-urlencoded");
            String body = "email=" + URLEncoder.encode(email, "UTF-8")
                    + "&password=" + URLEncoder.encode(password, "UTF-8");
            try (OutputStream output = connection.getOutputStream()) {
                output.write(body.getBytes(StandardCharsets.UTF_8));
            }
            int code = connection.getResponseCode();
            rememberCookie(connection);
            if (code == 303 || code == 302 || code == 200 || code == 204) {
                if (!signedIn()) throw new IllegalStateException("邮箱或密码不正确");
                preferences.edit().putString("account_email", email).apply();
                return email;
            }
            throw new IllegalStateException("登录失败（HTTP " + code + "）");
        });
    }

    /** 拉取额度与设备数量；返回 JSON 字符串。 */
    void summary(Callback<String> callback) {
        run(callback, () -> {
            HttpURLConnection connection = open("/api/account/devices", "GET");
            int code = connection.getResponseCode();
            if (code == 401) {
                signOut();
                throw new IllegalStateException("登录已过期，请重新登录");
            }
            if (code != 200) throw new IllegalStateException("读取账号失败（HTTP " + code + "）");
            return readAll(connection.getInputStream());
        });
    }

    /** 站内消息列表；返回 JSON 字符串。 */
    void messages(Callback<String> callback) {
        run(callback, () -> {
            HttpURLConnection connection = open("/api/account/messages", "GET");
            int code = connection.getResponseCode();
            if (code == 401) {
                signOut();
                throw new IllegalStateException("登录已过期，请重新登录");
            }
            if (code != 200) throw new IllegalStateException("读取消息失败（HTTP " + code + "）");
            return readAll(connection.getInputStream());
        });
    }

    /** 兑换卡密；服务端返回 303 跳转即成功。 */
    void redeem(String code, Callback<String> callback) {
        run(callback, () -> {
            HttpURLConnection connection = open("/redeem", "POST");
            connection.setDoOutput(true);
            connection.setRequestProperty("Content-Type", "application/x-www-form-urlencoded");
            String body = "code=" + URLEncoder.encode(code, "UTF-8");
            try (OutputStream output = connection.getOutputStream()) {
                output.write(body.getBytes(StandardCharsets.UTF_8));
            }
            int status = connection.getResponseCode();
            if (status == 303 || status == 302) return "兑换成功";
            if (status == 401) {
                signOut();
                throw new IllegalStateException("登录已过期，请重新登录");
            }
            throw new IllegalStateException("兑换失败（HTTP " + status + "）");
        });
    }

    /** 内部套餐值转中文显示。 */
    static String planLabel(String plan) {
        if ("team".equals(plan)) return "团队版";
        if ("pro".equals(plan)) return "专业版";
        if ("free".equals(plan)) return "免费版";
        return plan == null || plan.isEmpty() ? "免费版" : plan;
    }

    /** 时间戳（秒或毫秒）转 yyyy-MM-dd；非法值原样返回。 */
    static String formatDate(String raw) {
        try {
            long value = Long.parseLong(raw.trim());
            if (value > 100000000000L) value /= 1000;      // 毫秒
            if (value < 1000000000L) return raw;           // 不像时间戳
            java.text.SimpleDateFormat format =
                    new java.text.SimpleDateFormat("yyyy-MM-dd", java.util.Locale.CHINA);
            return format.format(new java.util.Date(value * 1000L));
        } catch (Exception ignored) {
            return raw;
        }
    }

    /** 把指定消息标记为已读（空数组=全部已读）。 */
    void markRead(org.json.JSONArray ids, Callback<String> callback) {
        run(callback, () -> {
            HttpURLConnection connection = open("/api/account/messages/read", "POST");
            connection.setDoOutput(true);
            connection.setRequestProperty("Content-Type", "application/json");
            org.json.JSONObject body = new org.json.JSONObject();
            body.put("ids", ids == null ? new org.json.JSONArray() : ids);
            try (OutputStream output = connection.getOutputStream()) {
                output.write(body.toString().getBytes(StandardCharsets.UTF_8));
            }
            int status = connection.getResponseCode();
            if (status == 200 || status == 204 || status == 303) return "ok";
            if (status == 401) {
                signOut();
                throw new IllegalStateException("登录已过期，请重新登录");
            }
            throw new IllegalStateException("标记已读失败（HTTP " + status + "）");
        });
    }

    /** 记住当前套餐名，供设置页与首页展示。 */
    void rememberPlan(String label) {
        preferences.edit().putString("account_plan_label", label == null ? "" : label).apply();
    }

    String planLabel() { return preferences.getString("account_plan_label", ""); }

    /** 从 /api/account/devices 的返回里取出套餐、到期日与设备台数。 */
    static String[] planSummary(String json) {
        try {
            JSONObject root = new JSONObject(json);
            JSONObject account = root.optJSONObject("account");
            if (account == null) account = root;
            String plan = account.optString("plan", "");
            // 有些版本把额度放在 entitlement/window 里
            JSONObject window = root.optJSONObject("window");
            if (window == null) window = root.optJSONObject("entitlement");
            if (window != null && window.optString("plan", "").isEmpty() == false) {
                plan = window.optString("plan", plan);
            }
            String expires = account.optString("expires_at", "");
            if (expires.isEmpty() && window != null) expires = window.optString("expires_at", "");
            JSONArray devices = root.optJSONArray("devices");
            int count = devices == null ? 0 : devices.length();
            return new String[]{planLabel(plan), formatDate(expires), String.valueOf(count)};
        } catch (Exception ignored) {
            return new String[]{"免费版", "—", "0"};
        }
    }
}
