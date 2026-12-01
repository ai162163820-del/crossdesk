#include "data_migration.h"

#include <array>
#include <fstream>
#include <system_error>
#include <vector>

#include "common/private_file.h"

namespace crossdesk::path_manager {
namespace {

// 需要迁移的数据文件（相对各自根目录）。锁文件、日志、*.bak-* 一律不迁移。
// 注意：数组大小必须与条目数一致，否则剩余元素是 nullptr，拼路径时直接崩溃。
constexpr std::array<const char*, 6> kRoamingFiles = {
    "lan/identity.json",
    "lan/certificate.pem",
    "lan/private-key.pem",
    "lan/password-key",
    "trusted-devices/identity.json",
    "trusted-devices/devices.json",
};

constexpr std::array<const char*, 6> kLocalFiles = {
    "cache/config.ini",
    "cache/account_session.bin",
    "cache/secure_cache_v3.enc",
    "cache/secure_cache_v2.enc",
    "cache/secure_cache.enc",
    "cache/deskhub.json.window",
};

constexpr const char* kMarkerName = "migration-v2.json";

void WriteMarker(const std::filesystem::path& marker, const std::string& line) {
  // 标记文件也必须带私有 ACL，否则会破坏整个目录"仅当前用户可访问"的约束。
  private_file::Write(marker, line + "\n");
}

bool SamePath(const std::filesystem::path& a, const std::filesystem::path& b) {
  if (a.empty() || b.empty()) return true;
  std::error_code ec;
  std::error_code ec2;
  return std::filesystem::weakly_canonical(a, ec) ==
         std::filesystem::weakly_canonical(b, ec2);
}

// 复制单个文件：读旧内容 → 用私有 ACL 写新文件 → 回读校验。
bool CopyOne(const std::filesystem::path& from, const std::filesystem::path& to,
             std::string* error) {
  if (!std::filesystem::is_regular_file(from)) return true;  // 源文件不存在：跳过
  std::error_code ec;
  if (std::filesystem::exists(to, ec)) return true;  // 已迁移过：不覆盖
  try {
    // protect_existing=true：目标目录若已存在（上次失败残留/父目录继承 ACL），
    // 也要把用户 ACL 重新收紧，否则新文件会继承到"用户+SYSTEM+管理员"。
    private_file::EnsureDirectory(to.parent_path());
    const std::string content = private_file::Read(from);
    private_file::Write(to, content);
    // 回读一次：私有 ACL 校验通过才算写对。
    private_file::Read(to);
  } catch (const std::exception& exception) {
    if (error) *error = std::string(to.string()) + " (from " + from.string() + "): " + exception.what();
    return false;
  }
  return true;
}

template <std::size_t N>
bool CopyList(const std::filesystem::path& old_root,
              const std::filesystem::path& new_root,
              const std::array<const char*, N>& files, std::string* error) {
  for (const char* relative : files) {
    if (!CopyOne(old_root / relative, new_root / relative, error)) return false;
  }
  return true;
}

bool HasMarker(const std::filesystem::path& new_root) {
  std::error_code ec;
  return std::filesystem::is_regular_file(new_root / kMarkerName, ec);
}

}  // namespace

bool MigrateDataRoot(const std::filesystem::path& old_root,
                     const std::filesystem::path& new_root,
                     std::string* error) {
  if (SamePath(old_root, new_root)) return true;
  if (HasMarker(new_root)) return true;
  std::error_code ec;
  if (!std::filesystem::is_directory(old_root, ec)) return true;  // 全新安装

  if (!CopyList(old_root, new_root, kRoamingFiles, error)) return false;
  if (!CopyList(old_root, new_root, kLocalFiles, error)) return false;

  // 只有全部成功才写标记，保证失败后下次启动会重试。
  // 标记文件只是"已迁移"的备忘：写不进去不应让整次迁移失败
  // （文件已按私有 ACL 复制完成，重复迁移靠"目标已存在"同样成立）。
  try {
    WriteMarker(new_root / kMarkerName,
                std::string("{\"from\":\"") + old_root.string() + "\",\"to\":\"" +
                    new_root.string() + "\"}");
  } catch (const std::exception& exception) {
    if (error) *error = std::string("marker(ignored): ") + exception.what();
  }
  return true;
}

bool MigrateUserData(const std::filesystem::path& old_roaming,
                     const std::filesystem::path& old_local,
                     const std::filesystem::path& new_roaming,
                     const std::filesystem::path& new_local,
                     std::string* error) {
  std::string first_error;
  if (!MigrateDataRoot(old_roaming, new_roaming, &first_error)) {
    if (error) *error = "roaming: " + first_error;
    return false;
  }
  if (!MigrateDataRoot(old_local, new_local, &first_error)) {
    if (error) *error = "local: " + first_error;
    return false;
  }
  return true;
}

}  // namespace crossdesk::path_manager
