#pragma once
#include <nlohmann/json.hpp>

#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>

namespace slk::slack {

// Thrown when Slack replies with ok:false. `code` is Slack's error string
// (missing_scope, channel_not_found, not_in_channel, ratelimited, ...).
class ApiError : public std::runtime_error {
public:
  ApiError(std::string code, const std::string& detail)
      : std::runtime_error(detail), code(std::move(code)) {}
  std::string code;
};

struct Credentials {
  std::string token;       // xoxc-...
  std::string cookie;      // the whole Cookie header: "d=xoxd-..." [+ "; dbd=..."]
  std::string user_agent;  // empty: browser.hpp's fallback
  std::string base_url;    // https://acme.slack.com; empty: https://slack.com
};

class Client {
public:
  explicit Client(Credentials c) : creds_(std::move(c)) {}

  // POSTs to <base_url>/api/<method>. Throws ApiError on ok:false.
  nlohmann::json call(const std::string& method,
                      const std::map<std::string, std::string>& params = {});

  // Called when Slack rejects the session; returns fresh credentials and the
  // call is retried once, or nullopt to let the rejection stand (and stop
  // asking). `slkx auth login` sessions renew themselves through Chrome this
  // way.
  using Refresher = std::function<std::optional<Credentials>()>;
  void set_refresher(Refresher r) { refresher_ = std::move(r); }

  // Follows response_metadata.next_cursor, concatenating `collection`.
  // `page_limit` caps pages so a typo cannot walk a 10k-channel workspace.
  nlohmann::json paginate(const std::string& method,
                          std::map<std::string, std::string> params,
                          const std::string& collection,
                          int page_limit = 10);

  // The WebSocket handshake (src/rtm.cpp) and file downloads present the same
  // session.
  const std::string& cookie() const { return creds_.cookie; }
  const std::string& user_agent() const { return creds_.user_agent; }

private:
  nlohmann::json call_once(const std::string& method,
                           const std::map<std::string, std::string>& params);

  Credentials creds_;
  Refresher refresher_;
};

}  // namespace slk::slack
