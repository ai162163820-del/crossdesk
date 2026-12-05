/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SESSION_LIVENESS_H_
#define _SESSION_LIVENESS_H_

#include <algorithm>
#include <cstdint>
#include <optional>

namespace crossdesk::gui_detail {

// 判定"会话是否还在进行"时用到的信号快照。全部是标量，便于在 GUI 线程
// 无锁拼装，也便于用单元测试钉住判定规则本身。
struct SessionLiveness {
  bool established = false;
  bool closing = false;
  bool connected = false;
  // 最后一次收到视频帧或连接状态变化的时刻（steady_clock 毫秒）。
  int64_t last_activity_ms = 0;
  // 距离上次网络统计报告的毫秒数；从未收到报告时为 nullopt。
  std::optional<int64_t> report_age_ms;
};

// 最近一次"活着"的证据有多久了：视频帧/状态变化 与 网络统计报告取较新者。
// 静态桌面可能长时间没有新画面，但传输层报告仍在推送，所以不能只看帧。
inline int64_t IdleMs(const SessionLiveness& session, int64_t now_ms) {
  int64_t idle_ms = now_ms - session.last_activity_ms;
  if (session.report_age_ms) {
    idle_ms = std::min(idle_ms, *session.report_age_ms);
  }
  return idle_ms;
}

// 会话是否应被视为"正在进行"：状态在，且最近 idle_limit_ms 内有过生命迹象。
// 对端进程消失后传输层可能不再上报 Closed/Failed，会话记录会永远停在
// Connected；只按状态判定会把这种"僵尸会话"当成活动会话，导致自动更新
// 被无限推迟。超过窗口则视为残留，不参与判定。
inline bool IsActiveSession(const SessionLiveness& session, int64_t now_ms,
                            int64_t idle_limit_ms) {
  if (!session.established || session.closing || !session.connected) {
    return false;
  }
  return IdleMs(session, now_ms) < idle_limit_ms;
}

// ICE 断开后的自愈窗口是否真的恢复了：必须存在"断开之后"的生命迹象。
// 旧逻辑只看状态仍是 Connected 就认为恢复——而没有恢复时状态恰好也是
// Connected，于是计时器被清零，会话记录再也等不到超时。
inline bool RecoveredAfterDisconnect(bool connected,
                                     int64_t disconnected_since_ms,
                                     int64_t last_activity_ms) {
  return connected && last_activity_ms > disconnected_since_ms;
}

}  // namespace crossdesk::gui_detail

#endif
