/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _GUI_APPLICATION_H_
#define _GUI_APPLICATION_H_

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include <remote_action.h>

#include "application/signal_connection_indicator.h"
#include "rendering/video_geometry.h"
#include "runtime/cursor_state_provider.h"
#include "runtime/gui_runtime.h"
#include "version_checker/account_devices.h"

namespace crossdesk {

namespace account {
struct DevicesResult;
struct MessagesResult;
}

class UpdateChecker;
namespace updater { class Controller; }

// Slint application shell. GuiRuntime remains the owner of transport, media,
// device, clipboard, transfer and settings behavior.
class GuiApplication final : private GuiRuntime {
public:
  explicit GuiApplication(std::unique_ptr<ConfigCenter> config = nullptr);
  ~GuiApplication();

  int Run(bool login_launch = false);
#ifdef _WIN32
  int RunUnattended(void* stop_event, void* heartbeat);
#endif

private:
  struct SlintUi;
  struct StreamView;
  StreamView* FindStreamView(const std::string& id);
  struct CursorDeliveryState {
    CursorState last_sent{};
    bool has_sent = false;
    bool feedback_pending = false;
    std::chrono::steady_clock::time_point last_sent_time{};
  };

  // 记录「正在建立对等连接」开始时间，用于超时提示
  std::chrono::steady_clock::time_point pending_started_at_{};

  void InitializeLogger();
  bool InitializeSettings();
  void LoadHistoryWorkspace();
  bool InitializeSDL();
  void InitializeModules();
  void InitializeUi();
  void InitializeSystemTray();
  void PresentInitialMainWindow();
  void ShowMainWindow(const std::string& activation_token = {});
  bool MinimizeMainWindowToTray();
  void BindMainCallbacks(bool gallery_window = false);
  void BindTrustedDeviceCallbacks(bool gallery_window = false);
  void BindStreamCallbacks(StreamView& view);
  void Tick();
  void UpdateTickInterval();
#ifdef _WIN32
  void TickLocalHost();
  void PollHostPresence(uint64_t now);
  std::unique_ptr<ServiceQueryWorker> host_presence_worker_;
  uint64_t next_host_presence_query_ = 0;
  std::optional<bool> service_host_online_;
  bool service_host_in_other_session_ = false;
#endif
  void PollUpdateCheck();
  // 「更新内容」弹窗内容：优先服务端清单，离线时回退到嵌入的上游文案。
  void ApplyWelcomeReleaseNotes();
  void ExportDiagnosticLogs();
  void PollDiagnosticExport();
  void ShareLocalCursorState();
  bool RequestPasswordChange(const std::string &password);
  void HandlePasswordChangeResult();
  // 临时密码：登录成功后向服务端登记一次性密码，并在界面上显示倒计时。
  void RequestTempPassword();
  // 账号设备列表：登录门户并拉取同账号设备。
  void RequestAccountDevices(const std::string& email, const std::string& password);
  // 用本地保存的门户会话刷新会员信息与设备（启动时与面板打开时调用）。
  void RefreshAccountSession();
  void RenameAccountDevice(const std::string& device_id, const std::string& name);
  // 设备列表排序/筛选：保留完整列表，按当前模式重建模型。
  void RebuildAccountDevices();
  std::vector<crossdesk::account::Device> account_devices_all_;
  std::string account_local_id_;
  int account_device_sort_ = 0;
  int account_device_filter_ = 0;
  // 站内消息：拉取后台写给本账号的通知，并把已读回写门户。
  void RefreshAccountMessages();
  void MarkAccountMessagesRead();
  void ApplyAccountMessages(const crossdesk::account::MessagesResult& result);
  // 把一次门户查询的结果落到界面状态；由工作线程调用，内部切回 UI 线程。
  void ApplyAccountResult(const crossdesk::account::DevicesResult& result,
                          const std::string& fallback_email);
  // 会员区（胶囊 + 头像 + 面板）按当前语言与已保存的账号状态重绘。
  void SyncAccountPanel();
  void HandleTempPasswordState();
  void HandleCredentialRecovery();
  void SyncMainWindow();
  void ShowGalleryWindow();
  void CloseGalleryWindow();
  void SyncWindowGeometry(bool gallery_window);
  void ToggleGalleryFullscreen();
  void RestoreWindowGeometry(bool before_show = false,
                             bool gallery_window = false);
  void SyncGallery();
  void GalleryAction(const std::string& action, const std::string& value,
                     bool gallery_window = true);
  bool AddGalleryDevice(const std::string& id, const std::string& password,
                        const std::string& group, bool remember_password, bool direct = false);
  bool ImportGalleryRecent(const std::string& group);
  void DeviceGroupAction(const std::string& action, const std::string& value,
                         bool gallery_window);
  bool SaveDeviceGroups(const std::string& new_group, bool gallery_window);
  bool RenameGroup(const std::string& old_name, const std::string& new_name,
                   bool gallery_window);
  bool DeleteGroup(const std::string& name);
  void ReleasePressedInput(bool preserve_local_ui = false);
  void ReleasePressedMouseButtons();
  void ReleaseControl(bool preserve_local_ui = false);
  void SyncAudioPlayback();
  void SaveGalleryWindowState();
  void SyncAnnouncements();
  void SyncConnectionDialog();
  void SyncPlatformDialogs();
  void SyncStreamWindows();
  void InitializeStreamWindow(StreamView& view);
  void SyncStreamWindow(StreamView& view);
  void ShowStreamWindow(const std::shared_ptr<RemoteSession>& session);
#if defined(__APPLE__)
  void ShowWindowForDockReopen();
#endif
  void SyncStreamVideoFrame(StreamView& view, std::optional<double> timer_lateness_ms);
  void SyncSessionVideoStats();
  void ScheduleNextVideoFrame();
  void PresentPendingVideoFrame(std::optional<double> timer_lateness_ms = std::nullopt);
  // Posted from a decoder thread when a frame becomes presentable. Coalesces
  // multiple wakeups into one event-loop task so a busy UI cannot queue work
  // faster than it drains it.
  void RequestVideoPresent();
  void UpdateVideoFrameScheduler();
  void SyncStreamKeyboardFocus();
  bool RequestWindowFullscreen(StreamView& view);
  bool WindowFullscreenKeyDown();
  void SetStreamKeyboardFocus(StreamView& view, bool focused);
  bool AcceptStreamInput(StreamView& view);
  void SyncIncomingControllers();
  void SyncTrustedDevices();
  void SyncFileTransferNotifications();
  void SyncClipboardFileNotification();
  void OpenFileManager(const std::string& remote);
  std::string SessionDisplayName(const std::string& remote);
  void CancelFileTransfer(uint32_t file_id);
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  void SyncXWaylandWindowActivation();
#endif
  void UpdateLocalization();
  void ResetSettingsUi(bool gallery_window = false);
  void SyncMacosModifierSwapSetting();
  bool ValidateSelfHostedSettingsFromUi(bool gallery_window = false);
  bool SaveSettingsFromUi(bool gallery_window = false);
  bool PersistSettingsFromUi(bool gallery_window);
  void StopIdConnections();
  bool CanChangeIpOnlyPolicy() const;
  bool SaveIpOnlyPolicy(bool only);
  void SyncIpOnlyPolicyUi();
#if _WIN32
  uint64_t next_ip_only_conflict_check_ = 0;
  bool ip_only_conflict_ = false;
#endif
  void ApplySettingsFromConfig(bool reconnect);
#if _WIN32 && CROSSDESK_PORTABLE
  void CheckPortableWindowsService();
  void StartPortableWindowsServiceInstall();
  void JoinPortableWindowsServiceInstallThread();
#endif
  void ConnectFromUi(const std::string &remote_id);
  void DisconnectSession(const std::string &remote_id);
  void CloseDisconnectedSessions();
  void ResetPointerMotion();
  std::optional<VideoPoint> MapRemotePointer(RemoteSession& session, float x, float y);
  void SyncPointerShift(bool shift);
  void SendPointerInput(int button, int kind, float x, float y, bool shift);
  void SendScrollInput(float delta_x, float delta_y, float x, float y, bool shift);
  void SendKeyInput(const std::string &text, bool pressed, bool control,
                    bool alt, bool shift, bool meta);
  void Cleanup();

  void OpenFileDialog(const std::string& title,
                      std::function<void(std::string)> completion);
#if _WIN32
  void PollReceiveFolderDialog();
  void CancelReceiveFolderDialog();
#endif
  bool OpenUrl(const std::string &url);

  std::unique_ptr<SlintUi> ui_;
  std::unique_ptr<UpdateChecker> update_checker_;
#if CROSSDESK_HAS_UPDATER
  std::unique_ptr<updater::Controller> updater_;
  // 有远程会话时推迟安装：安装器会杀掉宿主进程，正在进行的会话会直接断掉。
  bool pending_update_install_ = false;
  std::string pending_update_envelope_;
#endif
  CursorStateProvider cursor_state_provider_;
  std::unordered_map<std::string, CursorDeliveryState>
      cursor_delivery_states_;
  uint32_t cursor_state_sequence_ = 0;
  std::chrono::steady_clock::time_point next_video_frame_time_{};
  std::chrono::steady_clock::time_point last_video_frame_gap_log_time_{};
  std::atomic<bool> video_present_queued_{false};
  std::atomic<bool> video_present_enabled_{false};
  SignalConnectionIndicator signal_connection_indicator_;
  // 会员区状态：plan_code 为空表示未登录；error_key 是待本地化的错误文案键。
  bool account_signed_in_ = false;
  // 一次请求在途时不再发起第二次（启动刷新与手动登录互斥）。
  bool account_busy_ = false;
  // 启动后只尝试恢复一次保存的门户会话。
  bool account_session_restored_ = false;
  // 面板打开期间定期刷新设备列表（另一台设备绑定/改名后本端要能跟上）。
  std::chrono::steady_clock::time_point account_panel_refresh_{};
  // 上一次写入界面的设备列表快照；内容不变时不重建模型，避免滚动位置被重置。
  std::string account_devices_snapshot_;
  std::string account_session_path_;
  // 站内消息：后台写给会员的通知，登录后按 5 分钟粒度拉取。
  struct AccountMessageRow {
    long long id = 0;
    std::string title;
    std::string body;
    std::string level;
    std::string date;
    bool read = false;
  };
  std::vector<AccountMessageRow> account_messages_;
  int account_unread_ = 0;
  bool account_messages_loaded_ = false;
  bool account_messages_busy_ = false;
  std::chrono::steady_clock::time_point account_messages_refresh_{};
  // 胶囊显示：本机机器名（无账号设备名时用）+ 账号里本机设备备注名 + 在线状态。
  std::string account_machine_name_;
  std::string account_local_bound_name_;
  bool account_online_ = false;
  bool account_online_known_ = false;
  std::string account_plan_code_;
  std::string account_email_;
  std::string account_initial_;
  std::string account_expiry_date_;
  std::string account_error_key_;
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  bool use_xwayland_gui_ = false;
  bool use_x11_custom_titlebar_ = false;
#endif
};

} // namespace crossdesk

#endif
