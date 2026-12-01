// Self-check for chrome_login.hpp and the client hints in browser.hpp. Every
// value here comes from Chrome or a web page and decides where the session
// cookies go, so the parsing is pinned down.

#include "browser.hpp"
#include "chrome_login.hpp"

#include <cassert>
#include <cstdio>

int main() {
  using namespace slk::chrome;

  // team_origin: the gate for every host that receives the cookies.
  assert(team_origin("https://acme.slack.com/") == "https://acme.slack.com");
  assert(team_origin("https://acme.slack.com") == "https://acme.slack.com");
  assert(team_origin("https://ACME.Slack.com/") == "https://acme.slack.com");
  assert(team_origin("https://acme.enterprise.slack.com/") == "https://acme.enterprise.slack.com");
  assert(team_origin("http://acme.slack.com/").empty());             // no TLS
  assert(team_origin("https://app.slack.com/").empty());             // the client shell
  assert(team_origin("https://slack.com/").empty());                 // no workspace
  assert(team_origin("https://acme.slack.com.evil.io/").empty());    // suffix
  assert(team_origin("https://evil.io/acme.slack.com").empty());     // in the path
  assert(team_origin("https://acme.slack.com@evil.io/").empty());    // userinfo
  assert(team_origin("https://evil.io@acme.slack.com/").empty());    // userinfo, reversed
  assert(team_origin("https://acme.slack.com:8443/").empty());       // port
  assert(team_origin("https://acme.slack.com/client").empty());      // path
  assert(team_origin("https://acme.slack.com/?x=1").empty());        // query
  assert(team_origin("https://.slack.com/").empty());
  assert(team_origin("https://acme..slack.com/").empty());
  assert(team_origin("https://acmeslack.com/").empty());
  assert(team_origin("").empty());

  // localConfig_v2, shaped as the web client stores it.
  {
    const auto teams = teams_from_local_config(R"({"teams":{
      "T1":{"id":"T1","name":"Acme","url":"https://acme.slack.com/","token":"xoxc-1"},
      "T2":{"id":"T2","name":"No token","url":"https://beta.slack.com/"},
      "T3":{"id":"T3","name":"Evil","url":"https://evil.io/","token":"xoxc-3"},
      "T4":{"id":"T4","name":"By domain","domain":"gamma","token":"xoxc-4"},
      "T5":{"id":"T5","name":"Bot token","url":"https://delta.slack.com/","token":"xoxb-5"}
    }})");
    assert(teams.size() == 2);
    assert(teams[0].id == "T1" && teams[0].name == "Acme");
    assert(teams[0].origin == "https://acme.slack.com" && teams[0].token == "xoxc-1");
    assert(teams[1].id == "T4" && teams[1].origin == "https://gamma.slack.com");
  }
  assert(teams_from_local_config("").empty());
  assert(teams_from_local_config("not json").empty());
  assert(teams_from_local_config(R"({"teams":[]})").empty());
  assert(teams_from_local_config("null").empty());
  // A page can write anything there: wrong types are skipped, never thrown.
  assert(teams_from_local_config(
             R"({"teams":{"T1":{"id":7,"name":null,"url":"https://acme.slack.com/","token":"xoxc-1"},
                          "T2":{"token":42,"url":"https://beta.slack.com/"}}})")
             .size() == 1);

  // Cookies: `d` on .slack.com, `dbd` scoped to the workspace's /api path.
  const std::string acme = "https://acme.slack.com";
  {
    const auto c = pick_cookies(nlohmann::json::parse(R"([
      {"name":"d","value":"xoxd-abc%2F","domain":".slack.com","path":"/"},
      {"name":"dbd","value":"bound-1","domain":"acme.slack.com","path":"/api","expires":1800000000},
      {"name":"dbd","value":"other-ws","domain":"beta.slack.com","path":"/api","expires":1800000001},
      {"name":"b","value":"tracking","domain":".slack.com","path":"/"}
    ])"), acme);
    assert(c.d == "xoxd-abc%2F");  // verbatim: still percent-encoded
    assert(c.dbd == "bound-1");
    assert(c.dbd_expires == 1800000000);
    assert(cookie_header(c.d, c.dbd) == "d=xoxd-abc%2F; dbd=bound-1");
  }
  {
    // A `dbd` partitioned under another top-level site is not Slack's own.
    const auto c = pick_cookies(nlohmann::json::parse(R"([
      {"name":"d","value":"xoxd-abc","domain":".slack.com","path":"/"},
      {"name":"dbd","value":"embedded","domain":".slack.com","path":"/",
       "partitionKey":{"topLevelSite":"https://evil.io","hasCrossSiteAncestor":false}}
    ])"), acme);
    assert(c.d == "xoxd-abc");
    assert(c.dbd.empty());
    assert(cookie_header(c.d, c.dbd) == "d=xoxd-abc");
  }
  {
    // A partition with a cross-site ancestor is not Slack's own either.
    const auto c = pick_cookies(nlohmann::json::parse(R"([
      {"name":"dbd","value":"framed","domain":".slack.com","path":"/",
       "partitionKey":{"topLevelSite":"https://slack.com","hasCrossSiteAncestor":true}}
    ])"), acme);
    assert(c.dbd.empty());
  }
  {
    // A host-only cookie (no leading dot) goes to its exact host alone: one
    // set on slack.com is not sent to acme.slack.com, so it must neither be
    // picked nor make the real one look ambiguous.
    const auto c = pick_cookies(nlohmann::json::parse(R"([
      {"name":"dbd","value":"apex-only","domain":"slack.com","path":"/"},
      {"name":"dbd","value":"real","domain":"acme.slack.com","path":"/api"}
    ])"), acme);
    assert(c.dbd == "real");
  }
  {
    // Slack's own partition counts.
    const auto c = pick_cookies(nlohmann::json::parse(R"([
      {"name":"dbd","value":"own","domain":".slack.com","path":"/",
       "partitionKey":{"topLevelSite":"https://slack.com","hasCrossSiteAncestor":false}}
    ])"), acme);
    assert(c.dbd == "own");
  }
  {
    // Two different values could both apply: refuse to guess.
    const auto c = pick_cookies(nlohmann::json::parse(R"([
      {"name":"dbd","value":"one","domain":"acme.slack.com","path":"/api"},
      {"name":"dbd","value":"two","domain":".slack.com","path":"/"}
    ])"), acme);
    assert(c.dbd.empty() && c.dbd_expires == 0);
  }
  {
    // Wrong path, wrong host, not an xoxd: none of them are the session.
    const auto c = pick_cookies(nlohmann::json::parse(R"([
      {"name":"dbd","value":"files-only","domain":"acme.slack.com","path":"/files"},
      {"name":"d","value":"xoxd-elsewhere","domain":"slack.com.evil.io","path":"/"},
      {"name":"d","value":"not-a-session","domain":".slack.com","path":"/"}
    ])"), acme);
    assert(c.d.empty() && c.dbd.empty());
  }

  {
    // Same for cookie fields of the wrong type.
    const auto c = pick_cookies(nlohmann::json::parse(R"([
      {"name":"d","value":7,"domain":".slack.com"},
      {"name":"dbd","value":"x","domain":".slack.com","path":null,"expires":"soon"},
      "not an object"
    ])"), acme);
    assert(c.d.empty() && c.dbd.empty());
  }

  // Which cookies slkx keeps from the browser at all.
  assert(is_slack_cookie_domain(".slack.com"));
  assert(is_slack_cookie_domain("slack.com"));
  assert(is_slack_cookie_domain("acme.slack.com"));
  assert(is_slack_cookie_domain(".files.slack.com"));
  assert(!is_slack_cookie_domain("evilslack.com"));
  assert(!is_slack_cookie_domain("slack.com.evil.io"));
  assert(!is_slack_cookie_domain(".google.com"));

  // When a renewal may stop waiting for Chrome. An expired `dbd` is simply
  // missing, so missing means "not yet" for a session that had one.
  {
    const double now = 1'800'000'000;
    Cookies none;
    assert(!dbd_ready(none, true, now));   // had one, gone: keep waiting
    assert(dbd_ready(none, false, now));   // never had one: nothing to wait for
    Cookies fresh{"xoxd-1", "b", now + 1800};
    assert(dbd_ready(fresh, true, now));
    Cookies dying{"xoxd-1", "b", now + 60};
    assert(!dbd_ready(dying, true, now));  // under 2 minutes left
    Cookies session_cookie{"xoxd-1", "b", -1};
    assert(dbd_ready(session_cookie, true, now));
  }

  // User-Agent: becomes a header, so printable ASCII only.
  const std::string ua =
      "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 "
      "(KHTML, like Gecko) Chrome/158.0.8127.37 Safari/537.36";
  assert(safe_user_agent(ua) == ua);
  assert(safe_user_agent("Mozilla/5.0\r\nX-Injected: 1").empty());
  assert(safe_user_agent(std::string(1025, 'a')).empty());
  assert(safe_user_agent("").empty());

  // Client hints must name the same Chrome as the User-Agent.
  assert(slk::chrome_major(ua) == "158");
  assert(slk::chrome_major("Mozilla/5.0 Firefox/140.0").empty());
  {
    const auto hints = slk::client_hint_headers(ua);
    assert(hints.size() == 2);
    assert(hints[0] ==
           R"(Sec-Ch-Ua: "Chromium";v="158", "Not:A-Brand";v="24", "Google Chrome";v="158")");
    assert(hints[1] == R"(Sec-Ch-Ua-Platform: "macOS")");
    const auto linux_hints = slk::client_hint_headers(
        "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
        "Chrome/157.0.0.0 Safari/537.36");
    assert(linux_hints[0].find(R"(v="157")") != std::string::npos);
    assert(linux_hints[1] == R"(Sec-Ch-Ua-Platform: "Linux")");
    // No captured UA: the fallback's version, never an empty one.
    assert(slk::client_hint_headers("")[0].find(R"(v="150")") != std::string::npos);
  }

  std::puts("chrome_login: all checks passed");
  return 0;
}
