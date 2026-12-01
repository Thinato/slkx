#include "slack.hpp"

#include "http.hpp"

namespace slk::slack {
namespace {
// Copied credentials have no workspace URL. A session from `slkx auth login`
// talks to its workspace host, where Chrome scopes the `dbd` cookie; that also
// covers Enterprise Grid.
constexpr const char* kDefaultBase = "https://slack.com";
}

nlohmann::json Client::call(const std::string& method,
                            const std::map<std::string, std::string>& params) {
  try {
    return call_once(method, params);
  } catch (const ApiError& e) {
    if (!refresher_ || (e.code != "invalid_auth" && e.code != "not_authed")) throw;
    auto fresh = refresher_();
    // A failed renewal will not do better on the next call: stop trying, so a
    // broken setup does not launch Chrome once per request. A successful one
    // stays armed -- keepalive outlives many 30-minute `dbd` lifetimes.
    if (!fresh) {
      refresher_ = nullptr;
      throw;
    }
    creds_ = std::move(*fresh);
  }
  // Not call(): fresh credentials Slack still refuses end here, no loop. They
  // also disarm the refresher, or a caller that swallows errors per item
  // (`notifications`) would launch Chrome once per item.
  try {
    return call_once(method, params);
  } catch (const ApiError& e) {
    if (e.code == "invalid_auth" || e.code == "not_authed") refresher_ = nullptr;
    throw;
  }
}

nlohmann::json Client::call_once(const std::string& method,
                                 const std::map<std::string, std::string>& params) {
  // The web client puts the token in the body, never in an Authorization
  // header: a bearer header alongside browser-shaped headers is a contradictory
  // signature that trips Slack's anomaly detection.
  auto p = params;
  p["token"] = creds_.token;
  const std::string base = creds_.base_url.empty() ? kDefaultBase : creds_.base_url;
  auto resp = http::post_form(base + "/api/" + method, p, creds_.cookie, creds_.user_agent);

  // Not retrying here on purpose. When you do want backoff, this is the only
  // place that needs to change: sleep resp.retry_after seconds and re-issue.
  if (resp.status == 429) {
    throw ApiError("ratelimited", "rate limited by Slack; Retry-After: " +
                                      (resp.retry_after.empty() ? "unknown"
                                                                : resp.retry_after));
  }

  nlohmann::json j;
  try {
    j = nlohmann::json::parse(resp.body);
  } catch (const std::exception& e) {
    // A Chrome session is device-bound: it also needs a short-lived `dbd`
    // cookie that only Chrome can renew. Without it Slack answers 403 with an
    // empty body instead of ok:false, so this is where that failure lands.
    if (resp.status == 401 || resp.status == 403) {
      throw ApiError("invalid_auth",
                     method + ": Slack answered HTTP " + std::to_string(resp.status) +
                         " and refused the session. Sign in with `slkx auth login`: "
                         "Chrome binds Slack sessions to the device, so values "
                         "copied from its DevTools are refused.");
    }
    throw ApiError("bad_response", method + ": could not parse the response (HTTP " +
                                       std::to_string(resp.status) + "): " + e.what());
  }

  if (!j.value("ok", false)) {
    std::string code = j.value("error", "unknown_error");
    if (code == "invalid_auth" || code == "not_authed") {
      throw ApiError(code, method +
                               ": Slack rejected the session. Sign in again with "
                               "`slkx auth login`, or re-copy SLACK_CTOKEN and "
                               "SLACK_DTOKEN from the Slack web client.");
    }
    std::string detail = method + ": " + code;
    if (j.contains("needed")) detail += " (needs scope: " + j["needed"].get<std::string>() + ")";
    throw ApiError(code, detail);
  }
  return j;
}

nlohmann::json Client::paginate(const std::string& method,
                                std::map<std::string, std::string> params,
                                const std::string& collection,
                                int page_limit) {
  nlohmann::json all = nlohmann::json::array();
  std::string cursor;

  for (int page = 0; page < page_limit; ++page) {
    if (!cursor.empty()) params["cursor"] = cursor;
    auto j = call(method, params);

    if (j.contains(collection) && j[collection].is_array()) {
      for (auto& item : j[collection]) all.push_back(item);
    }

    cursor.clear();
    if (j.contains("response_metadata")) {
      cursor = j["response_metadata"].value("next_cursor", "");
    }
    if (cursor.empty()) break;
  }
  return all;
}

}  // namespace slk::slack
