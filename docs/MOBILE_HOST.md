# 手机被控端（Android）设计方案

[项目首页](../README_ZH.md) · [连接架构](connection-architecture.md) · [执行规划书](MOBILE_HOST_PLAN.md) · [Android 控制端](../apps/android/README.md) · [协议定义](../libs/wire/include/remote_action.h)

本文给出“桌面 CrossDesk 控制 Android 手机/平板”的落地方案：复用现有 ID 信令、MiniRTC 传输和 `libs/wire` 消息，新增 Android 侧的**被控角色**（host）。目标读者是实现者，包含协议增量、模块划分、与现有 wire/MiniRTC 的对接点、风险与排期。

## 1. 范围与硬约束

**范围**

- Android 10（API 29）及以上，arm64，手机与平板。
- 入口复用 ID 模式：手机登录后展示 ID 与密码，桌面端按现有流程连接；支持可信设备校验。
- 首版只做画面、触控、键盘/文本、系统导航键、旋转。音频、剪贴板、文件传输放到后续阶段。
- 不做：iOS 被控（无公开注入通道）、手机端开启 LAN 监听（电池与端口复杂度不值得）、多显示器。

**平台硬约束（决定产品形态，无法绕过）**

| 约束 | 影响 |
| --- | --- |
| 屏幕采集只能走 `MediaProjection`，每次会话需要用户在系统弹窗点“开始共享” | 无法做到“连上即看”，被控端必须有明确的“开始共享”按钮；Android 14+ 的授权令牌一次有效 |
| 采集必须由 `mediaProjection` 类型的前台服务承载 | 常驻通知无法隐藏，这同时是合规展示位 |
| 触摸注入只能用 `AccessibilityService.dispatchGesture`（无 root） | 只能发送**一次性完整手势**，不能流式注入移动事件；拖拽/精细操作体验受限 |
| 按键注入不属于无障碍能力 | 组合键、方向键需要自建输入法（`InputMethodService`）或 root/Shizuku |
| 锁屏后手势注入无效 | 锁屏态只能看画面，不能操作 |
| Android 13+ 侧载应用的无障碍开关默认灰显 | 首次开启需引导用户“允许受限设置” |
| 厂商省电策略会杀前台服务 | 需引导加入电池白名单 |

这些约束意味着：**Android 被控是“能用的远程协助/巡检”，不是“桌面级精确操控”**。产品文案与预期要按此设定。

## 2. 现状盘点与复用边界

桌面被控端已经有完整的一条链路，Android 被控端是“同一条链路换平台”，不是新做一套远控。

| 能力 | 桌面被控端现状 | Android 被控端做法 | 复用度 |
| --- | --- | --- | --- |
| 信令 | MiniRTC `ws_client`，登录、Join、offer/answer | 同一套，Android 上已在跑（控制端身份） | 完全复用 |
| 传输 | MiniRTC ICE/DTLS/SRTP，`SendVideoFrameToPeer` | 同一套 | 完全复用 |
| 采集 | `apps/desktop/src/screen_capturer`（DXGI/VT/X11） | `MediaProjection` + `VirtualDisplay` | 重写 |
| 编码 | MiniRTC 内建硬件编码（MF/VT/NVENC），吃 NV12 | `MediaCodec`（Surface 输入，零拷贝） | 需新增旁路 |
| 输入 | `device_controller`（SendInput/CGEvent/XTest） | `AccessibilityService` + 输入法 | 重写 |
| 协议 | `libs/wire` 的 `RemoteAction` JSON | 同一份代码（Android native 已链接） | 完全复用 |
| 身份/可信设备 | Ed25519 挑战响应 + 名单 | 复用移动端 `SecretStore` + Keystore | 复用 |

关键结论：**协议和传输不用改协议栈，只需要在 wire 层加少量消息类型，在 MiniRTC 加一个“应用侧已编码帧”的发送入口**。

## 3. 架构选型

### 3.1 编码放在哪

| 方案 | 做法 | 优点 | 缺点 |
| --- | --- | --- | --- |
| A（推荐） | Java 侧 `MediaCodec` + `Surface` 零拷贝编码，新增 `MiniRtcSendEncodedVideoFrame` 交给 MiniRTC 打包发送 | 延迟与功耗最好，编码器兼容性由系统负责；不改 MiniRTC 现有 NV12 路径 | 需在 MiniRTC 增加“已编码帧”旁路（约 2-3 天） |
| B | Java 采集 `ImageReader` → 转 NV12 → 走现有 `MiniRtcSendVideoFrame` | 不改 MiniRTC API | MiniRTC 没有 Android 硬件编码后端，等于要在 C++ 里重写一个 MediaCodec 编码器，工作量更大、收益更差 |
| C | 内嵌 scrcpy-server（Apache-2.0），ADB 连接 | 1-2 周就能出画面，画质最好 | 需要开 USB 调试/无线调试，和 ID 模式、密码、可信设备完全对不上，只能做内部工具或“高级模式”兜底 |

选 **A**。C 只作为 P0 阶段的验证手段或面向开发者的“USB 直连”附加功能，不进入主路径。

### 3.2 角色与连接顺序

```mermaid
flowchart LR
    subgraph Phone["Android 被控端"]
        HS["HostSessionManager<br/>登录 / ID 展示 / 授权"]
        CAP["HostCaptureService<br/>MediaProjection + VirtualDisplay"]
        ENC["ScreenEncoder<br/>MediaCodec H.264"]
        INP["HostInputService<br/>Accessibility + IME"]
        RTC["MiniRTC (C++)<br/>host 角色"]
        HS --> CAP --> ENC --> RTC
        RTC --> INP
    end
    subgraph PC["桌面控制端"]
        CR["ConnectionRuntime<br/>现有控制端会话"]
        DEC["MiniRTC 解码 + 渲染"]
        CTRL["TouchOverlay<br/>触屏模式"]
        CR --> CTRL --> DEC
    end
    RTC <-->|"WSS 信令（ID 模式）"| CR
    RTC <-->|"SRTP 视频 / 数据"| CR
```

MiniRTC 已经有 host 角色所需的全部能力：`MiniRtcSendVideoFrameToPeer`（按 `remote_peer_id` 定向发帧）、`MiniRtcSendDataFrameToPeer`、`MiniRtcDisconnectPeerConnection`（host 侧踢人）。Android 侧只缺“谁来产生帧”和“谁来执行输入”。

## 4. 协议增量（libs/wire）

### 4.1 不需要改的部分

现有消息的控制端 → 被控端方向可以直接复用，这是本方案最大的省力点：

- `mouse`：`x`/`y` 是**归一化绝对坐标**，按 `display_id` 对应的显示器换算，天然适配触屏；`flag` 里的 down/up 用来合成点按、长按、拖拽。
- `keyboard` / `keyboard_state`：键值 + 扫描码 + 按下集合，Android 侧映射为按键注入（见 5.3）。
- `text_input`：已提交的 UTF-8 文本（上限 16 KB）。
- `host_infomation`：`HostPlatform::Android` 已存在，只需填充手机的名称、单显示器边界和能力位。
- `video_settings` / `display_resolution` / `display_id`：清晰度、帧率、旋转后的分辨率协商都可沿用。

### 4.2 新增消息

在 `ControlType` 末尾追加（现有最大值为 `display_resolution_status = 16`）：

| 值 | 名称 | 方向 | 字段 | 用途 |
| --- | --- | --- | --- | --- |
| 17 | `mobile_command` | 控制端 → 手机 | `flag`: `back` / `home` / `recents` / `notifications` / `power` / `volume_up` / `volume_down` / `rotate` / `lock` | 系统导航与实体键替代 |
| 18 | `mobile_status` | 手机 → 控制端 | `screen_on`、`keyguard_locked`、`projection_active`、`rotation`、`battery`、`charging` | 控制端据此提示“锁屏/未共享/低电量”，并调整入口按钮 |
| 19（可选） | `mobile_touch` | 控制端 → 手机 | 最多 3 个触点 `{id, x, y, phase}` | 双指缩放/三指手势；首版可不做 |

配套改动：

1. `libs/wire/src/remote_action.cpp` 的 `to_json` / `from_json` 增加三个 type 的序列化；未知 type 保持“解析失败即忽略”，旧控制端不会因新消息崩溃。
2. `HostInfo` 增加能力位（缺省 `false`，旧端自动隐藏入口）：
   - `supports_touch_injection`
   - `supports_key_injection`
   - `supports_system_nav`
   - `supports_rotation_hint`
3. 新增 `MobileCommandFlag`、`MobileStatus` 结构体，放进 `remote_action.h` 的 union；`MobileStatus` 用固定宽度字段，避免 JSON 体积抖动。
4. 版本门控：控制端发现 `platform == android` 且 `supports_touch_injection` 才显示“触屏模式”按钮；否则按普通远控处理（只能看）。

### 4.3 一次连接的时序

```mermaid
sequenceDiagram
    participant P as Android 被控端
    participant S as 信令服务
    participant C as 桌面控制端
    P->>S: 登录（设备 ID + Ed25519 签名）
    C->>S: join_transmission（目标 ID + 密码）
    S->>P: user_join_transmission + 连接配置
    P->>S: offer / candidates
    S->>C: 转发 offer / candidates
    C->>S: answer / candidates
    S->>P: 转发 answer / candidates
    Note over P,C: ICE → DTLS → SRTP 就绪
    P->>C: host_infomation（platform=android，能力位）
    C->>P: mobile_command(query) 或直接开始会话
    P-->>C: mobile_status（未共享屏幕 → 提示）
    P->>P: 用户点“开始共享”，系统弹窗授权
    P->>C: mobile_status（projection_active=true）
    P-->>C: H.264 码流（720p/30，可按键帧请求）
    C->>P: mouse（归一化坐标）/ keyboard / text_input / mobile_command
    P-->>C: mobile_status（旋转、锁屏、电量变化）
    P->>C: 数据通道 ack（拒绝/超时）
```

被控端在 `projection_active=false` 期间**不发视频**，控制端显示“等待对方开始共享”，避免黑屏。

## 5. Android 侧模块划分

新增包 `cn.crossdesk.mobile.host`，与现有控制端包并列，避免把两套状态机揉进 `NativeSession`。

### 5.1 HostSessionManager

- 持有 host 身份的 MiniRTC peer（登录身份为设备真实 ID，不是 `C-` 前缀）。
- 状态机：`idle → logging_in → online → joining → streaming → stopping`。
- 负责 ID/密码展示、可信设备名单校验（复用 `SecretStore`）、连接提醒通知。
- 收到 `MiniRtcConnectionStatus(Connected)` 后记录 `remote_peer_id`，交给采集服务；断开时停止采集并释放 `VirtualDisplay`。

### 5.2 HostCaptureService（前台服务，`mediaProjection` 类型）

- 用户点“开始共享” → `MediaProjectionManager.createScreenCaptureIntent()` → `getMediaProjection()`。
- `VirtualDisplay` 直接以 `MediaCodec.createInputSurface()` 作为输出面，实现零拷贝。
- Android 14+ 必须使用 `MediaProjection.Callback` 并在服务内注册；`onStop` 时立即结束会话并通知控制端。
- 旋转/分屏变化：重建 `VirtualDisplay` 与编码器，强制关键帧，并通过 `mobile_status.rotation` 通知控制端。

### 5.3 ScreenEncoder

- `MediaCodec` 异步模式，`COLOR_FormatSurface`，H.264 Baseline/Main，默认 720p/30、2 Mbps，按键帧请求与 `video_settings` 调整码率。
- 输出 `(data, pts_us, flags, csd-0/csd-1)` 交给 JNI；CSD 只在会话开始或重建编码器时发送。
- 关键帧请求来自 MiniRTC 的 `MiniRtcRequestVideoKeyFrame`（现有能力，需在 JNI 暴露）。

### 5.4 HostInputService（AccessibilityService）

手势合成策略（这是体验的核心，需要专门打磨）：

- **点按**：`down` → `up`，间隔 < 200 ms → `dispatchGesture` 单击。
- **长按**：`down` 后 500-600 ms 未移动 → 发送一个 600 ms 的按住手势；若期间移动超过阈值则取消。
- **拖拽**：`down` → 移动采样 → `up` 时用采样点拟合 `Path`，一次性 `dispatchGesture`（持续时间 = 实际耗时，上限 2 s）。**拖拽是“松手后生效”**，这是无障碍注入的固有限制，需要在控制器 UI 上给出提示。
- **滑动/滚动**：单指纵向滑动直接映射 swipe；双指（`mobile_touch`）映射多 stroke 手势。
- **系统键**：`performGlobalAction` 处理 back/home/recents/notifications；音量/电源走 `AudioManager` 与 `DevicePolicyManager`（或引导用户手动）。
- **降级选项**：检测到 Shizuku/root 可用时，切换为高保真注入（流式移动、真实按键），作为“高级模式”默认关闭。

### 5.5 文本与组合键

三条路径按可用性降级：

1. **CrossDesk 输入法**（`InputMethodService`）：`commitText` 提交中文/表情，`sendKeyEvent` 发送方向键、Ctrl 组合。体验最好，但需要用户切换默认输入法。
2. **无障碍文本设置**：定位焦点 `AccessibilityNodeInfo`（`isEditable`）后 `ACTION_SET_TEXT`。无需切换输入法，WebView/游戏内可能无效。
3. **剪贴板粘贴**：兜底，需要 `ACTION_PASTE` 或模拟长按粘贴。

首版建议实现 2 + 3，输入法作为可选增强。

### 5.6 协议与 JNI

- native 侧 `apps/android/native/host_bridge.cpp`：新建 host peer、登录、发送已编码帧、发送数据帧、接收 `RemoteAction` 并回调 Java。
- 解析 `RemoteAction` 复用 C++ `libs/wire`（与控制端同一份代码），不要用 Java 再写一遍 JSON，避免两套语义漂移。
- 现有 `rtc_bridge.cpp` 的 `NativeSession` 增加 `role` 维度，或独立 `NativeHostSession`，二选一（建议独立，控制端状态机已经很重）。

## 6. MiniRTC 侧改动

1. **新增已编码帧发送入口**（核心）：
   ```c
   int MiniRtcSendEncodedVideoFrameToPeer(MiniRtcPeerPtr* peer,
       const uint8_t* data, size_t size, int64_t pts_us,
       bool keyframe, const uint8_t* csd, size_t csd_size,
       const char* stream_id, const char* remote_peer_id, size_t remote_peer_id_size);
   ```
   内部把 NAL 单元按现有 RTP 打包路径发出，跳过采集与编码模块；接收侧无需改动。
2. **确认 host 路径在 Android 上可用**：`MiniRtcSendVideoFrameToPeer`、`MiniRtcSendDataFrameToPeer`、`MiniRtcDisconnectPeerConnection`、`MiniRtcRequestVideoKeyFrame` 需要在 Android 构建里全部导出（当前 Android 只走控制端路径，需要核对符号与回调）。
3. **关闭桌面专用后端**：Android 构建不链接 MF/VT/NVENC 与桌面采集，减小包体与编译面。
4. **能力协商**：SDP 里声明 `android-host` 能力，便于后续差异化（例如服务端对新旧端分流）。

## 7. 控制端（桌面）适配

这部分工作量容易被低估，必须单列：

- **触屏模式开关**：连接 Android 被控端时自动进入；鼠标指针隐藏，左键=点按，长按=右键语义，滚轮=滑动。
- **手势条**：返回/主页/最近任务/通知栏/旋转/音量 六个按钮，映射 `mobile_command`。
- **状态提示**：`mobile_status` 驱动的“未共享屏幕 / 已锁屏 / 电量低 / 正在旋转”浮层。
- **文本输入**：复用现有剪贴板与 `text_input` 通道，提交时整段发送。
- **兼容**：非 Android 被控端完全不出现以上 UI。

## 8. 分阶段排期

按 1 名 Android + 1 名 C++（可兼职）估算：

| 阶段 | 内容 | 交付标准 | 工期 |
| --- | --- | --- | --- |
| P0 | 协议增量 + host JNI 骨架 + MiniRTC 已编码帧接口 | 手机登录后能被桌面“连上”，收到 `host_infomation`，无画面 | 1.5 周 |
| P1 | 采集 + 编码 + 传输 + 控制端解码显示 | 720p/30 稳定出画面，可请求关键帧，可断线重连 | 3 周 |
| P2 | 触控注入（点按/长按/滑动/拖拽）+ 控制端触屏模式 | 能完成“解锁→点开微信→滑动列表”这类操作 | 2.5 周 |
| P3 | 系统键、文本输入、旋转、锁屏状态 | 中文输入可用，旋转后画面与坐标正确 | 2 周 |
| P4 | 兼容性与发布（厂商适配、功耗、安全、引导页） | 主流 6 款机型验收通过，可发布 | 3 周 |
| P5（可选） | 音频回采、剪贴板、文件、双指手势、Shizuku 高保真 | — | 3 周 |

合计 **约 12 周**（两人并行）；单人串行约 16-18 周。若只需“内部巡检可用”，P0-P2 共 7 周即可交付可用版本。

## 9. 风险与对策

| 风险 | 概率 | 影响 | 对策 |
| --- | --- | --- | --- |
| 拖拽体验差，用户预期落空 | 高 | 高 | 产品层明确定位为“远程协助”；提供 Shizuku/root 高保真模式；控制器 UI 标注“松手生效” |
| 厂商限制无障碍/自启动 | 高 | 中 | 首启引导页按厂商给出步骤；检测开关状态并在会话内提示 |
| 编码器兼容性（部分机型 H.264 参数集异常） | 中 | 中 | 统一 Baseline，CSD 随关键帧重发；失败自动降级 480p |
| 发热与耗电 | 中 | 中 | 默认 720p/30 + 2 Mbps；空闲 3 秒降帧；后台断开 |
| 屏幕共享授权被系统回收 | 中 | 中 | 监听 `MediaProjection.Callback`，立即结束会话并通知对端，避免“假在线” |
| MiniRTC host 路径在 Android 未验证 | 中 | 高 | P0 第一件事就是打通“能连上”，不要等到 P1 才发现 |
| 合规与隐私（被控无感） | 低 | 高 | 常驻通知 + 会话横幅 + 一键停止 + 默认关闭被控开关 |

## 10. 验收清单

- [ ] 小米/华为/OPPO/vivo/三星/Pixel 各一台：授权、无障碍开启、后台存活、旋转
- [ ] 锁屏、灭屏、通话中断、切换 Wi-Fi/4G 后重连
- [ ] 连续 30 分钟 720p/30：端到端延迟 < 120 ms（同局域网），手机温度与耗电可接受
- [ ] 控制端断开/被控端杀进程：双方状态一致，无“幽灵会话”
- [ ] 旧版控制端连接新手机：不崩溃，降级为仅观看
- [ ] 未开启可信设备/密码错误：拒绝路径与桌面端一致

## 11. 与 scrcpy 的关系

scrcpy（Apache-2.0）不建议进入主链路，但值得保留两个用途：

1. **P1 之前的验证**：用 scrcpy 确认“手机编码 → 桌面解码”这条链路的延迟基线，避免把 MiniRTC 的问题误判为编码问题。
2. **开发者“USB 直连”模式**：桌面端内置 `scrcpy-server`，插线即用，绕开 ID 模式与服务端，适合内测与客服排障。许可证友好，可独立分发。

## 12. P0 已落地（当前仓库状态）

P0 只打通“协议 + 骨架 + 传输入口”，不含采集与注入。已完成：

| 层 | 文件 | 内容 |
| --- | --- | --- |
| wire | [`libs/wire/include/remote_action.h`](../libs/wire/include/remote_action.h#L20) | 新增 `mobile_command(17)` / `mobile_status(18)` / `mobile_touch(19)`，`MobileCommandFlag`、`MobileStatusFlag`、`MobileStatus`、`MobileTouch`，`HostInfo` 四个移动能力位 |
| wire | [`libs/wire/src/remote_action.cpp`](../libs/wire/src/remote_action.cpp) | 三个消息的 JSON 编解码 + 范围校验；能力位缺省 `false` |
| wire | [`libs/wire/tests/wire_test.cpp`](../libs/wire/tests/wire_test.cpp) | 枚举值、命令/状态/触控往返、非法值拒绝、旧版 host_info 不携带移动能力 |
| MiniRTC | [`deps/submodules/minirtc/src/api/minirtc.h`](../deps/submodules/minirtc/src/api/minirtc.h) | 新增 `MiniRtcSendEncodedVideoFrameToPeer` |
| MiniRTC | `minirtc_connection` / `peer_connection` / `ice_transport` / `ice_transport_controller` | 把“应用侧已编码帧”直接接入既有 `OnVideoEncoded` 打包与 pacing，跳过采集与编码 |
| Android | [`apps/android/native/host_bridge.cpp`](../apps/android/native/host_bridge.cpp) | host peer 创建、登录、编解码回调、状态与 host_info 下发、已编码帧提交 |
| Android | [`apps/android/app/src/main/java/cn/crossdesk/mobile/NativeHostSession.java`](../apps/android/app/src/main/java/cn/crossdesk/mobile/NativeHostSession.java) | Java 侧会话封装，事件回调切主线程 |

线上格式示例：

```json
{"type":18,"mobile_status":{"flag":3,"rotation":1,"battery":87,"charging":true,"projection_active":false}}
{"type":17,"mobile_command":{"command":0}}
{"type":19,"mobile_touch":{"seq":42,"display_id":0,"points":[{"id":0,"x":0.31,"y":0.62,"phase":2}]}}
```

P1 已完成采集与编码（2026-12-11）：

| 文件 | 内容 |
| --- | --- |
| [`ScreenEncoder.java`](../apps/android/app/src/main/java/cn/crossdesk/mobile/ScreenEncoder.java) | `MediaCodec` Surface 编码：异步输出、CSD 提取、IDR 前拼接 SPS/PPS、`requestKeyFrame` |
| [`HostCaptureService.java`](../apps/android/app/src/main/java/cn/crossdesk/mobile/HostCaptureService.java) | `mediaProjection` 前台服务、`VirtualDisplay`、旋转/尺寸变化重建、系统停止回调、通知里的“停止共享” |
| [`P0HostActivity.java`](../apps/android/app/src/main/java/cn/crossdesk/mobile/P0HostActivity.java) | 验收入口：连接成功后申请共享授权，帧通过单线程 executor 交给 `NativeHostSession.sendFrame` |

CSD 处理规则（最容易出错的地方）：

1. `csd-0`/`csd-1`（或 `BUFFER_FLAG_CODEC_CONFIG` 输出）按原样拼接成 Annex-B 前缀并缓存。
2. 每个 IDR 检查前 8 字节是否已含 SPS（NAL type 7）；没有才补前缀，避免重复插入导致解码器报错。
3. 尺寸以编码器实际输出为准（部分设备按宏块对齐到 1088），不用配置尺寸。
4. 旋转或分辨率变化时重建编码器与 `VirtualDisplay`，新参数集随下一个 IDR 发出，桌面解码器按新 SPS 重建。

剩余任务：

1. 桌面控制端的触屏模式与悬浮导航面板（两项决策见[执行规划书](MOBILE_HOST_PLAN.md#12-决策记录)）。
2. 文本输入与键盘（`text_input`、组合键、可选输入法）。
3. 可信设备挑战响应（host 侧校验）；当前 host 只依赖 ID 模式的服务端密码验证。
4. 桌面端解码器对“会话中 SPS 变化”的真机验证（旋转场景），以及输入注入的真机验收。
5. 正式界面入口，替代 `P0HostActivity`；新增文案需补进本地化流程（`L10n.tr` 缺键会回退中文）。

M1 输入注入已完成（2026-12-11，待真机）：

| 文件 | 内容 |
| --- | --- |
| [`HostGestureMapper.java`](../apps/android/app/src/main/java/cn/crossdesk/mobile/HostGestureMapper.java) | 归一化坐标 → 像素；点按/长按/滑动分类；滚轮转 swipe。纯 Java，可在 JVM 上测试 |
| [`HostInputService.java`](../apps/android/app/src/main/java/cn/crossdesk/mobile/HostInputService.java) | `AccessibilityService`：`dispatchGesture` 注入、`performGlobalAction`（返回/主页/最近/通知）、连通状态上报 |
| [`HostInputController.java`](../apps/android/app/src/main/java/cn/crossdesk/mobile/HostInputController.java) | `mouse` / `mobile_command` 消息路由、视口与触摸阈值、无障碍不可用时的降级通知 |
| `res/xml/host_accessibility_service.xml` | 只申请 `canPerformGestures`，不读取窗口内容或文本 |

手势语义：`down→up` 且未超过触摸阈值、时长 ≤ 300 ms 判点按；按住 ≥ 550 ms 判长按（右键也映射为长按）；移动超过阈值则在松手时把采样路径一次性重放为 swipe——**拖拽松手才生效**是无障碍注入的固有限制，UI 上必须提示。

验证方式：`libs/wire` 的测试可在桌面编译运行（不依赖 Android 工具链）；Android Java 已用 `:app:compileDebugJavaWithJavac` 与 `:app:processDebugMainManifest` 验证通过（需跳过 `buildMiniRtc`，该任务依赖外网拉取 xmake 仓库）。原生改动需在有网络的机器上跑 `xmake f -p android` + Gradle 全量构建。

真机验收（记录表与故障对照见[M0 验收记录](MOBILE_HOST_ACCEPTANCE.md)）：

```bash
adb shell am start -n com.sixglive.desk/cn.crossdesk.mobile.P0HostActivity --es id <本机ID>
# 桌面端按 ID 连接 → 手机上点“开始共享屏幕” → 系统弹窗允许
```

