#include "application/gui_application.h"

#include <Windows.h>
#include <filesystem>
#include <fstream>
#include <SDL3/SDL.h>

#include "rd_log.h"
#include "unattended_config.h"
#include "shared_identity.h"
#include "platform/windows/winrt_apartment.h"

namespace crossdesk {

int GuiApplication::RunUnattended(void* stop_event, void* heartbeat) {
  // 诊断：不依赖日志系统，在宿主入口最前面留下痕迹（门店排查用，保留）。
  {
    std::error_code ec;
    std::filesystem::create_directories("C:\\ProgramData\\6glive desk", ec);
    std::ofstream trace("C:\\ProgramData\\6glive desk\\host-start.log", std::ios::app);
    if (trace) trace << "host entry pid=" << GetCurrentProcessId()
                     << " system=" << IsLocalSystemProcess()
                     << " unattended=" << IsUnattendedEnabled()
                     << " gui_present=" << SharedHostIdentity::GuiPresent() << "\n";
  }
  auto host_trace = [](const char* stage) {
    std::error_code ec;
    std::filesystem::create_directories("C:\\ProgramData\\6glive desk", ec);
    std::ofstream trace("C:\\ProgramData\\6glive desk\\host-start.log", std::ios::app);
    if (!trace) return;
    // 带时间戳：没有它只能靠顺序猜“锁屏/重启发生在哪一次启动之后”。
    std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char stamp[32]{};
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local);
    trace << "[" << stamp << "] stage=" << stage
          << " pid=" << GetCurrentProcessId() << std::endl;
  };
  host_trace("entry");
  if (!stop_event) { host_trace("no-stop-event"); return 1; }
  if (!IsLocalSystemProcess()) { host_trace("not-system"); return 1; }
  if (!RepairUnattendedDirectory(false)) { host_trace("prepare-dir-failed"); return 1; }
  host_trace("prepare-dir-ok");
  if (!IsUnattendedEnabled() && !SharedHostIdentity::GuiPresent()) {
    host_trace("no-unattended-no-gui");
    return 1;
  }
  unattended_host_ = true;
  host_trace("unattended-enabled");
  DWORD session = 0;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || session == 0) {
    host_trace("bad-session");
    return 1;
  }

  path_manager_ = std::make_unique<PathManager>("CrossDesk");
  std::string identity_error;
  shared_identity_ = SharedHostIdentity::AcquireHost(identity_error);
  if (!shared_identity_) {
    LOG_ERROR("Cannot acquire the unattended host identity: {}", identity_error);
    host_trace("identity-failed");
    return 1;
  }
  cache_path_ = shared_identity_->CachePath().string();
  const auto log_directory = UnattendedLogPath();
  if (log_directory.empty()) return 1;
  exec_log_path_ = log_directory.string();
  dll_log_path_ = exec_log_path_;
  InitializeLogger();
  LOG_INFO("Unattended host initialized in session {}", session);
  // Reconnect starts WGC on this main thread, whereas the first unlock can
  // start it on the capture recovery thread. Both need their own WinRT scope.
  ScopedWinRtApartment apartment;
  if (!apartment.ready()) return 1;
  config_center_ = std::make_unique<ConfigCenter>(cache_path_ + "/config.ini");
  InitializeTrustedDevices(shared_identity_->TrustedDevicesPath());
  if (config_center_->SetPrivacyScreen(false) != 0 ||
      config_center_->SetSaveRemotePreviews(false) != 0)
    return 1;
  if (!InitializeSettings()) return 1;

  // The transport and device controllers do not need a Slint window, an SDL
  // video driver, a tray icon, or a logged-in user's audio/clipboard session.
  if (!SDL_Init(SDL_INIT_EVENTS)) return 1;
  devices_.Initialize();
  local_host_ = std::make_shared<LocalHostChannel>(true);
  ULONGLONG next_heartbeat = 0;
  ULONGLONG next_status_check = 0;
  ULONGLONG next_status_heartbeat = 0;
  bool published_online = false;
  std::string published_identity;
  ULONGLONG next_peer_attempt = 0;
  host_trace("loop-enter");
  while (WaitForSingleObject(stop_event, 16) == WAIT_TIMEOUT) {
    HandleSessionCleanup();
    HandlePasswordChangeResult();
    HandleCredentialRecovery();
    TickLocalHost();
    const auto now = GetTickCount64();
    if (IdConnectionsAllowed() && !peer_ && now >= next_peer_attempt) {
      next_peer_attempt = now + 3000;
      if (CreateConnectionPeer() != 0) CloseConnectionPeer("unattended-failed");
      else signal_login_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    } else if (peer_ && !signal_connected_.load()) {
      // 宿主自己的登录看门狗：超时未连上就重建，避免永久离线。
      if (signal_login_deadline_ == std::chrono::steady_clock::time_point{}) {
        signal_login_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      } else if (std::chrono::steady_clock::now() > signal_login_deadline_ &&
                 signal_login_attempts_ < 3) {
        ++signal_login_attempts_;
        LOG_WARN("Host signal login timed out, retry {}/3", signal_login_attempts_);
        if (signal_login_attempts_ >= 3) {
          // 不再自动换设备号：身份重置会让账号绑定、别人收藏的连接、会员额度
          // 全部失效；而且 force_empty_identity_ 一旦置位就不会再用回缓存身份，
          // 每次重建 peer 都会重新注册一个新 ID（2026-11-28 实测连换三个号）。
          // 纯超时属于网络问题，保持同一身份继续重试；真身份失效由服务端拒绝。
          LOG_WARN("Host signal login keeps timing out; keeping device identity");
          signal_login_attempts_ = 0;
        }
        signal_login_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        CloseConnectionPeer("host-login-timeout");
      }
    } else if (signal_connected_.load()) {
      signal_login_attempts_ = 0;
      signal_login_deadline_ = {};
      // 连上就清掉“丢弃缓存身份”的标记，避免后续重连继续换号。
      force_empty_identity_ = false;
    }
    TickControllerTrust();
    // The GUI owns presence/announcement subscriptions on this transport.
    // Publishing an empty headless subscription would replace its device list.
    HandleScreenLock();
    // HandleScreenLock() only arms a delayed lock; the grace-period timer is
    // driven here. Without this the host never locked (30s default never fired).
    TickPendingLock();
    HandleWindowsServiceIntegration();
    devices_.UpdateInteractions();
    ShareLocalCursorState();
    if (heartbeat && now >= next_heartbeat) {
      SetEvent(heartbeat);
      next_heartbeat = now + 1000;
    }
    if (now >= next_status_check) {
      next_status_check = now + 250;
      const bool online = signal_connected_.load();
      const auto identity = settings_.ActiveIdentity();
      if (now >= next_status_heartbeat || online != published_online ||
          identity != published_identity) {
        std::string diagnostic;
        if (WriteUnattendedStatus(identity, online, session, &diagnostic)) {
          published_online = online;
          published_identity = identity;
          // The CLI expires samples at ten seconds and also checks the PID.
          next_status_heartbeat = now + 5000;
          if (!diagnostic.empty())
            LOG_WARN("Repaired machine identity directory permissions: {}", diagnostic);
        } else {
          next_status_check = now + 1000;
          LOG_WARN("Could not publish unattended host status: {}", diagnostic);
        }
      }
    }
    // 安装器替换了磁盘上的 exe，而我们还在跑旧镜像：主动退出，让服务用新
    // 二进制重新拉起宿主，避免“新界面 + 旧宿主”混合态（版本/行为不一致）。
    if (RunningImageReplacedOnDisk()) {
      LOG_WARN("Host binary was replaced on disk; exiting so the service restarts the new build");
      host_trace("binary-replaced");
      break;
    }
    // Pump native device messages without constructing an application window.
    MSG message{};
    for (unsigned count = 0;
         count < 64 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++count) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
  }

  // Quiesce network callbacks before destroying the controllers they use.
  remote_input_.Stop();
  CloseAllRemoteSessions();
  WaitForSessionCleanup();
  local_host_.reset();
  keyboard_.ReleaseAllRemotePressedKeys("unattended_host_exit");
  devices_.DestroyDevices();
  devices_.DestroyFactories();
  privacy_.Shutdown();
  HandleScreenLock();
  WriteUnattendedStatus(settings_.ActiveIdentity(), false, session);
  SDL_Quit();
  return 0;
}
}  // namespace crossdesk
