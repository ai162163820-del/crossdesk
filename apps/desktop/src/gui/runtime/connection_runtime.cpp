#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "localization.h"
#include "platform/video_renderer.h"
#include "rd_log.h"
#include "rendering/video_frame_diagnostics.h"
#include "screen_lock.h"
#include "runtime/device_presence_request.h"
#include "runtime/gui_runtime.h"
#include "runtime/session_liveness.h"
#ifdef _WIN32
#include "service_host.h"
#endif

namespace crossdesk {

namespace {
constexpr auto kPresenceProbeTimeout = std::chrono::seconds(5);
constexpr auto kPresenceRefreshInterval = std::chrono::seconds(30);
constexpr auto kPresenceRetryInterval = std::chrono::seconds(1);
// 会话"静默"多久后不再视为活动会话。真实会话每秒都会收到网络统计报告，
// 有画面变化时还会持续收到视频帧，所以 60 秒既不会误伤正常会话，又能让
// 僵尸会话记录（对端消失、SDK 没上报 Closed）不再永久挡住自动更新。
constexpr int64_t kRemoteSessionIdleLimitMs = 60000;

int64_t SteadyNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// 判定在每个 UI tick 都会跑（有画面时约 60 次/秒），日志必须限流，
// 否则几分钟就能写满 5MB 把日志轮转掉（1.7.101 实测就这样）。
void LogActiveSessionThrottled() {
  static std::atomic<int64_t> next_log_ms{0};
  const int64_t now_ms = SteadyNowMs();
  int64_t expected = next_log_ms.load(std::memory_order_relaxed);
  if (now_ms < expected) return;
  if (!next_log_ms.compare_exchange_strong(expected, now_ms + 30000,
                                           std::memory_order_relaxed)) {
    return;
  }
  LOG_INFO("HasActiveSession: remote session still connected");
}

void LogStaleSessionThrottled(const std::string& remote_id, int64_t idle_ms) {
  static std::atomic<int64_t> next_log_ms{0};
  const int64_t now_ms = SteadyNowMs();
  int64_t expected = next_log_ms.load(std::memory_order_relaxed);
  if (now_ms < expected) return;
  if (!next_log_ms.compare_exchange_strong(expected, now_ms + 10000,
                                           std::memory_order_relaxed)) {
    return;
  }
  LOG_INFO(
      "HasActiveSession: stale session [{}] ignored, idle={} ms "
      "(no video frame or net report)",
      remote_id, idle_ms);
}
}  // namespace

bool GuiRuntime::IdConnectionsAllowed() const {
  const bool saved = config_center_->IsIpDirectOnly();
#ifdef _WIN32
  if (managed_host_frontend_) return !host_ip_policy_.BlocksIdViewer(saved);
#endif
  return !saved;
}

std::shared_future<void> GuiRuntime::QueueIdPeerClose(MiniRtcPeerPtr* peer,
    std::shared_ptr<PeerEventHandler> events, std::string transmission_id) {
  auto destroy = [peer, events = std::move(events), id = std::move(transmission_id),
                  local = IsLocalPeer(peer)]() mutable {
    if (events) events->Deactivate();
    if (!local) MiniRtcLeaveConnection(peer, id.c_str());
    UnbindLocalPeer(peer);
    MiniRtcDestroyPeer(&peer);
  };
  auto completion = session_cleanup_queue_.PostTask(destroy).share();
  id_peer_closes_.push_back({std::move(destroy), completion});
  return completion;
}

void GuiRuntime::PollIdPeerCloses() {
  for (auto it = id_peer_closes_.begin(); it != id_peer_closes_.end();) {
    if (it->completion.valid() &&
        it->completion.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
      try {
        it->completion.get();
        it = id_peer_closes_.erase(it);
        continue;
      } catch (const std::exception& error) {
        LOG_ERROR("ID peer teardown failed: {}", error.what());
        it->completion = {};
      }
    }
    ++it;
  }
}

void GuiRuntime::RetryFailedIdPeerCloses() {
  PollIdPeerCloses();
  for (auto& close : id_peer_closes_)
    if (!close.completion.valid())
      close.completion = session_cleanup_queue_.PostTask(close.destroy).share();
}

bool GuiRuntime::IdPeerCleanupFailed() const {
  return std::any_of(id_peer_closes_.begin(), id_peer_closes_.end(),
      [](const IdPeerClose& close) { return !close.completion.valid(); });
}

bool GuiRuntime::IdConnectionsStopped() const {
  return config_center_->IsIpDirectOnly() && (managed_host_frontend_ || !peer_) &&
         id_peer_closes_.empty();
}

bool GuiRuntime::HasActiveSession() {
  if (lan_ && !lan_->Quiescent()) {
    // 诊断：IP 直连会话未进入静默状态时，更新会被无限推迟。
    LOG_INFO("HasActiveSession: lan session not quiescent");
    return true;
  }
  {
    std::shared_lock lock(remote_sessions_mutex_);
    // 用 connection_established_ 而不是 was_connected_：后者连过一次就永远为 true，
    // 会话对象残留在表里会让「设置」里的连接/进程相关项被永久锁死。
    // 必须"已建立 且 当前仍 Connected"：只连过一次、或已 Disconnected 的残留会话
    // 会让更新被无限推迟（日志表现：反复 Update deferred: remote session active）。
    // 但光看状态还不够：对端进程消失时 SDK 可能不再上报 Closed/Failed，
    // 记录会永远停在 Connected，所以再加一道"最近是否还有生命迹象"的判定。
    const int64_t now_ms = SteadyNowMs();
    for (const auto& [remote_id, props] : remote_sessions_) {
      if (!props || !props->connection_established_ || props->closing_) continue;
      if (props->connection_status_.load() !=
          MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
        continue;
      }
      // LAN 直连会话走独立的 lan::SessionManager，没有网络统计报告可参照，
      // 何时结束由它的 closed 钩子驱动；为避免把正在用的直连会话误判成残留，
      // 这里保持旧判定（状态即可信）。
      if (props->lan_session_) {
        LogActiveSessionThrottled();
        return true;
      }
      gui_detail::SessionLiveness liveness;
      liveness.established = props->connection_established_;
      liveness.closing = props->closing_.load();
      liveness.connected = true;
      liveness.last_activity_ms = props->last_activity_ms_.load();
      liveness.report_age_ms = props->net_traffic_stats_.LastReportAgeMs();
      // 判定规则集中在 session_liveness.h，单元测试钉住"真实会话不被误杀"。
      if (gui_detail::IsActiveSession(liveness, now_ms,
                                      kRemoteSessionIdleLimitMs)) {
        LogActiveSessionThrottled();
        return true;
      }
      LogStaleSessionThrottled(remote_id,
                               gui_detail::IdleMs(liveness, now_ms));
    }
  }
  std::shared_lock lock(connection_status_mutex_);
  return std::any_of(connection_status_.begin(), connection_status_.end(),
                     [](const auto& entry) {
                       return entry.second == MiniRtcConnectionStatus::MiniRtcConnectionConnecting ||
                              entry.second == MiniRtcConnectionStatus::MiniRtcConnectionConnected;
                     });
}

void GuiRuntime::MuteRemoteAudio(const std::shared_ptr<RemoteSession>& props) {
  if (!props) return;
  std::lock_guard delivery_lock(audio_delivery_mutex_);
  props->audio_capture_button_pressed_ = false;
  props->audio_allowed_ = false;
  devices_.ClearAudio(props->remote_id_);
  // Capable peers stop sending to this controller on the next subscription;
  // old peers remain muted by the local receive gate above.
  props->preview_needs_sync_ = true;
}

void GuiRuntime::UnmuteRemoteAudio(const std::shared_ptr<RemoteSession>& props) {
  if (!props || props->closing_) return;
  props->audio_capture_button_pressed_ = true;
  props->preview_needs_sync_ = true;
  // Also resume capture on old peers, or after a legacy controller stopped it.
  RemoteAction action{};
  action.type = ControlType::audio_capture;
  action.a = true;
  const auto message = action.to_json();
  MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                        props->control_data_label_.c_str());
}

void GuiRuntime::HandleConnectionStatusChange() {
  if (!IdConnectionsAllowed() || !signal_connected_ || !peer_) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (now - last_presence_request_attempt_at_ < kPresenceRetryInterval) {
    return;
  }
  // Consume the flag before sending so a concurrent reconnect cannot lose its
  // refresh request. Keep it pending while disconnected or after a send error.
  const bool requested = need_to_send_recent_connections_.exchange(false);
  if (!requested && now < next_presence_refresh_at_) {
    return;
  }
  last_presence_request_attempt_at_ = now;
  const auto message =
      BuildDevicePresenceRequest(client_id_, recent_connection_ids_, true, {},
                                 gallery_presence_ids_).dump();
  if (PeerSendSignalMessage(peer_, message.data(), message.size()) == 0) {
    next_presence_refresh_at_ = now + kPresenceRefreshInterval;
  } else {
    need_to_send_recent_connections_ = true;
  }
}

void GuiRuntime::HandlePendingRejoins() {
  need_to_rejoin_ = false;
  std::vector<std::shared_ptr<RemoteSession>> pending;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [_, props] : remote_sessions_) {
      if (props && props->rejoin_ && !props->closing_)
        pending.push_back(props);
    }
  }
  for (const auto& props : pending) {
    // Password submission already entered the validating state. Let Join
    // report its result even when this device is absent from the presence
    // cache (for example, a newly added DeskHub device). A failed presence
    // probe has no auth callback and would leave the prompt validating forever.
    ConnectTo(props->remote_id_, props->remote_password_,
              props->remember_password_, true, props->wall_managed_.load());
  }
}

void GuiRuntime::CancelPendingConnection(const std::string& remote_id) {
  pending_reconnects_.erase(remote_id);
  relaunch_plans_.erase(remote_id);
  if (auto props = FindRemoteSession(remote_id)) {
    props->rejoin_ = false;
    // 用户主动断开：不再自动恢复。
    props->auto_reconnect_allowed_.store(false);
    props->auto_reconnect_requested_.store(false);
  }
  std::lock_guard lock(pending_presence_probe_mutex_);
  if (pending_presence_remote_id_ != remote_id) return;
  pending_presence_probe_ = false;
  pending_presence_result_ready_ = false;
  pending_presence_online_ = false;
  pending_presence_remote_id_.clear();
  pending_presence_password_.clear();
  pending_presence_remember_password_ = false;
}

void GuiRuntime::HandlePendingPresenceProbe() {
  bool has_action = false;
  bool should_connect = false;
  bool remember_password = false;
  std::string remote_id;
  std::string password;

  {
    std::lock_guard<std::mutex> lock(pending_presence_probe_mutex_);
    if (!pending_presence_probe_ || (!pending_presence_result_ready_ && !DetachedHostFrontend())) {
      return;
    }

    has_action = true;
    // A detached frontend can still join with its own viewer peer.
    should_connect = !pending_presence_result_ready_ || pending_presence_online_;
    remote_id = pending_presence_remote_id_;
    password = pending_presence_password_;
    remember_password = pending_presence_remember_password_;

    pending_presence_probe_ = false;
    pending_presence_result_ready_ = false;
    pending_presence_online_ = false;
    pending_presence_remote_id_.clear();
    pending_presence_password_.clear();
    pending_presence_remember_password_ = false;
  }

  if (!has_action) {
    return;
  }

  if (should_connect) {
    ConnectTo(remote_id, password.c_str(), remember_password, true);
    return;
  }

  offline_warning_text_ =
      localization::device_offline[localization_language_index_];
  show_offline_warning_window_ = true;
}

void GuiRuntime::HandlePresenceProbeTimeout() {
  const auto now = std::chrono::steady_clock::now();

  bool presence_probe_timed_out = false;
  std::string presence_remote_id;
  {
    std::lock_guard<std::mutex> lock(pending_presence_probe_mutex_);
    if (pending_presence_probe_ && !pending_presence_result_ready_ &&
        now - pending_presence_probe_started_at_ >= kPresenceProbeTimeout) {
      presence_probe_timed_out = true;
      presence_remote_id = pending_presence_remote_id_;
      pending_presence_probe_ = false;
      pending_presence_result_ready_ = false;
      pending_presence_online_ = false;
      pending_presence_remote_id_.clear();
      pending_presence_password_.clear();
      pending_presence_remember_password_ = false;
    }
  }

  if (presence_probe_timed_out) {
    offline_warning_text_ =
        localization::device_offline[localization_language_index_];
    show_offline_warning_window_ = true;
    LOG_WARN("Presence probe timed out");
  }
}

void GuiRuntime::HandleServerControllerDisconnected(
    const std::string& remote_id, const char* reason) {
  if (auto events = ControllerEvents(remote_id))
    transfers_.Cancel(events.get(), remote_id);
  {
    std::lock_guard lock(display_resolution_commands_mutex_);
    initial_display_resolutions_.erase(remote_id);
  }

  bool has_connected_controller = false;
  std::string remaining_controller_id;
  {
    std::unique_lock lock(connection_status_mutex_);
    connection_status_.erase(remote_id);
    incoming_controllers_changed_ = true;
    preview_subscriptions_.Remove(remote_id);
    disconnect_lock_.Disconnected(remote_id,
        config_center_->IsLockOnDisconnect() &&
        !(managed_host_frontend_ && remote_id.rfind("lan/", 0) != 0));
    remote_input_.Disconnect(remote_id);
    devices_.OnControllerConnectionsChanged();
    connection_host_names_.erase(remote_id);
    controller_history_.erase(remote_id);
    codec_status_controllers_.erase(remote_id);
    privacy_sessions_.Disconnected(remote_id);
    for (const auto& [id, status] : connection_status_) {
      if (status != MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
        continue;
      }
      has_connected_controller = true;
      if (remaining_controller_id.empty()) {
        remaining_controller_id = id;
      }
    }
#if _WIN32
    windows_rdp_handoff_connected_->store(has_connected_controller,
                                          std::memory_order_relaxed);
#endif
    if (!has_connected_controller) {
      ++display_resolution_epoch_;
      // Serialize recovery with privacy admission on a concurrent reconnect.
      privacy_.Disconnected();
      if (managed_host_frontend_) privacy_.CaptureChanged(false);
    }
  }
  clipboard_.ForgetWeb(remote_id);
  ReleaseIncomingMicrophone(remote_id);
  if (has_connected_controller) {
    remote_client_id_ = remaining_controller_id;
    return;
  }

  LOG_INFO("Last remote controller disconnected; recovering privacy, reason={}",
           reason ? reason : "unknown");
  is_server_mode_ = false;
  devices_.StopSpeakerCapturer();
  start_mouse_controller_ = false;
  remote_client_id_.clear();
  audio_capture_ = false;
}

void GuiRuntime::HandleScreenLock() {
  // Serialize request consumption with incoming admission so a reconnect
  // cancels a pending lock before it can interrupt the new controller.
  std::unique_lock lock(connection_status_mutex_);
  if (!disconnect_lock_.TakeRequest(config_center_->IsLockOnDisconnect()))
    return;
  // Restore while the interactive desktop is still available. This forced
  // path does not reacquire connection_status_mutex_.
  RestoreHostDisplayResolutions(true);
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  const int delay = config_center_->GetLockOnDisconnectDelay();
  if (delay < 0) {
    LOG_INFO("Screen lock after disconnect is disabled");
  } else if (delay == 0) {
    if (LockScreen()) LOG_INFO("Requested screen lock after last controller disconnected");
  } else {
    pending_lock_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(delay);
    pending_lock_armed_ = true;
    LOG_INFO("Screen lock scheduled in {}s unless a controller reconnects", delay);
  }
#endif
}

int GuiRuntime::RequestSingleDevicePresence(const std::string& remote_id,
                                            const char* password,
                                            bool remember_password) {
  if (!IdConnectionsAllowed() || !signal_connected_ || !peer_) {
    return -1;
  }

  {
    std::lock_guard<std::mutex> lock(pending_presence_probe_mutex_);
    pending_presence_probe_ = true;
    pending_presence_result_ready_ = false;
    pending_presence_online_ = false;
    pending_presence_probe_started_at_ = std::chrono::steady_clock::now();
    pending_presence_remote_id_ = remote_id;
    pending_presence_password_ = password ? password : "";
    pending_presence_remember_password_ = remember_password;
  }

  const auto s = BuildDevicePresenceRequest(
                     client_id_, recent_connection_ids_, false, remote_id,
                     gallery_presence_ids_)
                     .dump();

  int ret = PeerSendSignalMessage(peer_, s.data(), s.size());
  if (ret != 0) {
    std::lock_guard<std::mutex> lock(pending_presence_probe_mutex_);
    pending_presence_probe_ = false;
    pending_presence_result_ready_ = false;
    pending_presence_online_ = false;
    pending_presence_remote_id_.clear();
    pending_presence_password_.clear();
    pending_presence_remember_password_ = false;
  }

  return ret;
}

bool GuiRuntime::CanRegisterDevice() {
  if (!IdConnectionsAllowed() || signal_connected_ || !peer_ ||
      !config_center_->IsSelfHosted()) return false;
  {
    std::lock_guard lock(password_change_mutex_);
    if (password_change_pending_ || credential_recovery_in_progress_) return false;
  }
#ifdef _WIN32
  if (managed_host_frontend_)
    return local_host_status_.values.value("identity_rejected", false);
#endif
  return peer_events_ && peer_events_->Login().IdentityRejected();
}

int GuiRuntime::ForceSignalReconnect(bool register_device) {
  if (!IdConnectionsAllowed()) return -1;
  if (!peer_) {
    LOG_WARN("Signal reconnect requested with no connection peer");
    return -1;
  }
  if (register_device && (!CanRegisterDevice() || HasActiveSession())) return -1;
#ifdef _WIN32
  if (managed_host_frontend_) {
    if (local_reconnect_deadline_) return 0;
    nlohmann::json message{{"op", "reconnect"}, {"request", ++local_reconnect_request_}};
    if (register_device) {
      message["op"] = "register_device";
      message["device"] = std::string(client_id_);
      message["server"] = config_center_->GetSignalServerHost();
      message["port"] = config_center_->GetSignalServerPort();
    }
    if (!SendLocalHostCommand(std::move(message))) {
      if (register_device || !local_host_) return -1;
      // The service can have stopped since GUI startup. Keep one ordinary
      // retry for the next authenticated pipe and keep SCM calls off the UI.
      local_reconnect_on_attach_ = true;
      local_host_->Reconnect();
      session_cleanup_queue_.PostTask([] { StartCrossDeskService(); });
    }
    local_reconnect_deadline_ = GetTickCount64() + 10000;
    return 0;
  }
#endif
  if (register_device && !peer_events_->Login().RequestRegistration()) return -1;
  const int result = PeerReconnectSignal(peer_);
  if (register_device && result != 0) peer_events_->Login().CancelRegistration();
  return result;
}

void GuiRuntime::CloseRemoteSession(std::shared_ptr<RemoteSession> props) {
  if (!props) return;
  if (microphone_target_ == props) StopMicrophone();
  if (props->lan_session_ && !props->lan_session_->closing) {
    if (lan_) lan_->Close(props->lan_session_);
    return;
  }
  if (props->closing_.exchange(true)) return;
  MuteRemoteAudio(props);
  if (props->peer_events_) {
    props->peer_events_->StopAccepting();
    transfers_.Cancel(props->peer_events_.get());
  }
  props->connection_established_ = false;
  props->streaming_ = false;
  props->connection_status_.store(MiniRtcConnectionStatus::MiniRtcConnectionClosed);
  std::shared_ptr<std::vector<unsigned char>> frame_snapshot;
  int video_width = 0;
  int video_height = 0;
  const bool save_preview = config_center_->IsSaveRemotePreviews();
  if (save_preview) {
    std::lock_guard<std::mutex> lock(props->video_frame_mutex_);
    frame_snapshot = props->front_frame_;
    video_width = props->video_width_;
    video_height = props->video_height_;
    if ((!frame_snapshot || frame_snapshot->empty()) &&
        props->thumbnail_frame_ && !props->thumbnail_frame_->empty()) {
      frame_snapshot = props->thumbnail_frame_;
      video_width = props->thumbnail_width_;
      video_height = props->thumbnail_height_;
    }
  }
  auto native_renderer = props->GetVideoRenderer();
  if (save_preview && (!frame_snapshot || frame_snapshot->empty()) &&
      native_renderer) {
    auto native_snapshot = std::make_shared<std::vector<unsigned char>>();
    if (native_renderer->CopyLatestNv12(props->remote_id_,
                                        native_snapshot.get(), &video_width,
                                        &video_height)) {
      frame_snapshot = std::move(native_snapshot);
    }
  }

  if (native_renderer) {
    native_renderer->DiscardStream(props->remote_id_);
    NotifyVideoFrameReady(*props);
  }

  MiniRtcPeerPtr* peer = nullptr;
  {
    // Audio/clipboard senders hold a shared map lock while using this pointer.
    std::unique_lock lock(remote_sessions_mutex_);
    peer = std::exchange(props->peer_, nullptr);
  }
  HostPlatform platform;
  {
    std::lock_guard lock(props->remote_version_mutex_);
    platform = props->recent_platform_;
  }
  const auto queued_at = std::chrono::steady_clock::now();
  const auto peer_closed = peer && !props->lan_session_
      ? QueueIdPeerClose(peer, props->peer_events_, props->remote_id_)
      : std::shared_future<void>{};
  session_cleanup_tasks_[props->remote_id_] = session_cleanup_queue_.PostTask(
      [props, peer_closed, frame_snapshot, video_width, video_height, platform,
       thumbnail = props->history_store_, queued_at]() mutable {
        if (peer_closed.valid()) peer_closed.get();
        else if (props->peer_events_) props->peer_events_->Deactivate();
        if (thumbnail && props->was_connected_) {
          const char* nv12 = frame_snapshot && !frame_snapshot->empty()
              ? reinterpret_cast<const char*>(frame_snapshot->data()) : nullptr;
          const auto direct = props->lan_session_;
          const Thumbnail::LanTarget target =
              direct ? Thumbnail::LanTarget{direct->target.address,
                                            direct->target.port,
                                            direct->channel->peer_fingerprint}
                     : Thumbnail::LanTarget{};
          const auto& record_id = props->DeviceRecordId();
          if (thumbnail->SaveToThumbnail(
                  nv12, video_width, video_height, record_id,
                  props->remote_host_name_,
                  props->remember_password_ ? props->remote_password_ : "",
                  platform, direct ? &target : nullptr, props->history_generation_) != 0) {
            LOG_ERROR("Failed to save recent connection");
          }
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - queued_at).count();
        LOG_INFO("Session cleanup completed in {} ms", elapsed);
      });
}

void GuiRuntime::CloseServerController(const std::string& remote_id) {
  if (remote_id.rfind("lan/", 0) == 0) {
    std::shared_ptr<lan::Session> session;
    {
      std::shared_lock lock(remote_sessions_mutex_);
      if (auto it = lan_controllers_.find(remote_id);
          it != lan_controllers_.end())
        session = it->second.session;
    }
    if (session && lan_) lan_->Close(session);
    return;
  }
  if (!peer_ || remote_id.empty() || controller_cleanup_tasks_.count(remote_id))
    return;
  controller_cleanup_tasks_[remote_id] = session_cleanup_queue_.PostTask(
      [peer = peer_, transmission_id = std::string(client_id_), remote_id] {
        if (PeerDisconnectPeerConnection(peer, transmission_id.c_str(),
                                     remote_id.c_str()) != 0) {
          LOG_WARN("Could not queue controller disconnect notification");
        }
      });
}

void GuiRuntime::CloseConnectionPeer(const char* reason) {
  // 诊断用：记录是谁要求关闭信令连接，便于定位周期性断开。
  LOG_INFO("CloseConnectionPeer reason={}", reason ? reason : "nullptr");
  if (!peer_) {
    announcements_.Reset();
    return;
  }
  {
    std::lock_guard lock(controller_trust_mutex_);
    std::erase_if(controller_trust_, [this](const auto& item) {
      return item.second.events == peer_events_.get();
    });
  }
  peer_events_->StopAccepting();
  transfers_.Cancel(peer_events_.get());
  announcements_.Reset();
  std::vector<std::string> controllers;
  {
    std::shared_lock lock(connection_status_mutex_);
    for (const auto& [id, status] : connection_status_)
      if (id.rfind("lan/", 0) != 0) controllers.push_back(id);
  }
  for (const auto& id : controllers)
    HandleServerControllerDisconnected(id, "peer_closed");
#ifdef _WIN32
  {
    std::lock_guard lock(local_host_state_mutex_);
    mirrored_controllers_.clear();
    detached_mirror_history_.clear();
    local_controller_info_.clear();
    local_host_status_.controllers_dirty = true;
  }
#endif
  signal_connected_ = false;
  device_presence_cache_.SetSignalConnected(false);
  signal_status_ = MiniRtcSignalStatus::MiniRtcSignalClosed;
  MiniRtcPeerPtr* peer;
  {
    std::unique_lock lock(remote_sessions_mutex_);
    peer = std::exchange(peer_, nullptr);
  }
  // The same serial queue also owns outstanding controller disconnects, so
  // these finish before the shared peer is destroyed.
  connection_peer_cleanup_ = QueueIdPeerClose(peer, peer_events_, client_id_);
}

void GuiRuntime::TickPendingLock() {
  if (!pending_lock_armed_) return;
  {
    std::shared_lock lock(connection_status_mutex_);
    if (!connection_status_.empty()) {
      pending_lock_armed_ = false;
      LOG_INFO("Pending screen lock cancelled: a controller reconnected");
      return;
    }
  }
  const auto fired = std::chrono::steady_clock::now();
  if (fired < pending_lock_deadline_) return;
  pending_lock_armed_ = false;
  // 记录"实际比计划晚了多少"：重负载下主循环会被拖，光看"执行了"分不清是
  // 定时不准还是锁屏 API 慢。
  const auto late_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           fired - pending_lock_deadline_)
                           .count();
  if (LockScreen()) {
    LOG_INFO("Screen lock executed after the grace period (late by {} ms)",
             late_ms);
  }
}

void GuiRuntime::CloseAllRemoteSessions() {
  CloseConnectionPeer("close-all-sessions");
  is_client_mode_ = false;
  pending_reconnects_.clear();
  std::vector<std::shared_ptr<RemoteSession>> sessions;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [id, props] : remote_sessions_) sessions.push_back(props);
  }
  for (const auto& props : sessions) CloseRemoteSession(props);
  {
    std::unique_lock lock(remote_sessions_mutex_);
    remote_sessions_.clear();
  }
}

void GuiRuntime::HandleSessionCleanup() {
  transfers_.Poll();
  PollIdPeerCloses();
  auto completed = [](auto& task) {
    if (!task.valid() || task.wait_for(std::chrono::seconds(0)) !=
                             std::future_status::ready) return false;
    try {
      task.get();
    } catch (const std::exception& error) {
      LOG_ERROR("Connection cleanup failed: {}", error.what());
    }
    task = {};
    return true;
  };
  completed(connection_peer_cleanup_);
  for (auto it = controller_cleanup_tasks_.begin();
       it != controller_cleanup_tasks_.end();) {
    if (completed(it->second)) it = controller_cleanup_tasks_.erase(it);
    else ++it;
  }
  // 连接看门狗：切网后 ICE 收集可能永远不完成，UI 会一直停在"正在收集候选
  // 地址"。超过 12 秒没有结果就主动收尾，让界面回归可操作状态。
  {
    constexpr int64_t kConnectWatchdogMs = 12000;
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::vector<std::shared_ptr<RemoteSession>> stalled;
    {
      std::shared_lock lock(remote_sessions_mutex_);
      for (auto& [id, props] : remote_sessions_) {
        if (!props) continue;
        const int64_t started = props->connect_started_ms_.load();
        if (started <= 0 || now_ms - started < kConnectWatchdogMs) continue;
        const auto status = props->connection_status_.load();
        if (status != MiniRtcConnectionStatus::MiniRtcConnectionConnecting &&
            status != MiniRtcConnectionStatus::MiniRtcConnectionGathering)
          continue;
        stalled.push_back(props);
      }
    }
    for (const auto& props : stalled) {
      LOG_WARN("Connect watchdog: [{}] stuck in connecting for {} ms, aborting",
               props->remote_id_, now_ms - props->connect_started_ms_.load());
      props->connect_started_ms_.store(0);
      // 走正常状态分发通道，不在运行时层伪造失败状态（守卫测试禁止）。
      if (auto* handler = props->peer_events_.get()) {
        handler->ApplyConnectionStatus(
            MiniRtcConnectionStatus::MiniRtcConnectionFailed, props->remote_id_);
      }
      CloseRemoteSession(props);
    }
  }

  // 掉线/切网自动恢复：把请求转成"销毁 + 等待 + 全新重建"计划。
  {
    std::vector<std::shared_ptr<RemoteSession>> requested;
    {
      std::shared_lock lock(remote_sessions_mutex_);
      for (auto& [id, props] : remote_sessions_) {
        if (!props || !props->auto_reconnect_requested_.exchange(false)) continue;
        if (props->auto_reconnect_allowed_.load() && !props->closing_.load())
          requested.push_back(props);
      }
    }
    for (const auto& props : requested) {
      const std::string id = props->remote_id_;
      auto& plan = relaunch_plans_[id];
      if (plan.attempts >= kMaxRelaunchAttempts) {
        LOG_INFO("Auto relaunch gave up for [{}] after {} attempts", id,
                 plan.attempts);
        continue;
      }
      plan.password = props->remote_password_;
      plan.remember_password = true;
      plan.background = props->wall_managed_;
      plan.attempts += 1;
      // 退避：3s / 6s / 9s，给系统和网络时间切到新接口。
      plan.due = std::chrono::steady_clock::now() +
                 std::chrono::seconds(3 * plan.attempts);
      LOG_INFO("Auto relaunch scheduled for [{}] attempt {}/{} in {}s", id,
               plan.attempts, kMaxRelaunchAttempts, 3 * plan.attempts);
      CloseRemoteSession(props);
      {
        std::unique_lock lock(remote_sessions_mutex_);
        remote_sessions_.erase(id);
      }
    }
  }
  // 到期的计划：全新建连（ConnectTo 会创建新的 peer 与信令登录）。
  for (auto it = relaunch_plans_.begin(); it != relaunch_plans_.end();) {
    if (std::chrono::steady_clock::now() < it->second.due) {
      ++it;
      continue;
    }
    const std::string id = it->first;
    const auto plan = it->second;
    relaunch_plans_.erase(it++);
    LOG_INFO("Auto relaunch starting for [{}] (attempt {})", id, plan.attempts);
    ConnectTo(id, plan.password.c_str(), plan.remember_password, false,
              plan.background);
  }

  // ICE 抖动超时：10 秒内没恢复才真正重建会话。
  {
    constexpr int64_t kRecoveryGraceMs = 10000;
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::vector<std::shared_ptr<RemoteSession>> expired;
    {
      std::shared_lock lock(remote_sessions_mutex_);
      for (auto& [id, props] : remote_sessions_) {
        if (!props) continue;
        const int64_t since = props->disconnected_since_ms_.load();
        if (since <= 0 || now_ms - since < kRecoveryGraceMs) continue;
        // 只有"断开之后又收到过生命迹象"才算自愈。旧逻辑仅凭状态仍是
        // Connected 就清掉计时器，可这正是没有收到 Connected 事件的僵尸
        // 会话的样子：计时器被清零，此后永远不再超时，会话记录烂在表里，
        // HasActiveSession() 于是永久为真（自动更新被无限推迟）。
        const bool recovered = gui_detail::RecoveredAfterDisconnect(
            props->connection_status_.load() ==
                MiniRtcConnectionStatus::MiniRtcConnectionConnected,
            since, props->last_activity_ms_.load());
        if (recovered) {
          props->disconnected_since_ms_.store(0);
          continue;
        }
        expired.push_back(props);
      }
    }
    for (const auto& props : expired) {
      LOG_INFO("[{}] ICE did not recover within {} ms, rebuilding session",
               props->remote_id_, kRecoveryGraceMs);
      props->disconnected_since_ms_.store(0);
      props->auto_reconnect_requested_.store(true);
    }
  }

  std::vector<std::pair<std::string, PendingReconnect>> reconnects;
  for (auto it = session_cleanup_tasks_.begin();
       it != session_cleanup_tasks_.end();) {
    if (it->second.wait_for(std::chrono::seconds(0)) !=
        std::future_status::ready) {
      ++it;
      continue;
    }
    try {
      it->second.get();
    } catch (const std::exception& error) {
      LOG_ERROR("Session cleanup failed");
      LOG_DEBUG("Session cleanup failed for [{}]: {}", it->first, error.what());
    }
    if (auto pending = pending_reconnects_.find(it->first);
        pending != pending_reconnects_.end()) {
      reconnects.emplace_back(pending->first, std::move(pending->second));
      pending_reconnects_.erase(pending);
    }
    it = session_cleanup_tasks_.erase(it);
    reload_recent_connections_ = true;
    recent_connection_image_save_time_ = 0;
  }
  for (const auto& [id, request] : reconnects) {
    ConnectTo(id, request.password.c_str(), request.remember_password, false,
              request.background);
  }
}

void GuiRuntime::WaitForSessionCleanup() {
  pending_reconnects_.clear();
  auto drain = [](auto& task) {
    if (!task.valid()) return;
    try {
      task.get();
    } catch (const std::exception& error) {
      LOG_ERROR("Connection cleanup failed: {}", error.what());
    }
  };
  drain(connection_peer_cleanup_);
  connection_peer_cleanup_ = {};
  for (auto& close : id_peer_closes_)
    if (close.completion.valid()) close.completion.wait();
  PollIdPeerCloses();
  for (auto& [id, task] : controller_cleanup_tasks_) drain(task);
  controller_cleanup_tasks_.clear();
  for (auto& [id, task] : session_cleanup_tasks_) {
    try {
      task.get();
    } catch (const std::exception& error) {
      LOG_ERROR("Session cleanup failed");
      LOG_DEBUG("Session cleanup failed for [{}]: {}", id, error.what());
    }
  }
  session_cleanup_tasks_.clear();
}

void GuiRuntime::ResetRemoteSessionResources(
    std::shared_ptr<RemoteSession> props) {
  props->net_traffic_stats_.Reset();
  props->received_video_stats_.Reset();
  {
    std::lock_guard lock(props->gallery_frame_mutex_);
    props->gallery_video_latency_->Reset();
    props->gallery_frame_timing_ = {};
  }
  {
    std::lock_guard<std::mutex> lock(props->video_frame_mutex_);
    LogVideoFrameDiagnostics(props->remote_id_, props->video_latency_->Reset());
    props->video_frame_timing_ = {};
    props->front_frame_.reset();
    props->back_frame_.reset();
    props->thumbnail_frame_.reset();
    props->thumbnail_width_ = 0;
    props->thumbnail_height_ = 0;
    props->background_snapshot_time_ = {};
    props->video_width_ = 0;
    props->video_height_ = 0;
    props->video_size_ = 0;
    props->render_rect_dirty_ = true;
    props->stream_cleanup_pending_ = false;
  }
  {
    std::lock_guard<std::mutex> lock(props->remote_cursor_state_mutex_);
    props->remote_cursor_state_ = {};
    props->remote_cursor_state_received_ = false;
    props->cursor_presentation_ = {};
  }
}

std::shared_ptr<GuiRuntime::RemoteSession> GuiRuntime::FindRemoteSession(
    const std::string& remote_id) {
  if (remote_id.empty()) {
    return nullptr;
  }

  std::shared_lock lock(remote_sessions_mutex_);
  auto it = remote_sessions_.find(remote_id);
  if (it == remote_sessions_.end()) {
    if (remote_id.rfind("lan-", 0) == 0)
      for (const auto& [_, props] : remote_sessions_)
        if (!props->closing_ && props->lan_record_id_ == remote_id)
          return props;
    return nullptr;
  }
  return it->second;
}

int GuiRuntime::ConnectTo(const std::string& remote_id, const char* password,
                          bool remember_password, bool bypass_presence_check,
                          bool background) {
  if (!IdConnectionsAllowed()) return -1;
  // Do not recreate a failed peer or send another probe during a server cooldown.
  if (const auto current = FindRemoteSession(remote_id);
      current && current->connection_auth_.Get().retry_after > 0) {
    if (!background) connection_dialog_target_ = remote_id;
    if (!background) show_connection_status_window_ = true;
    current->rejoin_ = false;
    return 0;
  }
  if (session_cleanup_tasks_.count(remote_id)) {
    pending_reconnects_[remote_id] = {password ? password : "",
                                      remember_password, background};
    LOG_INFO("Reconnect queued until previous peer is destroyed");
    return 0;
  }
  // Wall requests, including deferred reconnects, must not replace the single
  // interactive presence probe. Join reports availability for each session.
  if (!background && !bypass_presence_check && !DetachedHostFrontend() && (!password || !*password) &&
      !device_presence_cache_.IsOnline(remote_id)) {
    int ret = RequestSingleDevicePresence(remote_id, password,
                                          remember_password);
    if (ret != 0 && DetachedHostFrontend()) {
      return ConnectTo(remote_id, password, remember_password, true);
    }
    if (ret != 0) {
      offline_warning_text_ =
          localization::device_offline[localization_language_index_];
      show_offline_warning_window_ = true;
      LOG_WARN("Presence probe failed, ret={}", ret);
    } else {
      LOG_INFO("Presence probe requested before connect");
    }
    return -1;
  }

  // A DeskHub request may bypass presence checks while a server switch is
  // draining the old peer. Its connection template still points at that server.
  if (!peer_) return -1;
  LOG_INFO("Connecting to remote device");
  LOG_DEBUG("Connect to [{}]", remote_id);
  if (!background) connection_dialog_target_ = remote_id;

  auto stale = FindRemoteSession(remote_id);
  bool exists = stale != nullptr;
  if (stale) {
    // A failed CreatePeer or a completed close can leave a session record
    // without a reusable peer. Recreate it instead of leaving the UI in
    // Connecting forever while JoinConnection has nothing to call.
    if (stale->peer_ == nullptr) {
      std::unique_lock lock(remote_sessions_mutex_);
      auto it = remote_sessions_.find(remote_id);
      if (it != remote_sessions_.end() && it->second == stale) {
        remote_sessions_.erase(it);
        exists = false;
        LOG_INFO("Recreating stale remote session before connect");
      }
    }
    if (exists && !stale->closing_.load() &&
        !stale->connection_established_) {
      const auto status = stale->connection_status_.load();
      if (status == MiniRtcConnectionStatus::MiniRtcConnectionDisconnected ||
          status == MiniRtcConnectionStatus::MiniRtcConnectionFailed ||
          status == MiniRtcConnectionStatus::MiniRtcConnectionClosed) {
        // The recreated session starts with an empty password; callers that
        // pass none expect the one stored by the previous attempt to be reused.
        const bool keep_stored_password = !password || !*password;
        pending_reconnects_[remote_id] = {
            keep_stored_password ? std::string(stale->remote_password_)
                                 : std::string(password),
            remember_password, background};
        CloseRemoteSession(stale);
        LOG_INFO("Reconnecting after terminal peer status {}",
                 static_cast<int>(status));
        return 0;
      }
    }
  }

  if (!exists) {
    MiniRtcPeerPtr* peer_to_init = nullptr;
    std::string local_id;

    {
      std::unique_lock unique_lock(remote_sessions_mutex_);
      if (remote_sessions_.find(remote_id) == remote_sessions_.end()) {
        remote_sessions_[remote_id] = std::make_shared<RemoteSession>();
        auto props = remote_sessions_[remote_id];
        props->history_store_ = thumbnail_;
        props->history_generation_ = thumbnail_->RecordGeneration(remote_id);
        props->local_id_ = "C-" + std::string(client_id_);
        props->remote_id_ = remote_id;
        props->device_preference_key_ = nlohmann::json::array({"signal",
            config_center_->GetSignalServerHost(), config_center_->GetSignalServerPort(),
            remote_id}).dump();
        props->wall_managed_ = background;
        props->stream_window_open_ = !background;
        props->control_mouse_ = !background;
        props->enable_mouse_control_ = !background;
        props->audio_capture_button_pressed_ = !background;
        memcpy(&props->params_, &params_, sizeof(MiniRtcParams));
        props->params_.user_id = props->local_id_.c_str();
        props->params_.on_receive_video_frame = PeerEventHandler::OnReceiveVideoBuffer;
        props->peer_events_ = std::make_shared<PeerEventHandler>(*this);
        props->params_.user_data = props->peer_events_.get();
        props->peer_ = MiniRtcCreatePeerWithVideoCodec(
            &props->params_, dll_log_path_.c_str(), preferred_video_codec_);

        props->connection_status_.store(MiniRtcConnectionStatus::MiniRtcConnectionConnecting);
        if (!background) show_connection_status_window_ = true;

        if (!props->peer_) {
          LOG_INFO("Create peer instance failed");
          return -1;
        }

        MiniRtcAddAudioStream(props->peer_, props->audio_label_.c_str());
        MiniRtcAddAudioStream(props->peer_, kMicrophoneStream);
        MiniRtcAddDataStream(props->peer_, props->data_label_.c_str(), false);
        MiniRtcAddDataStream(props->peer_, props->mouse_label_.c_str(), true);
        MiniRtcAddDataStream(props->peer_, props->keyboard_label_.c_str(), true);
        MiniRtcAddDataStream(props->peer_, props->control_data_label_.c_str(), true);
        MiniRtcAddDataStream(props->peer_, props->file_label_.c_str(), true);
        MiniRtcAddDataStream(props->peer_, props->file_feedback_label_.c_str(), true);
        MiniRtcAddDataStream(props->peer_, props->clipboard_label_.c_str(), true);
        MiniRtcAddDataStream(props->peer_, kClipboardFilesStream, true);

        props->connection_status_.store(MiniRtcConnectionStatus::MiniRtcConnectionConnecting);

        peer_to_init = props->peer_;
        local_id = props->local_id_;
      }
    }

    if (peer_to_init) {
      LOG_INFO("Create peer instance successful");
      LOG_DEBUG("Local peer id: [{}]", local_id);
      MiniRtcInit(peer_to_init);
      LOG_INFO("Peer initialization finished");
    }
  }

  int ret = -1;
  auto props = FindRemoteSession(remote_id);
  if (!props || props->closing_) return -1;
  if (background) {
    // This also covers reusing a foreground connection that is awaiting auth.
    props->wall_managed_ = true;
    MuteRemoteAudio(props);
  } else {
    props->stream_window_open_ = true;
  }
  if (!props->connection_established_) {
    if (!background) show_connection_status_window_ = true;

    props->remember_password_ = remember_password;
    if (password && *password &&
        strcmp(password, props->remote_password_) != 0) {
      strncpy(props->remote_password_, password,
              sizeof(props->remote_password_) - 1);
      props->remote_password_[sizeof(props->remote_password_) - 1] = '\0';
    }

    // Ask locally before Join; an empty-password round trip is no longer needed.
    if (!props->connection_auth_.Begin(props->remote_password_)) {
      props->rejoin_ = false;
      return 0;
    }
    props->connection_status_.store(MiniRtcConnectionStatus::MiniRtcConnectionConnecting);
    std::string remote_id_with_pwd = remote_id + "@" + props->remote_password_;
    if (props->peer_) {
      ret = MiniRtcJoinConnection(props->peer_, remote_id_with_pwd.c_str());
      if (0 == ret) {
        props->rejoin_ = false;
      } else {
        props->rejoin_ = true;
        need_to_rejoin_ = true;
      }
    }
  }

  return 0;
}
}  // namespace crossdesk
