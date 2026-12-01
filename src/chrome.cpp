#include "chrome.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "config.hpp"

extern char** environ;

namespace slk::chrome {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr const char* kStartUrl = "https://app.slack.com/client";
constexpr const char* kMarker = ".slkx-chrome-profile";

bool executable(const std::filesystem::path& p) {
  return !p.empty() && ::access(p.c_str(), X_OK) == 0 && std::filesystem::is_regular_file(p);
}

std::filesystem::path find_browser() {
  if (const char* env = std::getenv("SLKX_BROWSER"); env && *env) {
    if (!executable(env)) throw std::runtime_error(std::string("SLKX_BROWSER is not an executable: ") + env);
    return env;
  }
#if defined(__APPLE__)
  const char* apps[] = {"Google Chrome", "Microsoft Edge", "Chromium", "Brave Browser"};
  std::vector<std::filesystem::path> roots = {"/Applications"};
  if (const char* home = std::getenv("HOME")) roots.push_back(std::filesystem::path(home) / "Applications");
  for (const auto& root : roots) {
    for (const char* app : apps) {
      const auto p = root / (std::string(app) + ".app") / "Contents" / "MacOS" / app;
      if (executable(p)) return p;
    }
  }
#else
  const char* names[] = {"google-chrome", "google-chrome-stable", "chromium",
                         "chromium-browser", "microsoft-edge", "brave-browser"};
  const char* path = std::getenv("PATH");
  std::stringstream dirs(path ? path : "/usr/bin");
  std::vector<std::string> split;
  for (std::string d; std::getline(dirs, d, ':');) split.push_back(d);
  for (const char* name : names) {
    for (const auto& d : split) {
      const auto p = std::filesystem::path(d) / name;
      if (executable(p)) return p;
    }
  }
#endif
  throw std::runtime_error(
      "no Chrome-family browser found (Chrome, Edge, Chromium or Brave). "
      "Point SLKX_BROWSER at one.");
}

// A pipe end moved to fd >= 10 and closed on exec. Above 10 so that
// dup2(fd, 3) and dup2(fd, 4) in the child never meet an fd that is already 3
// or 4 -- dup2 onto itself would keep the close-on-exec flag and Chrome would
// start without its pipe.
int high_cloexec(int fd) {
  const int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, 10);
  ::close(fd);
  if (moved < 0) throw std::runtime_error("could not set up the pipe to Chrome");
  return moved;
}

// The Chrome process, shut down on every exit path. `to_chrome` and
// `from_chrome` are the parent's ends of the DevTools pipe; Chrome reads
// commands on fd 3 and writes replies on fd 4.
class Browser {
public:
  Browser(const std::vector<std::string>& argv, int& to_chrome, int& from_chrome) {
    int down[2], up[2];
    if (::pipe(down) != 0) throw std::runtime_error("could not set up the pipe to Chrome");
    if (::pipe(up) != 0) {
      ::close(down[0]);
      ::close(down[1]);
      throw std::runtime_error("could not set up the pipe to Chrome");
    }
    for (int* fd : {&down[0], &down[1], &up[0], &up[1]}) *fd = high_cloexec(*fd);

    std::vector<char*> args;
    for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, down[0], 3);
    posix_spawn_file_actions_adddup2(&fa, up[1], 4);
    const int rc = posix_spawn(&pid_, args[0], &fa, nullptr, args.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    ::close(down[0]);
    ::close(up[1]);
    if (rc != 0) {
      ::close(down[1]);
      ::close(up[0]);
      throw std::runtime_error("could not start " + argv[0]);
    }
    to_chrome = down[1];
    from_chrome = up[0];
  }

  Browser(const Browser&) = delete;
  Browser& operator=(const Browser&) = delete;

  // A Chrome that was asked to close gets to exit on its own; anything else
  // (an error before that point) is stopped straight away.
  ~Browser() {
    if (close_sent_) {
      stop();
    } else {
      kill_now();
    }
  }

  void close_sent() { close_sent_ = true; }

  bool running() {
    if (exited_) return false;
    int status = 0;
    if (::waitpid(pid_, &status, WNOHANG) == pid_) exited_ = true;
    return !exited_;
  }

  bool wait_exit(std::chrono::milliseconds limit) {
    const auto until = Clock::now() + limit;
    while (running() && Clock::now() < until) std::this_thread::sleep_for(50ms);
    return !running();
  }

  // After Browser.close: Chrome must exit on its own. A signal right after
  // the close discards the cookies written during the run on Chrome 158 --
  // the renewed `dbd` would never reach the profile (slackcli #569).
  void stop() {
    if (!running()) return;
    if (wait_exit(5s)) return;
    ::kill(pid_, SIGTERM);
    if (wait_exit(3s)) return;
    ::kill(pid_, SIGKILL);
    wait_exit(2s);
  }

  void kill_now() {
    if (!running()) return;
    ::kill(pid_, SIGTERM);
    if (!wait_exit(3s)) ::kill(pid_, SIGKILL);
    wait_exit(2s);
  }

private:
  pid_t pid_ = -1;
  bool exited_ = false;
  bool close_sent_ = false;
};

// Writing to the pipe of a Chrome that just died raises SIGPIPE, which would
// kill slkx mid-renewal. Ignored for the capture only: `slkx read | head`
// still relies on the default to end quietly.
class IgnoreSigpipe {
public:
  IgnoreSigpipe() : previous_(std::signal(SIGPIPE, SIG_IGN)) {}
  ~IgnoreSigpipe() { std::signal(SIGPIPE, previous_); }
  IgnoreSigpipe(const IgnoreSigpipe&) = delete;
  IgnoreSigpipe& operator=(const IgnoreSigpipe&) = delete;

private:
  void (*previous_)(int);
};

// Request/response over the DevTools pipe: NUL-terminated JSON each way.
// Replies arrive on the reader thread and are matched to callers by id.
class Cdp {
public:
  Cdp(int out, int in) : out_(out), in_(in), reader_([this] { read_loop(); }) {}

  // The reader is joined before any member it touches goes away.
  ~Cdp() {
    stopping_ = true;
    reader_.join();
    ::close(out_);
    ::close(in_);
  }

  Cdp(const Cdp&) = delete;
  Cdp& operator=(const Cdp&) = delete;

  nlohmann::json call(const std::string& method,
                      nlohmann::json params = nlohmann::json::object(),
                      const std::string& session = "") {
    int id;
    {
      std::lock_guard<std::mutex> lock(m_);
      if (closed_) throw std::runtime_error("Chrome closed the DevTools pipe");
      id = ++next_id_;
    }
    nlohmann::json msg = {{"id", id}, {"method", method}, {"params", std::move(params)}};
    if (!session.empty()) msg["sessionId"] = session;
    write_all(msg.dump());

    std::unique_lock<std::mutex> lock(m_);
    if (!cv_.wait_for(lock, 30s, [&] { return replies_.count(id) > 0 || closed_; })) {
      throw std::runtime_error("Chrome did not answer " + method);
    }
    if (!replies_.count(id)) throw std::runtime_error("Chrome closed the DevTools pipe");
    auto reply = std::move(replies_[id]);
    replies_.erase(id);
    if (reply.contains("error")) {
      const auto& err = reply["error"];
      throw std::runtime_error(method + ": " + detail::str(err, "message"));
    }
    return reply.contains("result") ? reply["result"] : nlohmann::json::object();
  }

  // Runtime.evaluate in the Slack tab; nullopt while the page navigates.
  std::optional<nlohmann::json> eval(const std::string& session, const std::string& expr) {
    try {
      auto r = call("Runtime.evaluate", {{"expression", expr}, {"returnByValue", true}}, session);
      if (r.contains("exceptionDetails") || !r.contains("result") || !r["result"].is_object()) {
        return std::nullopt;
      }
      return r["result"].contains("value") ? r["result"]["value"] : nlohmann::json();
    } catch (const std::runtime_error&) {
      std::lock_guard<std::mutex> lock(m_);
      if (closed_) throw;
      return std::nullopt;
    }
  }

private:
  void write_all(std::string data) {
    data.push_back('\0');
    for (size_t off = 0; off < data.size();) {
      const ssize_t n = ::write(out_, data.data() + off, data.size() - off);
      if (n < 0) {
        if (errno == EINTR) continue;
        throw std::runtime_error("Chrome closed the DevTools pipe");
      }
      off += static_cast<size_t>(n);
    }
  }

  void read_loop() {
    std::string buf;
    char chunk[65536];
    while (!stopping_) {
      pollfd p{in_, POLLIN, 0};
      const int r = ::poll(&p, 1, 100);
      if (r < 0 && errno == EINTR) continue;
      if (r < 0) break;
      if (r == 0) continue;
      const ssize_t n = ::read(in_, chunk, sizeof chunk);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;  // Chrome exited
      buf.append(chunk, static_cast<size_t>(n));
      for (auto nul = buf.find('\0'); nul != std::string::npos; nul = buf.find('\0')) {
        auto j = nlohmann::json::parse(buf.begin(), buf.begin() + static_cast<long>(nul), nullptr, false);
        buf.erase(0, nul + 1);
        // Events carry no id; only replies to our calls are kept.
        if (!j.is_object() || !j.contains("id") || !j["id"].is_number_integer()) continue;
        const int id = j["id"].get<int>();
        std::lock_guard<std::mutex> lock(m_);
        replies_[id] = std::move(j);
        cv_.notify_all();
      }
    }
    std::lock_guard<std::mutex> lock(m_);
    closed_ = true;
    cv_.notify_all();
  }

  int out_;
  int in_;
  std::mutex m_;
  std::condition_variable cv_;
  std::map<int, nlohmann::json> replies_;
  int next_id_ = 0;
  bool closed_ = false;
  std::atomic<bool> stopping_{false};
  std::thread reader_;  // last: starts once everything above exists
};

nlohmann::json slack_cookies(Cdp& cdp) {
  const auto all = cdp.call("Storage.getCookies");
  nlohmann::json out = nlohmann::json::array();
  if (!all.contains("cookies") || !all["cookies"].is_array()) return out;
  for (const auto& c : all["cookies"]) {
    if (c.is_object() && is_slack_cookie_domain(detail::str(c, "domain"))) out.push_back(c);
  }
  return out;
}

std::vector<Team> read_teams(Cdp& cdp, const std::string& session) {
  auto v = cdp.eval(session, "localStorage.getItem('localConfig_v2')");
  if (!v || !v->is_string()) return {};
  return teams_from_local_config(v->get<std::string>());
}

// The page tabs: the app.slack.com one, and any page at all. The profile may
// restore other tabs, so Slack's is preferred.
struct Pages {
  std::string slack;
  std::string any;
};

Pages find_pages(Cdp& cdp) {
  const auto r = cdp.call("Target.getTargets");
  Pages out;
  if (!r.contains("targetInfos") || !r["targetInfos"].is_array()) return out;
  for (const auto& t : r["targetInfos"]) {
    if (!t.is_object() || detail::str(t, "type") != "page") continue;
    const std::string id = detail::str(t, "targetId");
    if (out.slack.empty() && detail::str(t, "url").rfind("https://app.slack.com", 0) == 0) out.slack = id;
    if (out.any.empty()) out.any = id;
  }
  return out;
}

bool target_alive(Cdp& cdp, const std::string& target) {
  const auto r = cdp.call("Target.getTargets");
  if (!r.contains("targetInfos") || !r["targetInfos"].is_array()) return false;
  for (const auto& t : r["targetInfos"]) {
    if (t.is_object() && detail::str(t, "targetId") == target) return true;
  }
  return false;
}

}  // namespace

std::filesystem::path profile_dir() {
  const auto dir = config_dir() / "chrome-profile";
  const auto marker = dir / kMarker;
  if (std::filesystem::exists(dir) && !std::filesystem::exists(marker) &&
      !std::filesystem::is_empty(dir)) {
    throw std::runtime_error(dir.string() + " exists but was not created by slkx; move it away first");
  }
  std::filesystem::create_directories(dir);
  ::chmod(dir.c_str(), S_IRWXU);
  if (!std::filesystem::exists(marker)) std::ofstream(marker) << "1\n";
  return dir;
}

ProfileLock::ProfileLock() {
  std::filesystem::create_directories(config_dir());
  const auto path = config_dir() / "chrome-profile.lock";
  fd_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, S_IRUSR | S_IWUSR);
  if (fd_ < 0) throw std::runtime_error("could not open " + path.string());
  // A renewal takes seconds; a minute means something is stuck.
  for (auto until = Clock::now() + 60s; ::flock(fd_, LOCK_EX | LOCK_NB) != 0;) {
    if (Clock::now() >= until) {
      ::close(fd_);
      throw std::runtime_error("another slkx has been using the Chrome profile for a minute");
    }
    std::this_thread::sleep_for(200ms);
  }
}

ProfileLock::~ProfileLock() {
  if (fd_ >= 0) ::close(fd_);  // closing releases the flock
}

Capture capture(const Options& opts, const std::atomic<bool>& stop) {
  const auto browser_path = find_browser();
  const auto dir = profile_dir();

  std::vector<std::string> argv = {
      browser_path.string(),
      "--remote-debugging-pipe",
      "--user-data-dir=" + dir.string(),
      "--no-first-run",
      "--no-default-browser-check",
      // Slack serves a degraded client to browsers that announce automation.
      "--disable-blink-features=AutomationControlled",
  };
  if (opts.headless) argv.push_back("--headless=new");
  if (!opts.user_agent.empty()) argv.push_back("--user-agent=" + opts.user_agent);
  argv.push_back(kStartUrl);

  IgnoreSigpipe no_sigpipe;
  int to_chrome = -1, from_chrome = -1;
  Browser chrome(argv, to_chrome, from_chrome);
  Cdp cdp(to_chrome, from_chrome);  // destroyed first: the reader stops before Chrome is reaped

  auto check_alive = [&] {
    if (stop) throw std::runtime_error("cancelled");
    if (!chrome.running()) {
      throw std::runtime_error(
          "Chrome exited early. If slkx's Chrome window is already open, close it and retry.");
    }
  };

  // Slack's tab may be listed a moment after a restored one: give it 2s
  // before settling for any page.
  std::string target;
  const auto started = Clock::now();
  for (auto until = started + 15s; target.empty() && Clock::now() < until;) {
    check_alive();
    const auto pages = find_pages(cdp);
    target = !pages.slack.empty() || Clock::now() - started < 2s ? pages.slack : pages.any;
    if (target.empty()) std::this_thread::sleep_for(100ms);
  }
  if (target.empty()) throw std::runtime_error("Chrome opened no page to read Slack from");
  const auto attached = cdp.call("Target.attachToTarget", {{"targetId", target}, {"flatten", true}});
  const std::string session = detail::str(attached, "sessionId");
  if (session.empty()) throw std::runtime_error("could not attach to the Slack tab");

  // Signed in once the web client has written a workspace token. SSO
  // redirects make some evaluations fail on the way; only a dead browser or a
  // closed tab ends the wait early.
  Capture out;
  const auto deadline = Clock::now() + std::chrono::seconds(opts.timeout_seconds);
  while (out.teams.empty() && Clock::now() < deadline) {
    check_alive();
    out.teams = read_teams(cdp, session);
    if (out.teams.empty()) {
      if (!target_alive(cdp, target)) throw std::runtime_error("the Slack tab was closed before sign-in finished");
      std::this_thread::sleep_for(500ms);
    }
  }
  if (out.teams.empty()) {
    throw std::runtime_error(opts.headless
                                 ? "slkx's Chrome profile is not signed in to Slack. Run: slkx auth login"
                                 : "timed out waiting for the Slack sign-in");
  }

  // Signing into several workspaces lands them one by one: wait until the
  // count holds still, at most 3s.
  for (int i = 0, same = 0; i < 6 && same < 2; ++i) {
    std::this_thread::sleep_for(500ms);
    auto again = read_teams(cdp, session);
    same = again.size() == out.teams.size() ? same + 1 : 0;
    if (again.size() >= out.teams.size()) out.teams = std::move(again);
  }

  // A renewal exists because `dbd` went stale. Chrome renews it as the client
  // loads, so wait up to 15s for that workspace's `dbd` to come back fresh
  // instead of reading whatever is in the store at this instant.
  out.cookies = slack_cookies(cdp);
  if (!opts.renew_origin.empty()) {
    auto ready = [&] {
      const double now = static_cast<double>(std::time(nullptr));
      return dbd_ready(pick_cookies(out.cookies, opts.renew_origin), opts.expect_dbd, now);
    };
    for (auto until = Clock::now() + 15s; !ready() && Clock::now() < until;) {
      check_alive();
      std::this_thread::sleep_for(500ms);
      out.cookies = slack_cookies(cdp);
    }
  }

  if (auto ua = cdp.eval(session, "navigator.userAgent"); ua && ua->is_string()) {
    // Headless Chrome names itself; the saved identity should be the real one.
    std::string agent = ua->get<std::string>();
    if (auto at = agent.find("HeadlessChrome/"); at != std::string::npos) agent.erase(at, 8);
    out.user_agent = safe_user_agent(agent);
  }

  // On the browser target, where it belongs. Chrome then exits on its own and
  // ~Browser waits for that instead of signalling (see Browser::stop).
  chrome.close_sent();
  try {
    cdp.call("Browser.close");
  } catch (const std::runtime_error&) {
    // The pipe can close before the reply arrives: Chrome is already exiting.
  }
  return out;
}

}  // namespace slk::chrome
