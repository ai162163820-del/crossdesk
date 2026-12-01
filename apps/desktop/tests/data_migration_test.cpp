/*
 * 数据目录迁移的独立验证：不依赖 GUI/服务，直接在临时目录上跑。
 * 覆盖：正常迁移、旧文件保留、幂等、私有 ACL 可通过读取校验。
 */

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "common/private_file.h"
#include "path_manager/data_migration.h"

namespace fs = std::filesystem;

namespace {

int failures = 0;

void Check(bool condition, const char* name) {
  std::printf("%s %s\n", condition ? "OK  " : "FAIL", name);
  if (!condition) ++failures;
}

void WritePlain(const fs::path& path, const std::string& text) {
  // 旧目录里的真实数据是"私有 ACL"的（应用自己写的），测试必须模拟这一点，
  // 否则 private_file::Read 读源文件就会失败——那是测试造的数据不对，不是迁移的问题。
  crossdesk::private_file::EnsureDirectory(path.parent_path(), true);
  crossdesk::private_file::Write(path, text);
}

}  // namespace

int main() {
  const fs::path base = fs::temp_directory_path() / "6glive-migration-test";
  std::error_code ec;
  fs::remove_all(base, ec);
  const fs::path old_root = base / "CrossDesk";
  const fs::path new_root = base / "6glive desk";

  // 旧目录：一个身份文件 + 一个设置文件 + 一个不该迁移的锁文件
  WritePlain(old_root / "lan" / "identity.json", "{\"id\":\"123\"}");
  WritePlain(old_root / "cache" / "config.ini", "[core]\nturn_mode=1\n");
  WritePlain(old_root / "lan" / "identity.json.lock", "");

  std::string error;
  const bool ok = crossdesk::path_manager::MigrateDataRoot(old_root, new_root, &error);
  Check(ok, "迁移返回成功");
  if (!ok) std::printf("      error=%s\n", error.c_str());

  Check(fs::is_regular_file(new_root / "lan" / "identity.json"),
        "新目录拿到 identity.json");
  Check(fs::is_regular_file(new_root / "cache" / "config.ini"),
        "新目录拿到 config.ini");
  Check(!fs::exists(new_root / "lan" / "identity.json.lock"),
        "锁文件未迁移");
  Check(fs::is_regular_file(old_root / "lan" / "identity.json"),
        "旧文件保留未删除");
  Check(fs::is_regular_file(new_root / "migration-v2.json"), "写了迁移标记");

  // 关键：新文件必须能通过私有 ACL 校验（这正是 1.7.66 失败的地方）
  bool readable = true;
  try {
    const std::string text = crossdesk::private_file::Read(new_root / "lan" / "identity.json");
    readable = text.find("123") != std::string::npos;
  } catch (const std::exception& exception) {
    readable = false;
    std::printf("      read error=%s\n", exception.what());
  }
  Check(readable, "新文件通过私有 ACL 校验");

  // 幂等：再跑一次不应产生变化也不应报错
  const bool again = crossdesk::path_manager::MigrateDataRoot(old_root, new_root, &error);
  Check(again, "重复迁移幂等");

  fs::remove_all(base, ec);
  std::printf("\n%s (%d 项失败)\n", failures == 0 ? "全部通过" : "存在失败", failures);
  return failures == 0 ? 0 : 1;
}
