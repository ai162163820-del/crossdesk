#include <cstdint>
#include <iostream>

#include "runtime/session_liveness.h"

namespace {

constexpr int64_t kNowMs = 1'000'000;
constexpr int64_t kIdleLimitMs = 60000;

int failures = 0;

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  ++failures;
  return false;
}

crossdesk::gui_detail::SessionLiveness Active(int64_t activity_age_ms) {
  crossdesk::gui_detail::SessionLiveness session;
  session.established = true;
  session.connected = true;
  session.last_activity_ms = kNowMs - activity_age_ms;
  return session;
}

}  // namespace

int main() {
  using crossdesk::gui_detail::IdleMs;
  using crossdesk::gui_detail::IsActiveSession;
  using crossdesk::gui_detail::RecoveredAfterDisconnect;

  // 正常会话：60 秒内收到过画面 → 活动。
  Expect(IsActiveSession(Active(1000), kNowMs, kIdleLimitMs),
         "fresh frame should keep the session active");

  // 静态桌面：一分钟没有新画面，但网络统计报告每秒都来 → 仍然是活动会话。
  {
    auto session = Active(61000);
    session.report_age_ms = 500;
    Expect(IsActiveSession(session, kNowMs, kIdleLimitMs),
           "periodic net report should keep an idle desktop session active");
    Expect(IdleMs(session, kNowMs) == 500,
           "idle time should use the fresher of frame/report evidence");
  }

  // 僵尸会话：没有画面也没有报告，超过窗口 → 不参与判定。
  {
    auto session = Active(61000);
    session.report_age_ms = 60000;
    Expect(!IsActiveSession(session, kNowMs, kIdleLimitMs),
           "session without any sign of life must be treated as stale");
    Expect(IdleMs(session, kNowMs) == 60000,
           "idle time at the boundary should report 60000 ms");
  }
  Expect(!IsActiveSession(Active(120000), kNowMs, kIdleLimitMs),
         "silent session older than the window must be stale");

  // 从一开始就没有报告（例如刚连上）：仍以画面为准。
  {
    auto session = Active(3000);
    Expect(IsActiveSession(session, kNowMs, kIdleLimitMs),
           "missing report must not invalidate a session with fresh frames");
  }

  // 已关闭、未建立、未连接都不是活动会话。
  {
    auto closing = Active(1000);
    closing.closing = true;
    Expect(!IsActiveSession(closing, kNowMs, kIdleLimitMs),
           "closing session must not count as active");
  }
  {
    auto not_established = Active(1000);
    not_established.established = false;
    Expect(!IsActiveSession(not_established, kNowMs, kIdleLimitMs),
           "session that never established must not count as active");
  }
  {
    auto disconnected = Active(1000);
    disconnected.connected = false;
    Expect(!IsActiveSession(disconnected, kNowMs, kIdleLimitMs),
           "disconnected session must not count as active");
  }

  // ICE 自愈：只有断开之后又出现生命迹象才算恢复。
  Expect(!RecoveredAfterDisconnect(true, 5000, 5000),
         "status Connected alone is not evidence of recovery");
  Expect(!RecoveredAfterDisconnect(true, 5000, 4000),
         "activity from before the disconnect is not recovery");
  Expect(RecoveredAfterDisconnect(true, 5000, 6000),
         "activity after the disconnect means the session recovered");
  Expect(!RecoveredAfterDisconnect(false, 5000, 6000),
         "a session that is not connected cannot have recovered");

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  std::cout << "session_liveness_test: all checks passed\n";
  return 0;
}
