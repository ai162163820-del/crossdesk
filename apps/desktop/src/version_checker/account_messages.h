// 站内消息：登录 6glive 门户后拉取后台写给该账号的消息，并回写已读。
//
// 与 account_devices 一样放在 version_checker 目标里（该目标已链接 cpp-httplib）。

#ifndef _ACCOUNT_MESSAGES_H_
#define _ACCOUNT_MESSAGES_H_

#include <string>
#include <vector>

namespace crossdesk::account {

struct Message {
  long long id = 0;
  std::string title;
  std::string body;
  std::string level;  // info / notice / warning
  long long created_at = 0;
  bool read = false;
};

struct MessagesResult {
  enum class Error {
    none = 0,
    network,
    session,
    parse,
  };
  bool ok = false;
  Error error_code = Error::none;
  std::string error;
  int unread = 0;
  std::vector<Message> messages;
};

// 阻塞调用：GET /api/account/messages（需要门户会话 Cookie）。
MessagesResult FetchMessagesWithSession(const std::string& session_token);

// 阻塞调用：POST /api/account/messages/read；ids 为空表示全部已读。
bool MarkMessagesRead(const std::string& session_token,
                      const std::vector<long long>& ids,
                      std::string* error = nullptr);

}  // namespace crossdesk::account

#endif  // _ACCOUNT_MESSAGES_H_
