#pragma once
// Drives the user's own Chrome over the DevTools protocol to capture a Slack
// session: `slkx auth login`, and the headless renewal behind it.
//
// Chrome binds a Slack session to the device with a short-lived `dbd` cookie
// that only Chrome can renew, so copying `d` out of DevTools no longer works.
// Instead slkx keeps its own Chrome profile (config_dir()/chrome-profile),
// the user signs in there once, and slkx reads the token and cookies back out
// whenever it needs them -- with a window the first time, headless after.
//
// The pure parsing lives in chrome_login.hpp; this is the process and pipe
// plumbing around it. Chrome is driven with --remote-debugging-pipe: the
// protocol runs over two inherited file descriptors, so no DevTools port is
// ever open for another local user or a web page to reach.

#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "chrome_login.hpp"

namespace slk::chrome {

struct Options {
  bool headless = false;
  int timeout_seconds = 300;  // how long to wait for the user to sign in
  // Launch with this User-Agent instead of Chrome's own. Headless Chrome
  // calls itself "HeadlessChrome"; a renewal passes the UA saved at login so
  // Slack keeps seeing the session under the same browser.
  std::string user_agent;
  // The workspace being renewed (https://acme.slack.com), and whether its
  // session had a `dbd`. When set, capture waits up to 15s for Chrome to
  // renew that workspace's `dbd` before reading the cookies.
  std::string renew_origin;
  bool expect_dbd = false;
};

struct Capture {
  std::vector<Team> teams;
  nlohmann::json cookies;  // Storage.getCookies, Slack hosts only
  std::string user_agent;  // navigator.userAgent, already safe_user_agent()'d
};

// config_dir()/chrome-profile, created 0700 with a marker file. Refuses a
// non-empty directory without the marker rather than drive a profile slkx
// did not create.
std::filesystem::path profile_dir();

// Opens Slack in slkx's Chrome profile, waits until a workspace token is in
// localStorage, reads the cookies and closes Chrome. Throws std::runtime_error
// with a user-facing message on failure, including when `stop` turns true.
Capture capture(const Options& opts, const std::atomic<bool>& stop);

// An exclusive lock on slkx's Chrome profile, held across a capture and the
// profile write that follows. Chrome allows one process per profile; a second
// slkx renewing at the same moment waits here instead of failing.
class ProfileLock {
public:
  ProfileLock();
  ~ProfileLock();
  ProfileLock(const ProfileLock&) = delete;
  ProfileLock& operator=(const ProfileLock&) = delete;

private:
  int fd_ = -1;
};

}  // namespace slk::chrome
