/*
 * @Author: DI JUNKUN
 * @Date: 2025-07-16
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PATH_MANAGER_H_
#define _PATH_MANAGER_H_

#include <filesystem>
#include <string>

namespace crossdesk {

class PathManager {
 public:
  explicit PathManager(const std::string& app_name);

  // 实际使用的数据目录名：旧名 CrossDesk 会被映射到品牌名 6glive desk，
  // 并在首次启动时把旧目录内容复制过来（只复制不删除，失败就继续用旧的）。
  std::string dir_name_;

  std::filesystem::path GetConfigPath();

  std::filesystem::path GetCachePath();

  std::filesystem::path GetLogPath();

  bool CreateDirectories(const std::filesystem::path& p);

 private:
  std::string app_name_;
};
}  // namespace crossdesk
#endif
