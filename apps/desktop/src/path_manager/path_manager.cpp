#include "path_manager.h"

#include "data_migration.h"

#if defined(_WIN32)
#include <windows.h>
#endif

#include <algorithm>
#include <cctype>
#include <clocale>
#include <cstdlib>
#include <fstream>
#include <mutex>

#include "platform/path_backend.h"
#include "rd_log.h"

#ifndef CROSSDESK_PORTABLE
#define CROSSDESK_PORTABLE 0
#endif

namespace {

#if CROSSDESK_PORTABLE
std::filesystem::path GetPortableRootPath() {
  std::filesystem::path executable_dir =
      crossdesk::platform::GetExecutableDirectory();
  if (!executable_dir.empty()) return executable_dir;

  std::error_code error;
  const std::filesystem::path current =
      std::filesystem::current_path(error);
  return error ? std::filesystem::path(".") : current;
}
#endif

}  // namespace

namespace crossdesk {

namespace {

// 品牌名：数据目录、日志目录都用它。
constexpr const char* kBrandName = "6glive desk";
// 旧品牌名：只用于一次性数据迁移。
constexpr const char* kLegacyName = "CrossDesk";

// 迁移开关：优先看环境变量，其次看旧目录下的 config.ini。
// 环境变量在"服务拉起 GUI"这条链路上不可靠（子进程拿不到调用方的环境），
// 配置文件才是 GUI / 宿主 / 子进程都能看到的唯一真源。
bool MigrationEnabledFromConfigOrEnv() {
  if (const char* env = std::getenv("CROSSDESK_DATA_MIGRATION");
      env && (env[0] == '1' || env[0] == 'y' || env[0] == 'Y')) {
    return true;
  }
  std::error_code ec;
  const auto legacy_cache = platform::GetCachePath("CrossDesk");
  std::ifstream config(legacy_cache / "config.ini");
  if (!config) return false;
  std::string line;
  while (std::getline(config, line)) {
    const auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = line.substr(0, eq);
    std::string value = line.substr(eq + 1);
    const auto trim = [](std::string& s) {
      const auto not_space = [](unsigned char c) { return !std::isspace(c); };
      s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
      s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    };
    trim(key);
    trim(value);
    if (key == "data_migration") {
      return value == "1" || value == "true" || value == "yes";
    }
  }
  return false;
}

// 迁移互斥：GUI 与服务宿主可能同时启动，避免两个进程同时迁移。
class NamedMutex {
 public:
#if defined(_WIN32)
  explicit NamedMutex(const char* name) {
    handle_ = ::CreateMutexA(nullptr, FALSE, name);
    locked_ = handle_ != nullptr &&
              ::WaitForSingleObject(handle_, 1500) == WAIT_OBJECT_0;
  }
  ~NamedMutex() {
    if (locked_ && handle_) ::ReleaseMutex(handle_);
    if (handle_) ::CloseHandle(handle_);
  }
#else
  explicit NamedMutex(const char*) : locked_(true) {}
  ~NamedMutex() = default;
#endif
  bool Locked() const { return locked_; }

 private:
#if defined(_WIN32)
  void* handle_ = nullptr;
#endif
  bool locked_ = false;
};

// 迁移结果写文件（此时日志系统还没初始化，不能调用 LOG_*）。
void WriteMigrationLog(const std::filesystem::path& root,
                       const std::string& line) {
  std::error_code ec;
  std::filesystem::create_directories(root, ec);
  std::ofstream log(root / "data-migration.log", std::ios::app);
  if (log) log << line << '\n';
  // 目标目录建不出来时（ACL/权限问题），退回到 LocalAppData 下固定位置，
  // 保证失败原因一定落盘——否则线上只剩"什么都没发生"。
  if (!log) {
    std::error_code fallback_ec;
    const auto fallback_root = platform::GetLogPath("6glive-migration").parent_path();
    std::filesystem::create_directories(fallback_root, fallback_ec);
    std::ofstream fallback(fallback_root / "data-migration.log", std::ios::app);
    if (fallback) {
      fallback << "root=" << root.string() << " create_ec=" << ec.message()
               << " | " << line << '\n';
    }
  }
}

// 旧目录存在、新目录不存在时整树复制（skip_existing，永不删除旧数据）。
void CopyDirectoryIfMissing(const std::filesystem::path& from,
                            const std::filesystem::path& to) {
  if (from.empty() || to.empty()) return;
  std::error_code error;
  if (from == to) return;
  if (!std::filesystem::is_directory(from, error)) return;
  if (std::filesystem::exists(to, error)) return;
  std::filesystem::create_directories(to.parent_path(), error);
  std::filesystem::copy(from, to,
                        std::filesystem::copy_options::recursive |
                            std::filesystem::copy_options::skip_existing,
                        error);
  // 这里不能调用 LOG_*：日志系统尚未初始化，提前调用会把 logger 固化到默认目录。
  // 统一写到新目录下的 data-migration.log，排查时直接看文件。
  std::ofstream log(to.parent_path() / "data-migration.log", std::ios::app);
  if (log) {
    log << (error ? "failed " : "ok ") << from.string() << " -> "
        << to.string();
    if (error) log << " (" << error.message() << ")";
    log << std::endl;
  }
}

}  // namespace

PathManager::PathManager(const std::string& app_name)
    : app_name_(app_name), dir_name_(app_name) {
  // 诊断：确认构造时的名字与开关状态（迁移不生效时就看这一行）。
  LOG_INFO("PathManager: app_name=[{}] dir_name=[{}] migration_env={}",
           app_name_, dir_name_,
           MigrationEnabledFromConfigOrEnv() ? "enabled" : "disabled");
  // 数据目录改名：默认关闭，设置 CROSSDESK_DATA_MIGRATION=1 才启用。
  // 迁移用 private_file::Read/Write 逐文件重写（新文件天生带私有 ACL），
  // 任一步失败就继续用旧目录，旧文件永不删除。
  if (dir_name_ == kLegacyName) {
    if (MigrationEnabledFromConfigOrEnv()) {
      std::string error;
      const auto old_roaming = platform::GetConfigPath(kLegacyName);
      const auto old_local = platform::GetLogPath(kLegacyName).parent_path();
      const auto new_roaming = platform::GetConfigPath(kBrandName);
      const auto new_local = platform::GetLogPath(kBrandName).parent_path();
      // 用命名互斥量串行化：GUI 与服务宿主可能同时启动。
      NamedMutex mutex("Global\\6glive-data-migration");
      const bool locked = mutex.Locked();
      if (!locked) {
        WriteMigrationLog(new_roaming, "skipped: another process is migrating");
      } else if (path_manager::MigrateUserData(old_roaming, old_local, new_roaming,
                                 new_local, &error)) {
        dir_name_ = kBrandName;
        WriteMigrationLog(new_roaming, "ok " + old_roaming.string() + " -> " +
                                           new_roaming.string());
      } else {
        WriteMigrationLog(new_roaming, "failed: " + error);
      }
    }
  }
  (void)sizeof(&CopyDirectoryIfMissing);
#if defined(_WIN32) && CROSSDESK_PORTABLE
  // Older Windows versions ignore the UTF-8 manifest. Initialize each static
  // CRT (including the WGC plug-in's) before converting portable paths.
  static std::once_flag path_encoding;
  std::call_once(path_encoding, [] { std::setlocale(LC_CTYPE, ".UTF8"); });
#endif
}

std::filesystem::path PathManager::GetConfigPath() {
#if CROSSDESK_PORTABLE
  return GetPortableRootPath() / "data";
#else
  return platform::GetConfigPath(dir_name_);
#endif
}

std::filesystem::path PathManager::GetCachePath() {
#if CROSSDESK_PORTABLE
  return GetPortableRootPath() / "data";
#else
  return platform::GetCachePath(dir_name_);
#endif
}

std::filesystem::path PathManager::GetLogPath() {
#if CROSSDESK_PORTABLE
  return GetPortableRootPath() / "logs";
#else
  return platform::GetLogPath(dir_name_);
#endif
}

bool PathManager::CreateDirectories(const std::filesystem::path& path) {
  std::error_code error;
  const bool created = std::filesystem::create_directories(path, error);
  return !error && (created || std::filesystem::exists(path));
}

}  // namespace crossdesk
