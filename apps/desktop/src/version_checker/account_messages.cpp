#include "account_messages.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <string>

namespace crossdesk::account {
namespace {

constexpr const char* kPortalBase = "https://desk.6glive.com";
constexpr const char* kSessionCookie = "portal_session=";

httplib::Headers CookieHeaders(const std::string& token) {
  return httplib::Headers{{"Cookie", kSessionCookie + token}};
}

void Configure(httplib::Client& client) {
  client.set_connection_timeout(8);
  client.set_read_timeout(12);
  client.set_follow_location(false);
}

MessagesResult NetworkError(const std::string& detail) {
  MessagesResult result;
  result.error_code = MessagesResult::Error::network;
  result.error = detail;
  return result;
}

}  // namespace

MessagesResult FetchMessagesWithSession(const std::string& session_token) {
  if (session_token.empty()) return NetworkError("empty session");
  MessagesResult result;
  httplib::Client client(kPortalBase);
  Configure(client);
  const auto response = client.Get("/api/account/messages", CookieHeaders(session_token));
  if (!response) return NetworkError("request failed");
  if (response->status == 401 || response->status == 403) {
    result.error_code = MessagesResult::Error::session;
    result.error = "session rejected";
    return result;
  }
  if (response->status != 200) return NetworkError("status " + std::to_string(response->status));

  const auto parsed = nlohmann::json::parse(response->body, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    result.error_code = MessagesResult::Error::parse;
    result.error = "malformed response";
    return result;
  }
  result.unread = parsed.value("unread", 0);
  if (parsed.contains("messages") && parsed["messages"].is_array()) {
    for (const auto& item : parsed["messages"]) {
      if (!item.is_object()) continue;
      Message message;
      message.id = item.value("id", 0LL);
      message.title = item.value("title", std::string{});
      message.body = item.value("body", std::string{});
      message.level = item.value("level", std::string{"info"});
      message.created_at = item.value("created_at", 0LL);
      message.read = item.value("read_at", 0LL) > 0;
      result.messages.push_back(std::move(message));
    }
  }
  result.ok = true;
  return result;
}

bool MarkMessagesRead(const std::string& session_token,
                      const std::vector<long long>& ids, std::string* error) {
  if (session_token.empty()) {
    if (error) *error = "empty session";
    return false;
  }
  nlohmann::json body = nlohmann::json::object();
  if (ids.empty()) {
    body["ids"] = nlohmann::json::array();
  } else {
    body["ids"] = ids;
  }
  httplib::Client client(kPortalBase);
  Configure(client);
  const auto response =
      client.Post("/api/account/messages/read", CookieHeaders(session_token),
                  body.dump(), "application/json");
  if (!response) {
    if (error) *error = "request failed";
    return false;
  }
  if (response->status != 200) {
    if (error) *error = "status " + std::to_string(response->status);
    return false;
  }
  return true;
}

}  // namespace crossdesk::account
