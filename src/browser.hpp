#pragma once
// The browser identity slkx presents to Slack. Shared by the HTTP transport
// (src/http.cpp) and the WebSocket handshake (src/rtm.cpp) so the two cannot
// drift into a contradictory signature.
//
// A session captured by `slkx auth login` carries its browser's real
// User-Agent; the client hints are derived from it so they always agree.
// Copied credentials fall back to kUserAgent.
//
// ponytail: fallback is Chrome 150 / macOS. Bump it if Slack starts rejecting
// the shape.

#include <cctype>
#include <string>
#include <vector>

namespace slk {

inline constexpr const char* kUserAgent =
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/150.0.0.0 Safari/537.36";

inline constexpr const char* kOrigin = "https://app.slack.com";

// "…Chrome/158.0.8127.37 …" -> "158"; "" when the UA names no Chrome.
inline std::string chrome_major(const std::string& ua) {
  const auto at = ua.find("Chrome/");
  if (at == std::string::npos) return "";
  std::string major;
  for (auto i = at + 7; i < ua.size() && std::isdigit(static_cast<unsigned char>(ua[i])); ++i) {
    major += ua[i];
  }
  return major;
}

// The Sec-Ch-Ua pair Chrome sends alongside that User-Agent.
inline std::vector<std::string> client_hint_headers(const std::string& ua) {
  std::string major = chrome_major(ua);
  if (major.empty()) major = chrome_major(kUserAgent);
  std::string platform = "macOS";
  if (ua.find("Windows") != std::string::npos) platform = "Windows";
  else if (ua.find("Linux") != std::string::npos) platform = "Linux";
  return {
      "Sec-Ch-Ua: \"Chromium\";v=\"" + major + "\", \"Not:A-Brand\";v=\"24\", "
          "\"Google Chrome\";v=\"" + major + "\"",
      "Sec-Ch-Ua-Platform: \"" + platform + "\"",
  };
}

}  // namespace slk
