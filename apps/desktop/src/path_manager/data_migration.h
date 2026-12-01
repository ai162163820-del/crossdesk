/*
 * 数据目录改名的迁移器。
 *
 * 背景：`private_file` 会校验"A 只能当前用户访问"的受限 ACL（所有者 + 单一 ACE）。
 * 直接复制目录拿到的是继承 ACL（用户 + SYSTEM + Administrators），校验必然失败，
 * 1.7.66 就是这样把客户端卡在 "private files must be accessible only by the current user"。
 *
 * 因此这里的做法是：**逐个文件用 private_file::Read 读内容、private_file::Write 重写**，
 * 新文件天然带私有 ACL。只复制白名单里的数据文件，日志/锁文件/备份文件一律不迁。
 * 任一步失败就整体放弃，调用方继续使用旧目录（旧文件永不删除）。
 */

#ifndef _DATA_MIGRATION_H_
#define _DATA_MIGRATION_H_

#include <filesystem>
#include <string>

namespace crossdesk::path_manager {

// 把 old_root 里白名单内的文件迁移到 new_root。返回 true 表示无需迁移或迁移成功。
// 失败时 *error 给出原因，调用方应继续使用旧目录。
bool MigrateDataRoot(const std::filesystem::path& old_root,
                     const std::filesystem::path& new_root,
                     std::string* error);

// 用户数据迁移的完整流程：roaming（身份/信任设备）+ local（设置/会话/缓存）。
// 幂等：新旧目录相同、或已存在迁移标记时直接返回 true。
bool MigrateUserData(const std::filesystem::path& old_roaming,
                     const std::filesystem::path& old_local,
                     const std::filesystem::path& new_roaming,
                     const std::filesystem::path& new_local,
                     std::string* error);

}  // namespace crossdesk::path_manager

#endif
