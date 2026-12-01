// Self-check for slack::Client's renewal and routing: the real src/slack.cpp
// against a fake transport. A wrong branch here either loops relaunching
// Chrome or kills `keepalive` at the first expired `dbd`.

#include "http.hpp"
#include "slack.hpp"

#include <cassert>
#include <cstdio>
#include <deque>

namespace slk::http {

struct Sent {
  std::string url, cookie, user_agent;
};
std::vector<Sent> g_sent;
std::deque<Response> g_replies;

Response post_form(const std::string& url, const std::map<std::string, std::string>&,
                   const std::string& cookie, const std::string& user_agent) {
  g_sent.push_back({url, cookie, user_agent});
  assert(!g_replies.empty());
  auto r = g_replies.front();
  g_replies.pop_front();
  return r;
}

Response get(const std::string&, const std::string&, const std::string&) { return {}; }

}  // namespace slk::http

namespace {

using slk::http::g_replies;
using slk::http::g_sent;

const slk::http::Response kOk{200, R"({"ok":true})", ""};
const slk::http::Response kForbidden{403, "", ""};
const slk::http::Response kRejected{200, R"({"ok":false,"error":"invalid_auth"})", ""};
const slk::http::Response kNotFound{200, R"({"ok":false,"error":"channel_not_found"})", ""};

std::string code_of(slk::slack::Client& c) {
  try {
    c.call("auth.test");
  } catch (const slk::slack::ApiError& e) {
    return e.code;
  }
  return "ok";
}

}  // namespace

int main() {
  using slk::slack::Client;
  using slk::slack::Credentials;

  // Routing: copied credentials go to slack.com, a captured session to its
  // workspace host, each with its own cookie header and browser identity.
  {
    Client plain({"xoxc-1", "d=xoxd-1", "", ""});
    g_replies = {kOk};
    assert(code_of(plain) == "ok");
    assert(g_sent.back().url == "https://slack.com/api/auth.test");
    assert(g_sent.back().cookie == "d=xoxd-1");
    assert(g_sent.back().user_agent.empty());

    Client captured({"xoxc-2", "d=xoxd-2; dbd=b2", "UA/158", "https://acme.slack.com"});
    g_replies = {kOk};
    assert(code_of(captured) == "ok");
    assert(g_sent.back().url == "https://acme.slack.com/api/auth.test");
    assert(g_sent.back().cookie == "d=xoxd-2; dbd=b2");
    assert(g_sent.back().user_agent == "UA/158");
  }

  // No refresher: a rejection is just an error.
  {
    Client c({"xoxc-1", "d=old", "", ""});
    g_replies = {kForbidden};
    assert(code_of(c) == "invalid_auth");
  }

  // A 403, renewed, retried with the fresh session -- and armed again for the
  // next expiry, which is what keeps keepalive alive past 30 minutes.
  {
    int renewals = 0;
    Client c({"xoxc-1", "d=old", "", "https://acme.slack.com"});
    c.set_refresher([&]() -> std::optional<Credentials> {
      ++renewals;
      return Credentials{"xoxc-new", "d=new; dbd=n" + std::to_string(renewals), "", "https://acme.slack.com"};
    });
    g_sent.clear();
    g_replies = {kForbidden, kOk};
    assert(code_of(c) == "ok");
    assert(renewals == 1 && g_sent.size() == 2);
    assert(g_sent[1].cookie == "d=new; dbd=n1");

    g_replies = {kOk};  // fresh session keeps working, no renewal
    assert(code_of(c) == "ok" && renewals == 1);

    g_replies = {kRejected, kOk};  // ok:false invalid_auth renews too
    assert(code_of(c) == "ok" && renewals == 2);
    assert(g_sent.back().cookie == "d=new; dbd=n2");
  }

  // Renewed credentials that Slack still refuses: one retry, then the error.
  // No loop -- and no renewal on the next call either, or `notifications`,
  // which swallows errors per conversation, would launch Chrome for each one.
  {
    int renewals = 0;
    Client c({"xoxc-1", "d=old", "", ""});
    c.set_refresher([&]() -> std::optional<Credentials> {
      ++renewals;
      return Credentials{"xoxc-new", "d=new", "", ""};
    });
    g_sent.clear();
    g_replies = {kForbidden, kForbidden};
    assert(code_of(c) == "invalid_auth");
    assert(renewals == 1 && g_sent.size() == 2);
    g_replies = {kForbidden};
    assert(code_of(c) == "invalid_auth");
    assert(renewals == 1 && g_sent.size() == 3);
  }

  // A failed renewal disarms it: the next rejection does not launch Chrome again.
  {
    int renewals = 0;
    Client c({"xoxc-1", "d=old", "", ""});
    c.set_refresher([&]() -> std::optional<Credentials> {
      ++renewals;
      return std::nullopt;
    });
    g_replies = {kForbidden};
    assert(code_of(c) == "invalid_auth" && renewals == 1);
    g_replies = {kForbidden};
    assert(code_of(c) == "invalid_auth" && renewals == 1);
  }

  // Errors that are not about the session never trigger a renewal.
  {
    int renewals = 0;
    Client c({"xoxc-1", "d=old", "", ""});
    c.set_refresher([&]() -> std::optional<Credentials> {
      ++renewals;
      return std::nullopt;
    });
    g_replies = {kNotFound};
    assert(code_of(c) == "channel_not_found");
    g_replies = {{429, "", "30"}};
    assert(code_of(c) == "ratelimited");
    assert(renewals == 0);
  }

  std::puts("slack_client: all checks passed");
  return 0;
}
