/* 定位崩溃点：逐调用打印，确认 private_file 哪一步访问冲突。 */

#include <cstdio>
#include <filesystem>
#include <string>

#include "common/private_file.h"
#include "path_manager/data_migration.h"

namespace fs = std::filesystem;

#define STEP(msg)                     \
  do {                                \
    std::printf("STEP %s\n", msg);    \
    std::fflush(stdout);              \
  } while (0)

int main() {
  std::error_code ec;
  const fs::path base = fs::temp_directory_path() / "6glive-crash-probe";
  fs::remove_all(base, ec);
  const fs::path dir = base / "lan";
  const fs::path file = dir / "identity.json";

  STEP("EnsureDirectory");
  crossdesk::private_file::EnsureDirectory(dir);
  STEP("EnsureDirectory done");

  STEP("Write");
  crossdesk::private_file::Write(file, "{\"id\":\"1\"}");
  STEP("Write done");

  STEP("Read");
  try {
    const auto text = crossdesk::private_file::Read(file);
    std::printf("read=%s\n", text.c_str());
  } catch (const std::exception& e) {
    std::printf("read threw: %s\n", e.what());
  }
  STEP("Read done");

  fs::remove_all(base, ec);
  STEP("cleanup done");
  return 0;
}
