#include <jni.h>
#include <display_stream_id.h>
#include <minirtc.h>
#include <nlohmann/json.hpp>
#include <remote_action.h>
#include <stream_names.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

// Android host bridge: the phone is the controlled side. Capture and encoding
// stay in Java (MediaProjection + MediaCodec); this file only owns the MiniRTC
// peer, the wire messages and the encoded-frame submission path.

namespace {

using namespace crossdesk;
using nlohmann::json;

JavaVM* vm = nullptr;

struct Environment {
  JNIEnv* env = nullptr;
  bool attached = false;
  Environment() {
    if (!vm) return;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
      attached = vm->AttachCurrentThread(&env, nullptr) == JNI_OK;
    }
  }
  ~Environment() {
    if (attached) vm->DetachCurrentThread();
  }
};

std::string String(JNIEnv* env, jstring value) {
  if (!value) return {};
  const char* bytes = env->GetStringUTFChars(value, nullptr);
  std::string result = bytes ? bytes : "";
  if (bytes) env->ReleaseStringUTFChars(value, bytes);
  return result;
}

// Delivered to NativeHostSession.onHostEvent. Payload is UTF-8 JSON.
enum EventType {
  kEventSignal = 1,      // {"status": int}
  kEventConnection = 2,  // {"status": int, "remote": string}
  kEventAction = 3,      // RemoteAction JSON, already validated
};

struct HostSession {
  jobject owner = nullptr;
  jmethodID event_method = nullptr;
  MiniRtcPeerPtr* peer = nullptr;
  std::string host, log_path, login;
  int port = 0;
  std::atomic<bool> stopping{false};
  std::atomic<bool> connected{false};

  // Serializes frame/status submission against teardown and guards the peer ID
  // written by the connection callback.
  std::mutex peer_mutex;
  std::string remote_peer;

  static std::string VideoStream() { return MakeDisplayStreamId(0); }

  void Event(int type, const json& payload) {
    if (stopping) return;
    const std::string text =
        payload.dump(-1, ' ', false, json::error_handler_t::replace);
    if (text.size() > 1024 * 1024) return;
    Environment scope;
    if (!scope.env || !owner) return;
    jbyteArray bytes = scope.env->NewByteArray(static_cast<jsize>(text.size()));
    if (!bytes) return;
    scope.env->SetByteArrayRegion(bytes, 0, static_cast<jsize>(text.size()),
                                  reinterpret_cast<const jbyte*>(text.data()));
    scope.env->CallVoidMethod(owner, event_method, type, bytes);
    scope.env->DeleteLocalRef(bytes);
    if (scope.env->ExceptionCheck()) scope.env->ExceptionClear();
  }

  // Sends one application message on the reliable control stream.
  bool SendControl(const RemoteAction& action) {
    const std::string message = action.to_json();
    if (message.empty()) return false;
    std::lock_guard<std::mutex> lock(peer_mutex);
    if (stopping || !peer || remote_peer.empty()) return false;
    return MiniRtcSendReliableDataFrameToPeer(
               peer, message.data(), message.size(), kControlStream,
               remote_peer.data(), remote_peer.size()) == 0;
  }

  bool SendHostInfo(bool touch, bool key, bool nav, bool rotation) {
    RemoteAction action = MakeHostInformation("CrossDesk Android", {}, false, {},
                                              HostPlatform::Android);
    action.i.supports_touch_injection = touch;
    action.i.supports_key_injection = key;
    action.i.supports_system_nav = nav;
    action.i.supports_rotation_hint = rotation;
    const bool sent = SendControl(action);
    FreeRemoteAction(action);
    return sent;
  }

  bool SendStatus(MobileStatusFlag flag, int rotation, int battery,
                  bool charging, bool projection_active) {
    RemoteAction action{};
    action.type = ControlType::mobile_status;
    action.ms.flag = flag;
    action.ms.rotation = rotation;
    action.ms.battery = battery;
    action.ms.charging = charging;
    action.ms.projection_active = projection_active;
    return SendControl(action);
  }

  bool SendFrame(const uint8_t* data, size_t size, int64_t pts_us,
                 bool keyframe, uint32_t width, uint32_t height) {
    std::lock_guard<std::mutex> lock(peer_mutex);
    if (stopping || !peer || remote_peer.empty()) return false;
    return MiniRtcSendEncodedVideoFrameToPeer(
               peer, data, size, pts_us, keyframe, width, height,
               VideoStream().c_str(), remote_peer.data(),
               remote_peer.size()) == 0;
  }
};

void Signal(MiniRtcSignalStatus status, const char*, size_t, void* user) {
  auto* session = static_cast<HostSession*>(user);
  if (!session) return;
  session->Event(kEventSignal, json{{"status", int(status)}});
}

void Connection(MiniRtcConnectionStatus status, const char* remote_id,
                size_t remote_id_size, void* user) {
  auto* session = static_cast<HostSession*>(user);
  if (!session) return;
  const std::string remote =
      remote_id && remote_id_size ? std::string(remote_id, remote_id_size) : "";
  {
    std::lock_guard<std::mutex> lock(session->peer_mutex);
    session->remote_peer = remote;
  }
  session->connected =
      status == MiniRtcConnectionStatus::MiniRtcConnectionConnected;
  session->Event(kEventConnection,
                 json{{"status", int(status)}, {"remote", remote}});
}

void Data(const char* data, size_t size, const char* remote_id,
          size_t remote_id_size, const char* stream, size_t stream_size,
          void* user) {
  auto* session = static_cast<HostSession*>(user);
  if (!session || !data || !stream || size == 0 || session->stopping) return;
  {
    // Only the negotiated controller may drive input.
    std::lock_guard<std::mutex> lock(session->peer_mutex);
    if (!remote_id || remote_id_size == 0 ||
        session->remote_peer != std::string(remote_id, remote_id_size)) {
      return;
    }
  }
  // Accept only the streams the controller drives us on. Everything else
  // (clipboard, files) is handled by later phases.
  const bool control = stream_size == std::strlen(kControlStream) &&
                       std::memcmp(stream, kControlStream, stream_size) == 0;
  const bool mouse = stream_size == std::strlen(kMouseStream) &&
                     std::memcmp(stream, kMouseStream, stream_size) == 0;
  const bool keyboard = stream_size == std::strlen(kKeyboardStream) &&
                        std::memcmp(stream, kKeyboardStream, stream_size) == 0;
  if (!control && !mouse && !keyboard) return;
  // Parse with the shared wire code so malformed or unknown frames never reach
  // the Java injection layer.
  RemoteAction action{};
  const bool parsed = action.from_json(std::string(data, size));
  const std::string message = parsed ? action.to_json() : std::string();
  FreeRemoteAction(action);
  if (message.empty()) return;
  session->Event(kEventAction, json::parse(message, nullptr, false));
}

MiniRtcParams Parameters(HostSession* session) {
  MiniRtcParams p{};
  std::snprintf(p.signal_server_ip, sizeof(p.signal_server_ip), "%s",
                session->host.c_str());
  std::snprintf(p.log_path, sizeof(p.log_path), "%s",
                session->log_path.c_str());
  p.signal_server_port = session->port;
  // Encoding happens in Java; MiniRTC only packetizes the access units.
  p.hardware_acceleration = false;
  p.native_video_output = false;
  p.turn_mode = MiniRtcTurnAutoUdpTcp;
  p.enable_srtp = true;
  p.video_content_type = MiniRtcVideoContentType::ScreenContent;
  p.video_quality = MiniRtcVideoQualityMedium;
  p.video_frame_rate = 30;
  p.video_degradation_preference = MiniRtcVideoDegradationPreference::Balanced;
  p.on_signal_status = Signal;
  p.on_connection_status = Connection;
  p.on_receive_data_buffer = Data;
  p.user_id = session->login.c_str();
  p.user_data = session;
  return p;
}

HostSession* From(jlong handle) {
  return reinterpret_cast<HostSession*>(handle);
}

}  // namespace

#define HOST_METHOD(name) Java_cn_crossdesk_mobile_NativeHostSession_##name

extern "C" JNIEXPORT jlong JNICALL HOST_METHOD(nCreateHost)(
    JNIEnv* env, jclass, jobject owner, jstring host, jint port, jstring login,
    jstring log_path) {
  if (!owner || !host || !login) return 0;
  try {
    auto session = std::make_unique<HostSession>();
    env->GetJavaVM(&vm);
    session->owner = env->NewGlobalRef(owner);
    jclass cls = env->GetObjectClass(owner);
    session->event_method = env->GetMethodID(cls, "onHostEvent", "(I[B)V");
    env->DeleteLocalRef(cls);
    if (!session->event_method) {
      env->DeleteGlobalRef(session->owner);
      return 0;
    }
    session->host = String(env, host);
    session->port = port;
    session->login = String(env, login);
    session->log_path = String(env, log_path);
    return reinterpret_cast<jlong>(session.release());
  } catch (const std::exception&) {
    return 0;
  }
}

extern "C" JNIEXPORT jboolean JNICALL HOST_METHOD(nStart)(JNIEnv*, jclass,
                                                           jlong handle) {
  auto* session = From(handle);
  if (!session || session->peer) return false;
  // Session logging can include identities; the controller disables it and the
  // host keeps the same policy even if another caller already configured it.
  MiniRtcConfigureLogging(MiniRtcLogOff, nullptr, nullptr);
  auto params = Parameters(session);
  session->peer = MiniRtcCreatePeer(&params);
  if (!session->peer) return false;
  MiniRtcAddVideoStream(session->peer, HostSession::VideoStream().c_str());
  // Register every stream the desktop controller may drive us on. Mouse and
  // keyboard stay separate so their ordering is independent of control data.
  for (const char* name : {kMouseStream, kKeyboardStream, kControlStream,
                           kClipboardStream, kFileStream, kFileFeedbackStream}) {
    MiniRtcAddDataStream(session->peer, name, true);
  }
  MiniRtcAddDataStream(session->peer, kDataStream, false);
  if (MiniRtcInit(session->peer) != 0) {
    MiniRtcDestroyPeer(&session->peer);
    return false;
  }
  return true;
}

extern "C" JNIEXPORT jboolean JNICALL HOST_METHOD(nSendFrame)(
    JNIEnv* env, jclass, jlong handle, jbyteArray data, jlong pts_us,
    jboolean keyframe, jint width, jint height) {
  auto* session = From(handle);
  if (!session || !data) return false;
  const jsize size = env->GetArrayLength(data);
  if (size <= 0 || size > 8 * 1024 * 1024) return false;
  std::string bytes(static_cast<size_t>(size), '\0');
  env->GetByteArrayRegion(data, 0, size,
                          reinterpret_cast<jbyte*>(bytes.data()));
  if (env->ExceptionCheck()) return false;
  return session->SendFrame(reinterpret_cast<const uint8_t*>(bytes.data()),
                            bytes.size(), pts_us, keyframe == JNI_TRUE,
                            width > 0 ? uint32_t(width) : 0,
                            height > 0 ? uint32_t(height) : 0);
}

extern "C" JNIEXPORT jboolean JNICALL HOST_METHOD(nSendHostInfo)(
    JNIEnv*, jclass, jlong handle, jboolean touch, jboolean key, jboolean nav,
    jboolean rotation) {
  auto* session = From(handle);
  return session && session->SendHostInfo(touch == JNI_TRUE, key == JNI_TRUE,
                                          nav == JNI_TRUE,
                                          rotation == JNI_TRUE);
}

extern "C" JNIEXPORT jboolean JNICALL HOST_METHOD(nSendStatus)(
    JNIEnv*, jclass, jlong handle, jint flag, jint rotation, jint battery,
    jboolean charging, jboolean projection_active) {
  auto* session = From(handle);
  if (!session || flag < 0 || flag > int(MobileStatusFlag::error)) return false;
  return session->SendStatus(static_cast<MobileStatusFlag>(flag), rotation,
                             battery, charging == JNI_TRUE,
                             projection_active == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL HOST_METHOD(nDestroy)(JNIEnv* env, jclass,
                                                        jlong handle) {
  auto* session = From(handle);
  if (!session) return;
  session->stopping = true;
  {
    std::lock_guard<std::mutex> lock(session->peer_mutex);
    session->remote_peer.clear();
  }
  if (session->peer) MiniRtcDestroyPeer(&session->peer);
  if (session->owner) env->DeleteGlobalRef(session->owner);
  delete session;
}
