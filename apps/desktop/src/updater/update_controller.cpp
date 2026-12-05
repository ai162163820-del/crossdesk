#include "updater/update_controller.h"
#include "updater/update_platform.h"
#include "common/filesystem_utf8.h"
#include "rd_log.h"

#include <app_version.h>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace crossdesk::updater {
namespace {
// 上一次更新装完了但没等到"启动确认"：只要当前程序已经是目标版本，就按成功
// 处理，清掉指针，而不是每次启动都弹"上次更新被中断"。
bool InstalledVersionMatches(const fs::path& job) {
  try {
    const auto request = nlohmann::json::parse(ReadText(job / "request.json"));
    const auto artifact = VerifyEnvelope(request.at("envelope").get<std::string>(),
                                         PublicKey(), PlatformKey(ExecutablePath()),
                                         "0.0.0");
    // 当前版本已经 >= 目标版本，说明这次更新其实落地了（只是可能没等到确认，
    // 或者指针是上一版留下的）。比"完全相等"更宽容，免得旧指针一直弹错。
    return !IsNewerVersion(BuildVersion(), artifact.version);
  } catch (const std::exception&) {
    return false;
  }
}
}  // namespace

Controller::Controller(fs::path cache) : cache_(std::move(cache)) {
  // A previous result survives a restart. Incomplete jobs are never replayed.
  try {
    const auto previous = PathFromUtf8(ReadText(cache_ / "last-update", 32768));
    if (InstalledVersionMatches(previous)) {
      // 安装其实已经完成，只是上次没等到启动确认——自愈，别吓用户。
      // 必须先补写 started：更新助手要靠它确认"新程序起来了"，否则会判失败。
      WriteText(previous / "started", "started\n");
      fs::remove(cache_ / "last-update");
      return;
    }
    if (!fs::exists(previous / "result.json")) {
      state_ = State::Failed;
      error_ = "The previous update was interrupted. Download and retry.\n" + PathUtf8(previous);
      return;
    }
    const auto result = nlohmann::json::parse(ReadText(previous / "result.json"));
    if (!result.value("success", false)) {
      state_ = State::Failed;
      error_ = result.value("error", std::string("Update did not complete")) +
               "\n" + PathUtf8(previous);
    } else if (fs::exists(previous / "started")) {
      // Retire receipts confirmed by older clients too, before temporary
      // storage is cleaned by the OS and a successful update looks interrupted.
      fs::remove(cache_ / "last-update");
    }
  } catch (const std::exception&) {}
}
void Controller::ConfirmStartup() {
  try {
    const auto previous = PathFromUtf8(ReadText(cache_ / "last-update", 32768));
    if (InstalledVersionMatches(previous)) {
      // 已经跑在目标版本上：补写启动确认并清掉指针。
      WriteText(previous / "started", "started\n");
      fs::remove(cache_ / "last-update");
      return;
    }
    const auto result = nlohmann::json::parse(ReadText(previous / "result.json"));
    if (!result.value("success", false)) return;
    const auto request = nlohmann::json::parse(ReadText(previous / "request.json"));
    const auto artifact = VerifyEnvelope(request.at("envelope").get<std::string>(), PublicKey(),
                                         PlatformKey(ExecutablePath()), "0.0.0");
    auto built = BuildVersion();
    if (!built.empty() && built[0] == 'v') built.erase(0, 1);
    if (artifact.version == built) {
      WriteText(previous / "started", "started\n");
      // Acknowledge the coordinator first. Successful startup no longer needs
      // a persistent pointer into a temporary job directory.
      fs::remove(cache_ / "last-update");
    }
  } catch (const std::exception&) {}
}
Controller::~Controller() {
  Cancel();
  if (pending_.valid()) {
    try {
      const auto prepared = pending_.get();
      WriteText(prepared / "cancel", "cancel\n");
    } catch (const std::exception&) {}
  }
}
bool Controller::Available(const std::string& envelope) const {
  if (checked_ && checked_envelope_ == envelope) return available_;
  checked_ = true;
  checked_envelope_ = envelope;
  available_ = false;
  try {
    const auto application = ExecutablePath();
    if (!SupportedInstallation(application)) return false;
    VerifyEnvelope(envelope, PublicKey(), PlatformKey(application), BuildVersion());
    available_ = true;
    return available_;
  } catch (const std::exception&) { return false; }
}
void Controller::Start(const std::string& envelope) {
  if (busy() || state_ == State::Ready) return;
  error_.clear();
  progress_ = 0;
  cancel_ = false;
  state_ = State::Downloading;
  try {
    pending_ = std::async(std::launch::async, [this, envelope] {
      const auto application = ExecutablePath();
      LOG_INFO("Update start: application={}", PathUtf8(application));
      if (!SupportedInstallation(application)) {
        LOG_WARN("Update rejected: installation not supported (registry InstallLocation missing)");
        throw std::runtime_error("Unsupported installation");
      }
      LOG_INFO("Update verifying envelope (current={})", BuildVersion());
      const auto artifact = VerifyEnvelope(envelope, PublicKey(), PlatformKey(application), BuildVersion());
      LOG_INFO("Update envelope ok: file={} url={}", artifact.filename, artifact.url);
      const auto job = PrivateDirectory();
      LOG_INFO("Update job directory: {}", PathUtf8(job));
      try {
        WriteText(job / "request.json", nlohmann::json{
            {"application", PathUtf8(application)}, {"envelope", envelope},
            {"restart_arguments", RestartArguments()}}.dump());
        LOG_INFO("Update downloading: {} -> {}", artifact.url, PathUtf8(job / artifact.filename));
        DownloadPackage(artifact, job / artifact.filename, progress_, cancel_);
        if (cancel_) throw std::runtime_error("Update cancelled");
        // 这里以前打印的是 progress_（0–100 的百分比），日志里的 "100 bytes"
        // 会让人误判下载不完整；改成真实字节数。
        LOG_INFO("Update downloaded: {} bytes",
                 static_cast<long long>(fs::file_size(job / artifact.filename)));
        // Relocate the coordinator so package installation can replace the
        // installed helper too. Its crypto/runtime dependencies are static.
        const auto helper = job / HelperPath(application).filename();
        fs::copy_file(HelperPath(application), helper);
        fs::permissions(helper, fs::perms::owner_all);
        Launch(helper, {"--coordinate", PathUtf8(job)});
        return job;
      } catch (...) {
        // Only this freshly created directory is owned by this worker.
        std::error_code ignored;
        fs::remove_all(job, ignored);
        throw;
      }
    });
  } catch (const std::exception& exception) {
    LOG_WARN("Update failed: {}", exception.what());
    error_ = exception.what();
    state_ = State::Failed;
  }
}
bool Controller::Poll(bool allow_install) {
  try {
    if (state_ == State::Downloading && pending_.valid() &&
        pending_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
      job_ = pending_.get();
      // POSIX readiness includes the system authorization dialog and staging
      // the verified package; keep the GUI available while the user approves.
      deadline_ = std::chrono::steady_clock::now() + std::chrono::minutes(5);
      state_ = State::Preparing;
    }
    if (state_ != State::Preparing) return false;
    if (cancel_) throw std::runtime_error("Update cancelled");
    if (fs::exists(job_ / "result.json")) {
      const auto result = nlohmann::json::parse(ReadText(job_ / "result.json"));
      throw std::runtime_error(result.value("error", std::string("Update preparation failed")));
    }
    if (fs::exists(job_ / "ready")) {
      if (!allow_install) {
        // 已下载并校验通过，但有会话在跑：保持准备态，等会话结束再提交。
        // 刷新超时，避免被当成"助手没准备好"。
        deadline_ = std::chrono::steady_clock::now() + std::chrono::minutes(5);
        return false;
      }
      WriteText(cache_ / "last-update", PathUtf8(job_));
      WriteText(job_ / "commit", "install\n");
      state_ = State::Ready;
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline_)
      throw std::runtime_error("Update helper did not become ready");
  } catch (const std::exception& exception) {
    const bool cancelled = cancel_.load();
    if (state_ == State::Preparing) Cancel();
    error_ = exception.what();
    // 异步下载失败原先只在界面里显示一行小字，日志里完全看不到原因。
    if (!cancelled) LOG_WARN("Update failed: {}", error_);
    state_ = cancelled ? State::Idle : State::Failed;
    if (cancelled) error_.clear();
  }
  return false;
}
void Controller::Cancel() {
  cancel_ = true;
  if (state_ == State::Preparing && !job_.empty()) {
    try { WriteText(job_ / "cancel", "cancel\n"); } catch (const std::exception&) {}
  }
}
}  // namespace crossdesk::updater
