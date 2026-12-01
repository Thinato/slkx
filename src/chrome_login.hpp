#pragma once
// The pure half of `slkx auth login`: everything that turns what Chrome hands
// back into a Slack session. The process and DevTools plumbing is in
// src/chrome.cpp. Header-only and self-checked in tests/chrome_login_test.cpp,
// because each of these reads input that a web page or the browser controls.
//
// The flow follows slackcli's `auth login-auto` (shaharia-lab/slackcli, MIT).

#include <nlohmann/json.hpp>

#include <cctype>
#include <ctime>
#include <string>
#include <vector>

namespace slk::chrome {

// "https://acme.slack.com/" -> "https://acme.slack.com". Every value that
// later receives the session cookie goes through here, so only a bare https
// origin on slack.com or one of its subdomains passes: no userinfo, no port,
// no path beyond "/". app.slack.com is the client shell, not a workspace.
inline std::string team_origin(const std::string& url) {
  const std::string scheme = "https://";
  if (url.compare(0, scheme.size(), scheme) != 0) return "";
  std::string host = url.substr(scheme.size());
  if (!host.empty() && host.back() == '/') host.pop_back();
  if (host.empty()) return "";
  for (auto& c : host) {
    const auto u = static_cast<unsigned char>(c);
    if (!(std::isalnum(u) || c == '-' || c == '.')) return "";  // '/', '@', ':', '?', '#'
    c = static_cast<char>(std::tolower(u));
  }
  const std::string apex = "slack.com";
  const bool sub = host.size() > apex.size() + 1 &&
                   host.compare(host.size() - apex.size() - 1, std::string::npos, "." + apex) == 0;
  if (!sub || host == "app.slack.com" || host.front() == '.' ||
      host.find("..") != std::string::npos) {
    return "";
  }
  return scheme + host;
}

namespace detail {

// json::value() throws when the key holds another type; this reads input a web
// page wrote, so a wrong type is just a missing value.
inline std::string str(const nlohmann::json& j, const char* key) {
  const auto it = j.find(key);
  return it != j.end() && it->is_string() ? it->get<std::string>() : "";
}

inline double num(const nlohmann::json& j, const char* key) {
  const auto it = j.find(key);
  return it != j.end() && it->is_number() ? it->get<double>() : 0;
}

}  // namespace detail

struct Team {
  std::string id;
  std::string name;
  std::string origin;  // https://acme.slack.com
  std::string token;   // xoxc-...
};

// The web client keeps one entry per signed-in workspace under
// localStorage.localConfig_v2.teams. Entries without an xoxc token or a
// workspace URL that passes team_origin are skipped.
inline std::vector<Team> teams_from_local_config(const std::string& raw) {
  std::vector<Team> teams;
  const auto j = nlohmann::json::parse(raw, nullptr, false);
  if (!j.is_object() || !j.contains("teams") || !j["teams"].is_object()) return teams;
  for (const auto& [key, t] : j["teams"].items()) {
    if (!t.is_object()) continue;
    const std::string token = detail::str(t, "token");
    std::string origin = team_origin(detail::str(t, "url"));
    if (origin.empty() && !detail::str(t, "domain").empty()) {
      origin = team_origin("https://" + detail::str(t, "domain") + ".slack.com");
    }
    if (token.rfind("xoxc-", 0) != 0 || origin.empty()) continue;
    const std::string id = detail::str(t, "id");
    teams.push_back({id.empty() ? key : id, detail::str(t, "name"), origin, token});
  }
  return teams;
}

struct Cookies {
  std::string d;         // xoxd-..., percent-encoded, sent verbatim
  std::string dbd;       // device-bound companion; empty if the session has none
  double dbd_expires = 0;  // unix seconds
};

namespace detail {

// "a.b.slack.com" ends with ".slack.com" (the dot included).
inline bool is_subdomain(const std::string& host, const std::string& parent) {
  return host.size() > parent.size() + 1 &&
         host.compare(host.size() - parent.size() - 1, std::string::npos, "." + parent) == 0;
}

// Would Chrome send this cookie to `host`? DevTools reports a domain cookie
// with a leading dot, which also covers subdomains; a host-only cookie has no
// dot and goes to that exact host alone.
inline bool domain_matches(const std::string& cookie_domain, const std::string& host) {
  if (cookie_domain.empty()) return false;
  if (cookie_domain.front() != '.') return cookie_domain == host;
  const std::string d = cookie_domain.substr(1);
  return d == host || is_subdomain(host, d);
}


// A partitioned cookie belongs to whatever top-level site embedded Slack, not
// to Slack itself; only the partition Slack keeps for itself counts.
inline bool usable_partition(const nlohmann::json& c) {
  if (!c.contains("partitionKey") || c["partitionKey"].is_null()) return true;
  const auto& k = c["partitionKey"];
  if (k.is_string()) return k.get<std::string>() == "https://slack.com";
  if (!k.is_object() || str(k, "topLevelSite") != "https://slack.com") return false;
  const auto cross = k.find("hasCrossSiteAncestor");
  return cross == k.end() || (cross->is_boolean() && !cross->get<bool>());
}

}  // namespace detail

// Cookies for any Slack host, the only ones slkx keeps from the browser.
inline bool is_slack_cookie_domain(std::string domain) {
  if (!domain.empty() && domain.front() == '.') domain.erase(0, 1);
  return domain == "slack.com" || detail::is_subdomain(domain, "slack.com");
}

// Picks the `d` and `dbd` cookies Chrome would send on <origin>/api/ from a
// Storage.getCookies result. `dbd` is kept only when exactly one value applies:
// two different ones mean we cannot tell which the browser would send.
inline Cookies pick_cookies(const nlohmann::json& cookies, const std::string& origin) {
  Cookies out;
  const std::string host = origin.substr(origin.find("://") + 3);
  std::string dbd;
  bool ambiguous = false;
  for (const auto& c : cookies) {
    if (!c.is_object()) continue;
    const std::string name = detail::str(c, "name");
    const std::string value = detail::str(c, "value");
    const std::string domain = detail::str(c, "domain");
    if (value.empty() || !detail::domain_matches(domain, host) || !detail::usable_partition(c)) {
      continue;
    }
    if (name == "d" && value.rfind("xoxd-", 0) == 0 && out.d.empty()) {
      out.d = value;
    } else if (name == "dbd") {
      const std::string path = detail::str(c, "path");
      if (path != "/" && path != "/api" && path != "/api/") continue;
      if (!dbd.empty() && dbd != value) ambiguous = true;
      dbd = value;
      out.dbd_expires = detail::num(c, "expires");
    }
  }
  if (!ambiguous) out.dbd = dbd;
  if (ambiguous) out.dbd_expires = 0;
  return out;
}

// Whether a renewal can stop waiting for Chrome. An expired `dbd` is not
// there at all -- Chrome drops it -- so when the session had one, a missing one
// means "not renewed yet", not "nothing to renew". Two minutes of life left
// counts as renewed; Chrome reports a session cookie with expires <= 0.
inline bool dbd_ready(const Cookies& c, bool expect_dbd, double now) {
  if (c.dbd.empty()) return !expect_dbd;
  return c.dbd_expires <= 0 || c.dbd_expires - now >= 120;
}

// The Cookie header slkx sends to Slack hosts.
inline std::string cookie_header(const std::string& d, const std::string& dbd) {
  return dbd.empty() ? "d=" + d : "d=" + d + "; dbd=" + dbd;
}

// The browser's own User-Agent, replayed so Slack sees the session under the
// browser it belongs to (some workspaces sign the account out everywhere when
// it shows up under another). Printable ASCII only, since it becomes a header.
inline std::string safe_user_agent(const std::string& ua) {
  if (ua.empty() || ua.size() > 1024) return "";
  for (unsigned char c : ua) {
    if (c < 0x20 || c > 0x7e) return "";
  }
  return ua;
}

}  // namespace slk::chrome
