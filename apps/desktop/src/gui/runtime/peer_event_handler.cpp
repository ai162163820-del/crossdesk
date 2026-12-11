#include "runtime/peer_event_handler.h"

#include <remote_action.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "device_controller.h"
#include "file_transfer.h"
#include "localization.h"
#include "platform.h"
#include "platform/video_renderer.h"
#include "rd_log.h"
#include "rendering/video_frame_diagnostics.h"
#include "runtime/gui_runtime.h"
#include "screen_capturer.h"
#if defined(__linux__) && !defined(__OHOS__)
#include "platform/linux/headless/headless_console.h"
#endif

#if _WIN32
#include "interactive_state.h"
#include "service_host.h"
#endif

namespace crossdesk {
namespace {

#if defined(_WIN32)
constexpr HostPlatform kClientPlatform = HostPlatform::Windows;
#elif defined(__APPLE__)
constexpr HostPlatform kClientPlatform = HostPlatform::MacOS;
#elif defined(__OHOS__)
constexpr HostPlatform kClientPlatform = HostPlatform::HarmonyOS;
#elif (defined(__linux__) && !defined(__OHOS__))
constexpr HostPlatform kClientPlatform = HostPlatform::Linux;
#else
constexpr HostPlatform kClientPlatform = HostPlatform::Unknown;
#endif

// Keeps signaling state transitions readable in the log; connection problems
// used to be invisible because only the connected state was ever reported.
const char* SignalStatusName(MiniRtcSignalStatus status) {
  switch (status) {
    case MiniRtcSignalStatus::MiniRtcSignalConnecting: return "connecting";
    case MiniRtcSignalStatus::MiniRtcSignalConnected: return "connected";
    case MiniRtcSignalStatus::MiniRtcSignalFailed: return "failed";
    case MiniRtcSignalStatus::MiniRtcSignalClosed: return "closed";
    case MiniRtcSignalStatus::MiniRtcSignalReconnecting: return "reconnecting";
    case MiniRtcSignalStatus::MiniRtcSignalServerClosed: return "server_closed";
    case MiniRtcSignalStatus::MiniRtcSignalTlsCertError: return "tls_cert_error";
  }
  return "unknown";
}

}  // namespace

std::string PeerEventHandler::ConnectionKey(const char* id, size_t size) const {
  if (auto session = direct_.lock()) return session->key;
  return direct_bound_ ? std::string{} : std::string(id, size);
}

std::string PeerEventHandler::WireId(const std::string& key) const {
  if (auto session = direct_.lock()) return session->remote_id;
  return key;
}

std::string PeerEventHandler::HistoryControllerId(const std::string& remote_id) const {
  if (IsDirect()) {
    const auto session = direct_.lock();
    if (!session || !session->channel || !lan::IsIpAddress(session->channel->remote_address)) return {};
    return lan::NormalizeAddress(session->channel->remote_address);
  }
  return Thumbnail::IncomingCloudControllerId(remote_id);
}

void PeerEventHandler::RecordIncomingConnection(const std::string& remote_id, int64_t connected_at) {
  if (!incoming_history_) return;
  auto& history = owner_.controller_history_[remote_id];
  if (history.store) return;  // Already admitted, including a resumed Windows mirror.
  auto& record = history.record;
  record.controller_id = HistoryControllerId(remote_id);
  record.incoming_lan = IsDirect();
  record.remote_id = Thumbnail::IncomingRecordId(record.controller_id, record.incoming_lan);
  if (record.remote_id.empty()) return;
  record.connected_at = connected_at;
  history.store = incoming_history_;
  history.generation = history.store->ClaimRecordGeneration(record.remote_id);
  owner_.QueueIncomingHistory(history);
}

bool PeerEventHandler::DataAllowed() const {
  if (!direct_bound_) return !owner_.config_center_->IsIpDirectOnly();
  auto session = direct_.lock();
  return session && session->authorized && !session->closing;
}

void PeerEventHandler::SendClientInfo(MiniRtcPeerPtr* peer,
                                      const std::string& client_id) {
  if (!peer) {
    return;
  }

  const nlohmann::json message = {{"type", "client_info"},
                                  {"version", CROSSDESK_VERSION},
                                  {"platform", HostPlatformName(kClientPlatform)}};
  const std::string payload = message.dump();
  if (PeerSendSignalMessage(peer, payload.data(), payload.size()) != 0) {
    LOG_WARN("Failed to report client information");
  }
}

PeerEventHandler::PeerEventHandler(GuiRuntime& owner, std::shared_ptr<Thumbnail> incoming_history)
    : owner_(owner), incoming_history_(std::move(incoming_history)) {
  owner_.transfers_.Connected(this, "");
}

int PeerEventHandler::OnSignalExchange(MiniRtcSignalExchangeStage stage, const char* message,
    size_t size, char* response, size_t capacity, void* user_data) {
  auto* handler = static_cast<PeerEventHandler*>(user_data);
  if (!handler || !message) return -1;
  auto callback = handler->EnterCallback();
  if (!callback || handler->owner_.config_center_->IsIpDirectOnly()) return -1;
  if (stage == MiniRtcSignalExchangeStage::IncomingMessage &&
      !handler->device_login_.Pending()) return 0;
  try {
    return handler->device_login_.Exchange(stage,
        nlohmann::json::parse(message, message + size),
        handler->owner_.trusted_devices_.get(), response, capacity);
  } catch (const std::exception&) {
    LOG_ERROR("Device login protocol or identity unavailable");
    return -1;
  }
}

void PeerEventHandler::OnSignalMessage(const char* message, size_t size,
                                       void* user_data) {
  auto* handler = static_cast<PeerEventHandler*>(user_data);
  if (!handler) return;
  auto callback = handler->EnterCallback();
  if (!callback) return;
  GuiRuntime* runtime = &handler->owner_;
  if (runtime->config_center_->IsIpDirectOnly() || !message || size == 0) {
    return;
  }
  std::string s(message, size);
  auto j = nlohmann::json::parse(s, nullptr, false);
  if (j.is_discarded() || !j.contains("type") || !j["type"].is_string()) {
    return;
  }
  std::string type = j["type"].get<std::string>();
  LOG_INFO("Signal message received type={}", type);
#ifdef _WIN32
  if (runtime->unattended_host_ && runtime->local_host_ &&
      (type == "presence" || type == "presence_update" ||
       type == "announcements" || type == "announcements_changed"))
    runtime->local_host_->Send({{"op", "signal"}, {"message", s}});
#endif
  if (type == "join_delivery") {
    const auto props = runtime->FindRemoteSession(j.value("transmission_id", ""));
    if (props && !props->closing_) props->connection_auth_.Delivery(j.value("status", "") == "received");
    return;
  }
  if (type == "user_join_transmission" && j.contains("status") &&
      j["status"] == "failed" && j.contains("transmission_id") &&
      j["transmission_id"].is_string()) {
    const auto props = runtime->FindRemoteSession(j["transmission_id"].get<std::string>());
    if (props && !props->closing_) props->connection_auth_.Rejected(j);
  } else if (type == "announcements_changed") {
    runtime->announcements_.Refresh(j.contains("reset_pages") && j["reset_pages"] == true);
  } else if (type == "announcements") {
    runtime->announcements_.Receive(j);
  } else if (type == "presence") {
    if (j.contains("devices") && j["devices"].is_array()) {
      for (auto& dev : j["devices"]) {
        if (!dev.is_object()) {
          continue;
        }
        if (!dev.contains("id") || !dev["id"].is_string()) {
          continue;
        }
        if (!dev.contains("online") || !dev["online"].is_boolean()) {
          continue;
        }
        std::string id = dev["id"].get<std::string>();
        bool online = dev["online"].get<bool>();
        runtime->device_presence_cache_.SetOnline(id, online);
        {
          std::lock_guard<std::mutex> lock(
              runtime->pending_presence_probe_mutex_);
          if (runtime->pending_presence_probe_ &&
              runtime->pending_presence_remote_id_ == id) {
            runtime->pending_presence_result_ready_ = true;
            runtime->pending_presence_online_ = online;
          }
        }
      }
    }
  } else if (type == "presence_update") {
    if (j.contains("id") && j["id"].is_string() && j.contains("online") &&
        j["online"].is_boolean()) {
      std::string id = j["id"].get<std::string>();
      bool online = j["online"].get<bool>();
      if (!id.empty()) {
        runtime->device_presence_cache_.SetOnline(id, online);
        {
          std::lock_guard<std::mutex> lock(
              runtime->pending_presence_probe_mutex_);
          if (runtime->pending_presence_probe_ &&
              runtime->pending_presence_remote_id_ == id) {
            runtime->pending_presence_result_ready_ = true;
            runtime->pending_presence_online_ = online;
          }
        }
      }
    }
  } else if (type == "set_temp_password") {
    if (!j.contains("request_id") || !j["request_id"].is_string() ||
        j["request_id"].get<std::string>() != runtime->temp_password_request_id_) {
      LOG_WARN("Ignore unexpected temporary password response");
      return;
    }
    runtime->temp_password_request_pending_ = false;
    if (j.value("status", std::string()) == "success" && j.contains("expires_at") &&
        j["expires_at"].is_number_integer()) {
      runtime->temp_password_expires_at_ = j["expires_at"].get<int64_t>();
      LOG_INFO("Temporary password registered, expires_at={}",
               runtime->temp_password_expires_at_);
    } else {
      runtime->temp_password_expires_at_ = 0;
      LOG_WARN("Temporary password request rejected by server");
    }
  } else if (type == "change_password") {
    std::lock_guard<std::mutex> lock(runtime->password_change_mutex_);
    if (!runtime->password_change_pending_) {
      LOG_WARN("Ignore unexpected password change response");
      return;
    }

    if (!j.contains("request_id") || !j["request_id"].is_string() ||
        j["request_id"].get<std::string>() !=
            runtime->pending_password_change_request_id_) {
      LOG_WARN("Ignore password change response with unexpected request id");
      return;
    }

    if (j.contains("user_id") && j["user_id"].is_string()) {
      const std::string response_user_id = j["user_id"].get<std::string>();
      if (!response_user_id.empty() &&
          response_user_id != runtime->client_id_) {
        LOG_WARN("Ignore password change response for unexpected device");
        return;
      }
    }

    runtime->password_change_succeeded_ =
        j.contains("status") && j["status"].is_string() &&
        j["status"].get<std::string>() == "success";
    runtime->password_change_error_ =
        j.contains("reason") && j["reason"].is_string()
            ? j["reason"].get<std::string>()
            : "Password change failed";
    // A rejected replay cannot tell us whether the original request committed.
    runtime->password_change_result_uncertain_ = runtime->password_change_recovery_ &&
                                                !runtime->password_change_succeeded_;
    runtime->password_change_result_ready_ = true;
  }
}

void PeerEventHandler::OnSignalStatus(MiniRtcSignalStatus status, const char* user_id,
                                      size_t user_id_size, void* user_data) {
  using RecoveryAction = GuiRuntime::CredentialRecoveryAction;
  auto* handler = static_cast<PeerEventHandler*>(user_data);
  if (!handler) return;
  auto callback = handler->EnterCallback();
  if (!callback) return;
  GuiRuntime* runtime = &handler->owner_;
  if (runtime->config_center_->IsIpDirectOnly()) return;

  std::string client_id(user_id, user_id_size);
  // The local peer reports the server-assigned ID without the login password
  // suffix on every login after the registration reply. When no cached ID was
  // activated, adopt it instead of silently dropping the login result, which
  // otherwise leaves the client "not connected" while the server accepted it.
  const bool alias = client_id.rfind("C-", 0) == 0;
  const bool local_peer = !client_id.empty() && !alias &&
      (client_id == runtime->client_id_ || runtime->client_id_[0] == '\0');
  if (local_peer) {
    if (runtime->client_id_[0] == '\0') {
      LOG_WARN("No cached device id; adopting the signaled id [{}]", client_id);
      memset(runtime->client_id_, 0, sizeof(runtime->client_id_));
      strncpy(runtime->client_id_, client_id.c_str(), sizeof(runtime->client_id_) - 1);
      runtime->client_id_[sizeof(runtime->client_id_) - 1] = '\0';
    }
    LOG_INFO("Signal status {} for device [{}]", SignalStatusName(status), client_id);
    runtime->announcements_.SetConnected(status == MiniRtcSignalStatus::MiniRtcSignalConnected);
    runtime->signal_status_ = status;
    runtime->device_presence_cache_.SetSignalConnected(
        status == MiniRtcSignalStatus::MiniRtcSignalConnected);
    if (MiniRtcSignalStatus::MiniRtcSignalConnecting == status) {
      runtime->signal_connected_ = false;
    } else if (MiniRtcSignalStatus::MiniRtcSignalConnected == status) {
      runtime->signal_connected_ = true;
      runtime->need_to_send_recent_connections_ = true;
      LOG_INFO("Connected to signal server");
      SendClientInfo(runtime->peer_, client_id);
      std::lock_guard<std::mutex> lock(runtime->password_change_mutex_);
      if (runtime->credential_recovery_in_progress_) {
        if (!handler->device_login_.UsedPassword()) {
          runtime->credential_recovery_action_ = RecoveryAction::ResumePending;
        } else if (runtime->credential_recovery_attempt_pending_) {
          runtime->credential_recovery_action_ = RecoveryAction::PromotePending;
        } else {
          runtime->credential_recovery_action_ = RecoveryAction::ClearPending;
        }
      }
    } else if (MiniRtcSignalStatus::MiniRtcSignalFailed == status) {
      runtime->signal_connected_ = false;
      std::lock_guard<std::mutex> lock(runtime->password_change_mutex_);
      if (runtime->credential_recovery_in_progress_ &&
          runtime->credential_recovery_attempt_pending_) {
        runtime->credential_recovery_action_ = RecoveryAction::RetryActive;
      }
    } else if (MiniRtcSignalStatus::MiniRtcSignalClosed == status) {
      runtime->signal_connected_ = false;
    } else if (MiniRtcSignalStatus::MiniRtcSignalReconnecting == status) {
      runtime->signal_connected_ = false;
    } else if (MiniRtcSignalStatus::MiniRtcSignalServerClosed == status) {
      runtime->signal_connected_ = false;
    } else if (MiniRtcSignalStatus::MiniRtcSignalTlsCertError == status) {
      runtime->signal_connected_ = false;
    }
  } else {
    if (!alias) {
      // With the adoption above, a mismatch here means the signaled id is not
      // this device; an empty id is the pre-registration window and carries no
      // information worth a warning.
      if (runtime->client_id_[0] != '\0')
        LOG_WARN("Ignore signal status for [{}]; the active device id is [{}]",
                 client_id, runtime->client_id_);
      return;
    }

    std::string remote_id(client_id.begin() + 2, client_id.end());
    auto props = runtime->FindRemoteSession(remote_id);
    if (!props) return;
    props->signal_status_ = status;
    if (MiniRtcSignalStatus::MiniRtcSignalConnecting == status) {
      props->signal_connected_ = false;
    } else if (MiniRtcSignalStatus::MiniRtcSignalConnected == status) {
      props->signal_connected_ = true;
      LOG_INFO("Connected to signal server");
      SendClientInfo(props->peer_, client_id);
    } else if (MiniRtcSignalStatus::MiniRtcSignalFailed == status) {
      props->signal_connected_ = false;
    } else if (MiniRtcSignalStatus::MiniRtcSignalClosed == status) {
      props->signal_connected_ = false;
    } else if (MiniRtcSignalStatus::MiniRtcSignalReconnecting == status) {
      props->signal_connected_ = false;
    } else if (MiniRtcSignalStatus::MiniRtcSignalServerClosed == status) {
      props->signal_connected_ = false;
    } else if (MiniRtcSignalStatus::MiniRtcSignalTlsCertError == status) {
      props->signal_connected_ = false;
    }
  }
}

void PeerEventHandler::OnConnectionStatus(MiniRtcConnectionStatus status,
                                          const char* user_id, size_t size,
                                          void* context) {
  auto* handler = static_cast<PeerEventHandler*>(context);
  if (!handler) return;
  if (handler->direct_bound_) {
    auto callback = handler->EnterCallback();
    if (callback)
      if (auto session = handler->direct_.lock()) session->Status(status);
    return;
  }
  DispatchConnectionStatus(status, user_id, size, context);
}

void PeerEventHandler::DispatchConnectionStatus(MiniRtcConnectionStatus status,
                                                const char* user_id,
                                                const size_t user_id_size,
                                                void* user_data, int64_t connected_at) {
  auto* handler = static_cast<PeerEventHandler*>(user_data);
  if (!handler) return;
  auto callback = handler->EnterCallback();
  if (!callback) return;
  GuiRuntime* runtime = &handler->owner_;

  std::string remote_id = handler->ConnectionKey(user_id, user_id_size);
  const bool disconnected = status == MiniRtcConnectionStatus::MiniRtcConnectionDisconnected ||
                            status == MiniRtcConnectionStatus::MiniRtcConnectionFailed ||
                            status == MiniRtcConnectionStatus::MiniRtcConnectionClosed;
  if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected)
    runtime->transfers_.Connected(handler, remote_id);
  else if (disconnected)
    runtime->transfers_.Cancel(handler, remote_id);
  std::shared_ptr<GuiRuntime::RemoteSession> props;
  {
    std::shared_lock lock(runtime->remote_sessions_mutex_);
    auto it = runtime->remote_sessions_.find(remote_id);
    if (it != runtime->remote_sessions_.end()) {
      props = it->second;
    }
  }

  if (!handler->IsDirect() && !disconnected && runtime->config_center_->IsIpDirectOnly()) return;
  if (!props) {
    if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
      if (!runtime->BeginControllerTrust(remote_id, handler)) return;
      if (connected_at <= 0) connected_at = std::time(nullptr);
      runtime->BeginDisplayResolutionStartup(remote_id, handler);
    } else {
      runtime->ForgetControllerTrust(remote_id, handler);
      std::lock_guard lock(runtime->display_resolution_commands_mutex_);
      std::erase_if(runtime->display_resolution_commands_, [&](const auto& request) {
        return request.remote_id == remote_id;
      });
      runtime->initial_display_resolutions_.erase(remote_id);
    }
#ifdef _WIN32
    if (runtime->unattended_host_) {
      std::lock_guard lock(runtime->local_host_state_mutex_);
      if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnecting ||
          status == MiniRtcConnectionStatus::MiniRtcConnectionGathering) {
        // Keep early host info across negotiation callbacks. A new negotiation
        // for an admitted ID must discard the previous session's capabilities.
        auto& info = runtime->local_controller_info_[remote_id];
        if (info.contains("epoch")) info.clear();
      } else if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
        auto& info = runtime->local_controller_info_[remote_id];
        if (!info.contains("epoch")) {
          info["epoch"] = ++runtime->next_controller_epoch_;
          info["connected_at"] = connected_at;
        }
      } else if (disconnected) {
        runtime->local_controller_info_.erase(remote_id);
      }
    }
#endif
  }

  if (props) {
    // 事件必须来自当前会话自己的 PeerEventHandler。旧 peer 被销毁时会异步上报
    // Closed/Failed，若不校验归属，会把刚重建的新会话也一起清掉（白掉一次连接）。
    if (props->peer_events_.get() != handler) {
      LOG_DEBUG("Ignoring stale connection status {} for [{}]",
                static_cast<int>(status), remote_id);
      return;
    }
    runtime->is_client_mode_ = true;
    props->connection_status_.store(status);
    // 任何连接状态变化都算一次生命迹象；GUI 线程用这个时间戳区分
    // "真的还连着"与"对端消失后残留的记录"。
    props->last_activity_ms_.store(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    // 记录进入连接流程的时间，供 GUI 线程看门狗使用。
    if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnecting ||
        status == MiniRtcConnectionStatus::MiniRtcConnectionGathering) {
      if (props->connect_started_ms_.load() == 0) {
        props->connect_started_ms_.store(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
      }
    }
    if (status != MiniRtcConnectionStatus::MiniRtcConnectionConnecting && status != MiniRtcConnectionStatus::MiniRtcConnectionGathering)
      props->connection_auth_.Complete();

    switch (status) {
      case MiniRtcConnectionStatus::MiniRtcConnectionConnected: {
        runtime->ResetRemoteServiceStatus(*props);
        {
          std::lock_guard lock(props->remote_cursor_state_mutex_);
          props->remote_cursor_state_ = {};
          props->remote_cursor_state_received_ = false;
          props->cursor_presentation_ = {};
        }
        {
          const auto msg = runtime->BuildHostInformation(true,
              runtime->remote_resolutions_.Get(props->device_preference_key_));
          const int ret =
              MiniRtcSendReliableDataFrame(props->peer_, msg.data(), msg.size(),
                                    runtime->control_data_label_.c_str());
          if (ret != 0) {
            LOG_WARN("Host information send failed, ret={}", ret);
          }
        }

        props->connection_established_ = true;
        props->connect_started_ms_.store(0);
        props->disconnected_since_ms_.store(0);
        props->was_connected_ = true;
        props->recent_connection_dirty_ = true;
        runtime->relaunch_plans_.erase(remote_id);
        break;
      }
      case MiniRtcConnectionStatus::MiniRtcConnectionDisconnected: {
        // 已建立的会话遇到 ICE Disconnected（常见于大流量把链路打满）：
        // 先不拆会话，给 10 秒自愈窗口；超时仍不恢复由 GUI 线程触发重建。
        if (props->connection_established_) {
          const int64_t now_ms =
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now().time_since_epoch()).count();
          if (props->disconnected_since_ms_.exchange(now_ms) == 0) {
            LOG_INFO("[{}] ICE disconnected, waiting up to 10s for recovery",
                     remote_id);
          }
          break;
        }
        // 从未连上就进入 Disconnected：按失败处理（落到下面的分支）
        [[fallthrough]];
      }
      case MiniRtcConnectionStatus::MiniRtcConnectionFailed:
      case MiniRtcConnectionStatus::MiniRtcConnectionClosed: {
        runtime->keyboard_.ReleaseRemotePressedKeys(remote_id,
                                                    "connection_closed");
        props->connection_established_ = false;
        props->connect_started_ms_.store(0);
        {
          std::lock_guard lock(props->remote_version_mutex_);
          props->remote_host_info_received_ = false;
          props->remote_app_version_.clear();
          props->remote_platform_ = HostPlatform::Unknown;
          props->modifier_swap_ = {};
          props->remote_update_dismissed_ = false;
        }
        props->net_traffic_stats_.Reset();
        props->received_video_stats_.Reset();
        {
          std::lock_guard lock(props->gallery_frame_mutex_);
          props->gallery_video_latency_->Reset();
          props->gallery_frame_timing_ = {};
        }
        props->traversal_mode_ = MiniRtcTraversalMode::MiniRtcTraversalUnknown;
        props->enable_mouse_control_ = false;
        props->preview_subscription_supported_ = false;
        props->preview_resolution_supported_ = false;
        props->preview_fps15_supported_ = false;
        props->high_frame_rate_supported_ = false;
        props->preview_bandwidth_supported_ = false;
        props->preview_needs_sync_ = true;
        props->audio_allowed_ = false;
        props->microphone_supported_ = false;
        {
          std::lock_guard lock(props->microphone_reply_mutex_);
          props->microphone_request_id_ = 0;
          props->microphone_reply_.reset();
        }
        props->clipboard_allowed_ = false;
        runtime->ResetRemoteServiceStatus(*props);
        {
          std::lock_guard lock(props->video_settings_mutex_);
          props->confirmed_frame_rate_ = {};
          props->applied_video_settings_.accepted = false;
          props->video_settings_supported_ = false;
          props->video_settings_pending_ = false;
          props->video_settings_failed_ = false;
        }
        {
          std::lock_guard lock(props->display_resolution_mutex_);
          props->display_resolution_ = {};
        }
        {
          std::lock_guard lock(props->remote_cursor_state_mutex_);
          props->remote_cursor_state_ = {};
          props->remote_cursor_state_received_ = false;
          props->cursor_presentation_ = {};
        }

        std::shared_ptr<std::vector<unsigned char>> native_snapshot;
        int native_snapshot_width = 0;
        int native_snapshot_height = 0;
        bool needs_native_snapshot = false;
        {
          std::lock_guard<std::mutex> lock(props->video_frame_mutex_);
          needs_native_snapshot =
              !props->thumbnail_frame_ || props->thumbnail_frame_->empty();
        }
        if (needs_native_snapshot &&
            runtime->config_center_->IsSaveRemotePreviews()) {
          auto native_renderer = props->GetVideoRenderer();
          auto snapshot = std::make_shared<std::vector<unsigned char>>();
          if (native_renderer &&
              native_renderer->CopyLatestNv12(remote_id, snapshot.get(),
                                              &native_snapshot_width,
                                              &native_snapshot_height)) {
            native_snapshot = std::move(snapshot);
          }
        }
        {
          std::lock_guard<std::mutex> lock(props->video_frame_mutex_);
          LogVideoFrameDiagnostics(props->remote_id_, props->video_latency_->Reset());
          props->video_frame_timing_ = {};
          props->front_frame_.reset();
          props->back_frame_.reset();
          if (native_snapshot &&
              (!props->thumbnail_frame_ || props->thumbnail_frame_->empty())) {
            props->thumbnail_frame_ = std::move(native_snapshot);
            props->thumbnail_width_ = native_snapshot_width;
            props->thumbnail_height_ = native_snapshot_height;
          }
          props->video_width_ = 0;
          props->video_height_ = 0;
          props->video_size_ = 0;
          props->render_rect_dirty_ = true;
          props->stream_cleanup_pending_ = true;
        }
        auto native_renderer = props->GetVideoRenderer();
        if (native_renderer) {
          native_renderer->DiscardStream(remote_id);
        }
        runtime->NotifyVideoFrameReady(*props);

        if (status == MiniRtcConnectionStatus::MiniRtcConnectionClosed) {
          props->remote_close_pending_.store(true, std::memory_order_release);
        }
        // 已建立过的会话掉线：请求自动恢复（切网、路由变化、对端重启）。
        if (props->was_connected_ && props->auto_reconnect_allowed_.load()) {
          props->auto_reconnect_requested_.store(true);
        }

        break;
      }
      default:
        break;
    }
  } else {
    runtime->is_client_mode_ = false;
    if (disconnected) {
      runtime->HandleServerControllerDisconnected(remote_id, "connection_closed");
      return;
    }
    {
      std::unique_lock lock(runtime->connection_status_mutex_);
      if (!handler->IsDirect() && runtime->config_center_->IsIpDirectOnly()) return;
      if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
        const auto previous = runtime->connection_status_.find(remote_id);
        if (previous == runtime->connection_status_.end() || previous->second != status) {
          runtime->preview_subscriptions_.Remove(remote_id);
          handler->RecordIncomingConnection(remote_id, connected_at);
        }
        runtime->disconnect_lock_.Connected(remote_id);
        // Local privacy requires explicit desktop capability. Host info may
        // arrive before Connected; consume that saved capability here.
        const bool automatic_enable = runtime->privacy_sessions_.Connected(
            remote_id, runtime->config_center_->IsEnablePrivacyScreen());
        runtime->ApplyPrivacyAdmission(automatic_enable);
      }
      runtime->connection_status_[remote_id] = status;
      runtime->incoming_controllers_changed_ = true;
      if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected)
        runtime->remote_input_.Connect(remote_id);
#if _WIN32
      runtime->windows_rdp_handoff_connected_->store(std::any_of(
          runtime->connection_status_.begin(), runtime->connection_status_.end(),
          [](const auto& entry) { return entry.second == MiniRtcConnectionStatus::MiniRtcConnectionConnected; }),
          std::memory_order_relaxed);
#endif
      runtime->devices_.OnControllerConnectionsChanged();
    }

    if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
#if _WIN32
      runtime->last_windows_service_status_tick_ = 0;
#endif
      if (!runtime->managed_host_frontend_ || handler->IsDirect())
        runtime->AnnounceHostCapabilities(remote_id);

      runtime->is_server_mode_ = true;
      runtime->devices_.StartSpeakerCapturer();
      runtime->remote_client_id_ = remote_id;
      if (!runtime->managed_host_frontend_ || handler->IsDirect())
        runtime->start_mouse_controller_ = true;
    }
  }
}

void PeerEventHandler::OnNetStatusReport(
    const char* client_id, size_t client_id_size, MiniRtcTraversalMode mode,
    const MiniRtcNetTrafficStats* net_traffic_stats, const char* user_id,
    const size_t user_id_size, void* user_data) {
  auto* handler = static_cast<PeerEventHandler*>(user_data);
  if (!handler) return;
  auto callback = handler->EnterCallback();
  if (!callback) return;
  GuiRuntime* runtime = &handler->owner_;

  if (!handler->IsDirect() && runtime->config_center_->IsIpDirectOnly()) return;

  if (const char* at_pos = handler->IsDirect() ? nullptr : strchr(client_id, '@');
      at_pos && strchr(user_id, '-') == nullptr) {
    const std::string id(client_id, at_pos - client_id);
    const std::string password(at_pos + 1);

    bool is_self_hosted = runtime->config_center_->IsSelfHosted();

    if (is_self_hosted) {
      memset(&runtime->client_id_, 0, sizeof(runtime->client_id_));
      strncpy(runtime->client_id_, id.c_str(), sizeof(runtime->client_id_) - 1);
      runtime->client_id_[sizeof(runtime->client_id_) - 1] = '\0';

      memset(&runtime->password_saved_, 0, sizeof(runtime->password_saved_));
      strncpy(runtime->password_saved_, password.c_str(),
              sizeof(runtime->password_saved_) - 1);
      runtime->password_saved_[sizeof(runtime->password_saved_) - 1] = '\0';

      memset(&runtime->self_hosted_id_, 0, sizeof(runtime->self_hosted_id_));
      strncpy(runtime->self_hosted_id_, client_id,
              sizeof(runtime->self_hosted_id_) - 1);
      runtime->self_hosted_id_[sizeof(runtime->self_hosted_id_) - 1] = '\0';

      LOG_DEBUG("Use self-hosted client id [{}] and save to cache file", id);

      runtime->settings_.PersistSelfHostedIdentity(client_id);
    } else {
      memset(&runtime->client_id_, 0, sizeof(runtime->client_id_));
      strncpy(runtime->client_id_, id.c_str(), sizeof(runtime->client_id_) - 1);
      runtime->client_id_[sizeof(runtime->client_id_) - 1] = '\0';

      memset(&runtime->password_saved_, 0, sizeof(runtime->password_saved_));
      strncpy(runtime->password_saved_, password.c_str(),
              sizeof(runtime->password_saved_) - 1);
      runtime->password_saved_[sizeof(runtime->password_saved_) - 1] = '\0';

      memset(&runtime->client_id_with_password_, 0,
             sizeof(runtime->client_id_with_password_));
      strncpy(runtime->client_id_with_password_, client_id,
              sizeof(runtime->client_id_with_password_) - 1);
      runtime
          ->client_id_with_password_[sizeof(runtime->client_id_with_password_) -
                                     1] = '\0';

      LOG_DEBUG("Use client id [{}] and save id into cache file", id);
      runtime->settings_.Save();
    }
#if defined(__linux__) && !defined(__OHOS__)
    HeadlessConsole::Instance().SetIdentity(id + "@" + password);
#endif
  }

  std::string remote_id = handler->ConnectionKey(user_id, user_id_size);
  auto props = runtime->FindRemoteSession(remote_id);
  if (!props) {
    bool report_codecs = false;
    {
      std::shared_lock lock(runtime->connection_status_mutex_);
      const auto status = runtime->connection_status_.find(remote_id);
      report_codecs = runtime->codec_status_controllers_.count(remote_id) != 0 &&
          status != runtime->connection_status_.end() &&
          status->second == MiniRtcConnectionStatus::MiniRtcConnectionConnected;
    }
    if (net_traffic_stats && report_codecs) {
      RemoteAction action{};
      action.type = ControlType::video_codec_status;
      std::snprintf(action.vcs.encoder, sizeof(action.vcs.encoder), "%.*s",
                    static_cast<int>(sizeof(net_traffic_stats->video_encoder)),
                    net_traffic_stats->video_encoder);
      const auto message = action.to_json();
      // Report only to this controller, after releasing the status lock.
      runtime->SendControllerData(remote_id, message.data(), message.size(),
                                  runtime->control_data_label_.c_str());
    }
    return;
  }
  if (props->traversal_mode_ != mode) {
    props->net_traffic_stats_.ResetLatency();
    props->traversal_mode_ = mode;
    // 直连会给出本端/对端实际地址；中继时两者为空（说明走了 TURN）。
    LOG_INFO("Net mode: [{}] local={} remote={}",
             int(props->traversal_mode_.load()),
             net_traffic_stats ? net_traffic_stats->local_endpoint : "",
             net_traffic_stats ? net_traffic_stats->remote_endpoint : "");
  }

  // only display client side net status if connected to itself
  if (!(runtime->peer_reserved_ && !strstr(client_id, "C-"))) {
    props->net_traffic_stats_.Store(*net_traffic_stats);
  }
}
std::string GuiRuntime::BuildHostInformation(bool advertise_trust,
    const std::vector<DisplayResolutionPreference>& preferences) {
  auto action = MakeHostInformation(GetHostName(), devices_.host_display_list(),
      UserSessionFeaturesAvailable(), CROSSDESK_VERSION, kClientPlatform);
  action.display_resolutions = QueryHostDisplayResolutions();
  action.preferred_display_resolutions = preferences;
  action.i.supports_video_settings = true;
#ifndef __OHOS__
  action.i.supports_microphone = UserSessionFeaturesAvailable();
#endif
  action.i.supports_high_frame_rate = ScreenCapturer::kSupportsHighFrameRate;
  action.i.supports_video_codec_status = true;
  action.i.supports_text_input = devices_.SupportsTextInput();
  action.i.supports_native_touch = devices_.SupportsNativeTouch();
  action.i.supports_relative_mouse = HostSupportsRelativeMouse();
  action.i.supports_deskhub_preview = true;
  action.i.supports_deskhub_resolution = true;
  action.i.supports_deskhub_fps15 = true;
  action.i.supports_deskhub_bandwidth = true;
  action.i.supports_file_browser = UserSessionFeaturesAvailable();
#ifndef __OHOS__
  action.i.supports_file_clipboard = UserSessionFeaturesAvailable();
  action.i.file_clipboard_version = action.i.supports_file_clipboard ? 2 : 0;
#endif
  for (std::size_t i = 0; i < action.i.display_num; ++i)
    LOG_INFO("Local display [{}:{}]", i + 1, action.i.display_list[i]);
  auto message = action.to_json();
  FreeRemoteAction(action);
  auto information = nlohmann::json::parse(message);
  // Older desktop builds advertise native directory RPC, but their Web
  // control router cannot carry it. Negotiate the Web route independently.
  information["host_info"]["supports_web_file_browser"] = UserSessionFeaturesAvailable();
  if (advertise_trust) information["device_trust_version"] = 1;
  return information.dump();
}

void GuiRuntime::AnnounceHostCapabilities(const std::string& id) {
  const auto message = BuildHostInformation();
  const int ret = SendControllerData(id, message.data(), message.size(), control_data_label_.c_str());
  if (ret != 0) LOG_WARN("Host information send failed, ret={}", ret);
}

}  // namespace crossdesk
