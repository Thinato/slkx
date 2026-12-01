#pragma once
#include <filesystem>
#include <string>

namespace slk {

struct Profile {
  std::string name = "default";
  std::string token;   // xoxc-...
  std::string cookie;  // xoxd-...
  std::string team;    // cosmetic, filled in by `auth status`

  // Set by `slkx auth login`, which captures the session from Chrome. Empty
  // for credentials copied by hand.
  std::string dbd;         // Chrome's device-bound companion to `d`
  double dbd_expires = 0;  // unix seconds; when another slkx's renewal is stale too
  std::string user_agent;  // the browser the session belongs to
  std::string url;         // https://acme.slack.com; API calls go to <url>/api/
  std::string team_id;     // picks the same workspace again on refresh
  bool browser = false;    // captured from slkx's Chrome profile

  // Not stored: true when the session came from the file alone and was
  // captured from Chrome, so slkx may renew it there when Slack rejects it.
  bool refreshable = false;
};

// ~/.config/slkx  (respects XDG_CONFIG_HOME)
std::filesystem::path config_dir();
std::filesystem::path profile_path(const std::string& name);
std::filesystem::path cache_path(const std::string& name);

// Which profile to use: --workspace flag > SLKX_WORKSPACE > "default".
std::string resolve_profile_name(const std::string& flag_value);

// The profile file alone: no environment, no flags, no check that anything is
// set. A missing file gives an empty Profile.
Profile read_profile_file(const std::string& name);

// Precedence, applied to each credential independently:
//   --token/--cookie > SLACK_CTOKEN/SLACK_DTOKEN env > profile file.
// A token or cookie from a flag or the environment drops the stored browser
// fields: a hand-copied `d` must never travel with a stale `dbd`.
// Throws std::runtime_error naming whichever credential is missing.
Profile load_profile(const std::string& name, const std::string& token_override,
                     const std::string& cookie_override);

// Writes 0600. The cookie is exactly as sensitive as the token. Replace this
// with a keychain backend before you hand the tool to anyone else: Keychain
// Services on macOS, libsecret on Linux, DPAPI on Windows.
void save_profile(const Profile& p);

}  // namespace slk
