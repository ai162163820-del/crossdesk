# 第一段合并进度（2026-12-11 更新三）

分支：`sync/upstream-1.7.10`　状态：**merge 进行中**　剩余冲突：3

## 已完成 18/21

本轮新增：
- `common.slint`：图标并集（filter / folder-open / hourglass-half / sort）
- `sponsor_strip.slint`：保留我方空赞助商列表（上游赞助商属其合作方，不进 6glive 品牌）

此前已完成：README、gradle.properties、catalog.json、localization_data.h、android/native/xmake.lua、
connection_status_protocol_test.cpp、config_center.h/.cpp、unattended_config.h、
unattended_application.cpp、runtime_state.h、connection_runtime.cpp、peer_data_callbacks.cpp、
session_device_manager.cpp、MainActivity.java、remote_action.h（D7 协议号后移）

## 剩余 3

- `apps/desktop/src/gui/ui/main_window.slint`（11 处冲突）
- `apps/desktop/src/gui/application/gui_application.cpp`
- `deps/submodules/minirtc`

## main_window.slint 冲突勘测（11 处）

| # | 行 | 我方 | 上游 | 方向 |
|---|---|---|---|---|
| 1 | 46 | `AccountDevice` 结构 | `HostPresence` 枚举 | 并集 |
| 2 | 73 | 空 | `ModeSwitch` 组件（68 行） | 取上游组件，再核对 #5 的绑定方式 |
| 3 | 987 | `lock-on-disconnect-mode`（三档 int） | `lock-on-disconnect-enabled`（bool） | **取我方三档**（与 config_center 一致） |
| 4 | 1011 | `copy-connection-info()` | `copy-password(string)` | 并集 |
| 5 | 1603 | 自定义 clicked → select-connection-mode | `toggled(lan)` | 与 #2 配套，取上游绑定 |
| 6 | 1655 | **会员区金标胶囊 + 头像（185 行）** | 无 | **保留我方**（会员定制核心） |
| 7 | 2062 | `invite-button`（复制邀请） | `copy-button`（CopyButton） | 需细看：二者占同一位置，倾向并集/以上游控件承载我方邀请逻辑 |
| 8 | 2120 | 临时密码信息文本 | 本地地址字段布局 | 需细看布局关系 |
| 9 | 2255 | 简单标题 Text | `recent-heading`（宽度计算） | 取上游 |
| 10 | 2364 | 空 | `incoming-view` 切换收起菜单 | 取上游 |
| 11 | 3402 | 空 | `confirm-registration` 弹窗（48 行） | 取上游 |

## 下一步

1. 按上表处理 1–5、9–11（机械/半机械），再处理 6（保留）、7–8（需读上下文）。
2. `gui_application.cpp`：main_window 稳定后处理。
3. `minirtc`：确认上游对象后决定 rebase。
