# 第一段合并冲突清单（dc60f6c0，177 提交）

生成时间：2026-12-11
合并命令：`git merge --no-ff dc60f6c0`
冲突数：21

| # | 文件 | 对应风险 | 处理要点 |
|---|---|---|---|| 1 | `apps/android/README.md` | — | 逐块比对，保留我方定制 |
| 2 | `apps/android/app/src/main/java/cn/crossdesk/mobile/MainActivity.java` | — | 逐块比对，保留我方定制 |
| 3 | `apps/android/gradle.properties` | — | 保留我方 versionName/versionCode 策略，吸收上游新字段 |
| 4 | `apps/android/native/xmake.lua` | — | 逐块比对，保留我方定制 |
| 5 | `apps/desktop/src/config_center/config_center.cpp` | — | 逐块比对，保留我方定制 |
| 6 | `apps/desktop/src/config_center/config_center.h` | — | 逐块比对，保留我方定制 |
| 7 | `apps/desktop/src/gui/application/gui_application.cpp` | R2 | 以上游为底，逐项回填我方服务注册 |
| 8 | `apps/desktop/src/gui/assets/localization/localization_data.h` | R8 | 以我方为底，补上游新键并翻译 |
| 9 | `apps/desktop/src/gui/features/devices/session_device_manager.cpp` | — | 逐块比对，保留我方定制 |
| 10 | `apps/desktop/src/gui/runtime/connection_runtime.cpp` | — | 逐块比对，保留我方定制 |
| 11 | `apps/desktop/src/gui/runtime/peer_data_callbacks.cpp` | — | 逐块比对，保留我方定制 |
| 12 | `apps/desktop/src/gui/runtime/runtime_state.h` | — | 逐块比对，保留我方定制 |
| 13 | `apps/desktop/src/gui/ui/common.slint` | — | 逐块比对，保留我方定制 |
| 14 | `apps/desktop/src/gui/ui/main_window.slint` | R1 | 以上游为底，重贴我方 UI 块（水印/会员/设备列表） |
| 15 | `apps/desktop/src/gui/ui/sponsor_strip.slint` | — | 逐块比对，保留我方定制 |
| 16 | `apps/desktop/src/platform/windows/gui/application/unattended_application.cpp` | — | 逐块比对，保留我方定制 |
| 17 | `apps/desktop/src/platform/windows/service/unattended_config.h` | — | 逐块比对，保留我方定制 |
| 18 | `apps/desktop/tests/connection_status_protocol_test.cpp` | — | 逐块比对，保留我方定制 |
| 19 | `deps/submodules/minirtc` | R3 | 保留我方 feat/encoded-video-bypass，rebase 到上游新提交后再更新指针 |
| 20 | `libs/wire/include/remote_action.h` | R4 | 手动比对 action 枚举，禁止整体改号；查是否撞号 |
| 21 | `localization/catalog.json` | R8 | 以我方为底，补上游新键并翻译 |

