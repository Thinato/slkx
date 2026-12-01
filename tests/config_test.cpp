// Self-check for the profile file: what survives a round trip, what a tampered
// file loses, and the rule that a hand-supplied credential never travels with
// the stored browser session. Runs against a throwaway XDG_CONFIG_HOME.

#include "config.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <unistd.h>

int main() {
  namespace fs = std::filesystem;
  const fs::path home = fs::temp_directory_path() / ("slkx-config-test-" + std::to_string(::getpid()));
  fs::remove_all(home);
  ::setenv("XDG_CONFIG_HOME", home.c_str(), 1);
  ::unsetenv("SLACK_CTOKEN");
  ::unsetenv("SLACK_DTOKEN");

  slk::Profile saved;
  saved.name = "t";
  saved.token = "xoxc-1";
  saved.cookie = "xoxd-1";
  saved.team = "Acme";
  saved.dbd = "bound";
  saved.dbd_expires = 1800000000;
  saved.user_agent = "UA/158";
  saved.url = "https://acme.slack.com";
  saved.team_id = "T1";
  saved.browser = true;
  slk::save_profile(saved);

  // Owner-only, and no temp file left behind.
  const auto path = slk::profile_path("t");
  assert((fs::status(path).permissions() & fs::perms::all) ==
         (fs::perms::owner_read | fs::perms::owner_write));
  assert(!fs::exists(path.string() + ".tmp"));

  {
    const auto p = slk::load_profile("t", "", "");
    assert(p.token == "xoxc-1" && p.cookie == "xoxd-1" && p.dbd == "bound");
    assert(p.dbd_expires == 1800000000);
    assert(p.user_agent == "UA/158" && p.url == "https://acme.slack.com");
    assert(p.browser && p.refreshable);
  }

  // A hand-supplied credential drops the whole browser session: a copied `d`
  // must never go out with the stored `dbd`, to the stored host, or be
  // "renewed" into a different session behind the user's back.
  {
    const auto p = slk::load_profile("t", "", "xoxd-copied");
    assert(p.cookie == "xoxd-copied" && p.token == "xoxc-1");
    assert(p.dbd.empty() && p.dbd_expires == 0 && p.url.empty() && p.user_agent.empty());
    assert(!p.browser && !p.refreshable);
  }
  {
    ::setenv("SLACK_CTOKEN", "xoxc-env", 1);
    const auto p = slk::load_profile("t", "", "");
    assert(p.token == "xoxc-env");
    assert(p.dbd.empty() && p.url.empty() && !p.refreshable);
    ::unsetenv("SLACK_CTOKEN");
  }

  // A tampered file: a non-Slack url and a header-injecting UA are dropped on
  // load, since the url receives the cookies and the UA becomes a header.
  {
    std::ofstream(path) << R"({"token":"xoxc-1","cookie":"xoxd-1","browser":true,"team_id":"T1",)"
                        << R"("url":"https://evil.io","user_agent":"UA\r\nX-Evil: 1"})";
    const auto p = slk::load_profile("t", "", "");
    assert(p.url.empty() && p.user_agent.empty());
  }

  // Fields of the wrong type read as missing; nothing throws.
  {
    std::ofstream(path) << R"({"token":"xoxc-1","cookie":"xoxd-1","dbd":5,"dbd_expires":"soon",)"
                        << R"("browser":"yes","team_id":["T1"]})";
    const auto p = slk::read_profile_file("t");
    assert(p.token == "xoxc-1" && p.dbd.empty() && p.dbd_expires == 0);
    assert(!p.browser && p.team_id.empty());
  }

  // An unreadable file reads as no profile, so `auth login` can replace it.
  {
    std::ofstream(path) << "{ truncated";
    const auto p = slk::read_profile_file("t");
    assert(p.token.empty() && !p.browser);
    bool threw = false;
    try {
      slk::load_profile("t", "", "");
    } catch (const std::runtime_error&) {
      threw = true;
    }
    assert(threw);
  }

  // A copied session never writes the browser fields.
  {
    slk::Profile copied;
    copied.name = "c";
    copied.token = "xoxc-2";
    copied.cookie = "xoxd-2";
    copied.dbd = "should-not-be-saved";
    slk::save_profile(copied);
    std::ifstream in(slk::profile_path("c"));
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    assert(text.find("should-not-be-saved") == std::string::npos);
  }

  fs::remove_all(home);
  std::puts("config: all checks passed");
  return 0;
}
