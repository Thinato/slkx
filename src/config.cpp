#include "config.hpp"

#include <nlohmann/json.hpp>

#include "chrome_login.hpp"

#include <cstdlib>
#include <fstream>
#include <stdexcept>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace slk {
namespace {

std::string env(const char* key) {
  const char* v = std::getenv(key);
  return v ? std::string(v) : std::string();
}

}  // namespace

std::filesystem::path config_dir() {
  std::string xdg = env("XDG_CONFIG_HOME");
  std::filesystem::path base;
  if (!xdg.empty()) {
    base = xdg;
  } else {
    std::string home = env("HOME");
    if (home.empty()) home = env("USERPROFILE");
    if (home.empty()) throw std::runtime_error("cannot locate home directory");
    base = std::filesystem::path(home) / ".config";
  }
  return base / "slkx";
}

std::filesystem::path profile_path(const std::string& name) {
  return config_dir() / (name + ".json");
}

std::filesystem::path cache_path(const std::string& name) {
  return config_dir() / (name + ".channels.json");
}

std::string resolve_profile_name(const std::string& flag_value) {
  if (!flag_value.empty()) return flag_value;
  std::string e = env("SLKX_WORKSPACE");
  if (!e.empty()) return e;
  return "default";
}

Profile read_profile_file(const std::string& name) {
  Profile p;
  p.name = name;

  const auto path = profile_path(name);
  if (std::filesystem::exists(path)) {
    std::ifstream in(path);
    // An unreadable file counts as no profile: load_profile then names the
    // missing credentials, and `auth login` can write a fresh one over it.
    const auto j = nlohmann::json::parse(in, nullptr, false);
    if (!j.is_object()) return p;
    // detail::str: a field of the wrong type reads as missing instead of
    // throwing, so a damaged file never blocks `auth login` from replacing it.
    using chrome::detail::str;
    p.token = str(j, "token");
    p.cookie = str(j, "cookie");
    p.team = str(j, "team");
    p.dbd = str(j, "dbd");
    p.dbd_expires = chrome::detail::num(j, "dbd_expires");
    p.user_agent = chrome::safe_user_agent(str(j, "user_agent"));
    // Re-checked on load: this host receives the session cookies.
    p.url = chrome::team_origin(str(j, "url"));
    p.team_id = str(j, "team_id");
    p.browser = j.contains("browser") && j["browser"].is_boolean() && j["browser"].get<bool>();
  }
  return p;
}

Profile load_profile(const std::string& name, const std::string& token_override,
                     const std::string& cookie_override) {
  Profile p = read_profile_file(name);

  bool overridden = false;
  auto take = [&](std::string& field, const std::string& value) {
    if (value.empty()) return;
    field = value;
    overridden = true;
  };
  take(p.token, env("SLACK_CTOKEN"));
  take(p.cookie, env("SLACK_DTOKEN"));
  take(p.token, token_override);
  take(p.cookie, cookie_override);
  if (overridden) {
    p.dbd.clear();
    p.dbd_expires = 0;
    p.user_agent.clear();
    p.url.clear();
    p.browser = false;
  }
  p.refreshable = p.browser && !p.team_id.empty();

  std::string missing;
  if (p.token.empty()) missing = "SLACK_CTOKEN";
  if (p.cookie.empty()) missing += (missing.empty() ? "" : " and ") + std::string("SLACK_DTOKEN");
  if (!missing.empty()) {
    throw std::runtime_error(
        "no Slack session for profile '" + name + "': missing " + missing +
        ".\nSign in through Chrome with:\n  slkx auth login\n"
        "or export SLACK_CTOKEN (xoxc-...) and SLACK_DTOKEN (xoxd-...).");
  }
  return p;
}

void save_profile(const Profile& p) {
  std::filesystem::create_directories(config_dir());
  const auto path = profile_path(p.name);

  nlohmann::json j;
  j["token"] = p.token;
  j["cookie"] = p.cookie;
  j["team"] = p.team;
  if (p.browser) {
    j["dbd"] = p.dbd;
    j["dbd_expires"] = p.dbd_expires;
    j["user_agent"] = p.user_agent;
    j["url"] = p.url;
    j["team_id"] = p.team_id;
    j["browser"] = true;
  }

  // Written aside, 0600 before the secrets go in, then renamed over the old
  // file: a concurrent reader (a renewal in another slkx) sees the old
  // profile or the new one, never half of one.
  auto tmp = path;
  tmp += ".tmp";
  { std::ofstream touch(tmp, std::ios::trunc); }
#if !defined(_WIN32)
  ::chmod(tmp.c_str(), S_IRUSR | S_IWUSR);
#endif
  {
    std::ofstream out(tmp, std::ios::trunc);
    out << j.dump(2) << "\n";
    if (!out.flush()) throw std::runtime_error("could not write " + tmp.string());
  }
  std::filesystem::rename(tmp, path);
}

}  // namespace slk
