# 手机被控端 M0 验收记录

[执行规划书](MOBILE_HOST_PLAN.md) · [方案设计](MOBILE_HOST.md) · [Android 说明](../apps/android/README.md)

本表用于 M0（P1 采集编码）的真机验收。每次验收复制一份记录，填结果与日志片段；未通过项转缺陷并标注级别。

## 1. 环境

| 项 | 值 |
| --- | --- |
| 验收日期 |  |
| 执行人 |  |
| 手机型号 / 系统 / Android 版本 |  |
| 桌面端版本（控制端） |  |
| APK 构建（commit / 构建时间） |  |
| 网络（同 LAN / 公网 P2P / TURN） |  |
| 服务端（官方 / 自建） |  |

**准备**

```bash
# 1. 安装
adb install -r app-debug.apk

# 2. 取本机 ID（与服务端账号一致，由测试环境分配）
# 3. 启动被控入口
adb shell am start -n com.sixglive.desk/cn.crossdesk.mobile.P0HostActivity \
  --es id <本机ID> --es server <信令服务器> --ei port <端口>

# 4. 观察日志（另开窗口）
adb logcat -s P0Host:I CrossDeskHostCapture:I CrossDeskHostEncoder:I CrossDeskHostInput:I
```

## 2. 步骤与判定

| # | 步骤 | 通过标准 | 结果 | 证据 |
| --- | --- | --- | --- | --- |
| A1 | 启动被控入口 | 状态显示 `host started`；service 登录成功（`signaling=4`） |  |  |
| A2 | 桌面端按 ID 连接并输入密码 | 手机收到 `connected`；点“开始共享屏幕”后系统弹窗 |  |  |
| A3 | 允许共享 | 桌面端出现画面；`capture started WxH dpi=` 与 `first frame key=true` 出现在日志 |  |  |
| A4 | 画面质量 | 文字清晰可读，无花屏/绿屏；连续 10 分钟不中断 |  |  |
| B1 | 旋转手机 | 3 秒内画面恢复；日志出现 `display resized` 与新的 `output format` |  |  |
| B2 | 旋转后点击坐标 | 点按位置与画面一致（用设置页开关验证） |  |  |
| C1 | 切到后台 | 会话不中断；返回后画面恢复 |  |  |
| C2 | 锁屏再解锁 | 锁屏期间画面冻结/黑屏可接受；解锁后恢复 |  |  |
| D1 | 通知栏“停止共享” | 桌面端 2 秒内提示会话结束，不出现“幽灵在线” |  |  |
| D2 | 桌面端主动断开 | 手机端回到未连接状态，前台服务停止 |  |  |
| E1 | 断网 10 秒再恢复 | 自动重连或给出明确失败提示；无崩溃 |  |  |
| F1 | 性能 | 延迟 ≤ 120 ms（同 LAN）；CPU 增量 ≤ 25%；1 小时耗电 ≤ 8% |  |  |

## 3. 性能记录

| 指标 | 目标 | 实测 | 采集方式 |
| --- | --- | --- | --- |
| 端到端延迟 | ≤ 120 ms |  | 桌面端统计面板 |
| 首帧时间（授权后） | ≤ 3 s |  | `capture started` → `first frame` 日志时间差 |
| 手机 CPU 增量 | ≤ 25% |  | `adb shell top -n 1 \| grep sixglive` |
| 内存增量 | ≤ 150 MB |  | `adb shell dumpsys meminfo com.sixglive.desk` |
| 电池 1 小时 | ≤ 8% |  | 系统电池统计 |
| 手机表面温度 | ≤ 43 ℃ |  | `adb shell dumpsys thermalservice` 或手感 |

## 4. 常见故障对照

| 现象 | 优先检查 |
| --- | --- |
| 桌面端黑屏，手机无弹窗 | 是否点了“开始共享屏幕”；`projection` 权限是否被系统回收 |
| 有画面但花屏/绿屏 | CSD 是否随 IDR 发出（`first frame key=true`）；编码器是否输出 SPS |
| 旋转后画面卡住 | 是否触发 `display resized`；桌面解码器是否接收新 SPS（转缺陷给桌面端） |
| 点按无反应 | 无障碍是否开启（`HostInputService` 连接日志）；是否锁屏 |
| 会话几分钟后消失 | 厂商后台清理；检查电池优化白名单与前台服务通知是否被隐藏 |
| 提示“未授权屏幕共享” | 系统弹窗被拒绝；重新点“开始共享屏幕” |

## 5. 结论

- [ ] 全部通过，可进入 M2/M3
- [ ] 存在问题但不阻塞：缺陷编号 ______
- [ ] 阻塞：缺陷编号 ______（阻塞项需在 48 小时内给出结论）

**遗留问题**

| 编号 | 级别 | 描述 | 负责人 | 计划 |
| --- | --- | --- | --- | --- |
|  |  |  |  |  |
