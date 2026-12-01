#include "path_manager.h"

#include <clocale>
#include <fstream>
#include <mutex>

#include "platform/path_backend.h"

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
  // 数据目录改名暂缓：身份文件要求"只有当前用户可访问"的受限 ACL，
  // 复制出来的目录/文件带继承 ACL，会被 shared_identity 校验拒绝
  // （"private files must be accessible only by the current user"）。
  // 改名需要先用应用自己的私有 ACL 创建目录再迁移文件，留待后续版本。
  (void)kBrandName;
  (void)kLegacyName;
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
