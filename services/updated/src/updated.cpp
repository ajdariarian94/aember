/**
 * @file updated.cpp
 * @author Arian Ajdari
 * @brief aember-updated (see updated.h).
 * @version 0.1
 * @date 2026-12-08
 *
 * @copyright Copyright (c) 2026, Aember, All rights reserved.
 */
#include <aember-libs/utils/ipc/channel.h>
#include <aember-libs/utils/ipc/control-socket.h>
#include <aember-libs/utils/logging/logging.h>
#include <aember-libs/utils/package/install.h>
#include <aember-services/updated/updated.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <system_error>
#include <tuple>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <unistd.h>

namespace aember::updated {

namespace pkg = aember::utils::package;
namespace slots = aember::utils::slots;
namespace ipc = aember::utils::ipc;

namespace {

aember::utils::logging::Logger& Log() {
  static aember::utils::logging::Logger log{"updated"};
  return log;
}

/// Typed reads of JSON from outside the process (files, the socket):
/// nlohmann's value() throws when the key holds another type.
std::string Text(const nlohmann::json& j, const char* key,
                 std::string_view fallback = {}) {
  if (!j.is_object()) return std::string{fallback};
  const auto it = j.find(key);
  return it != j.end() && it->is_string() ? it->get<std::string>()
                                          : std::string{fallback};
}

std::uint64_t Count(const nlohmann::json& j, const char* key) {
  if (!j.is_object()) return 0;
  const auto it = j.find(key);
  return it != j.end() && it->is_number_unsigned() ? it->get<std::uint64_t>()
                                                   : 0;
}

bool Flag(const nlohmann::json& j, const char* key) {
  if (!j.is_object()) return false;
  const auto it = j.find(key);
  return it != j.end() && it->is_boolean() && it->get<bool>();
}

nlohmann::json Error(std::string message) {
  return {{"ok", false}, {"error", std::move(message)}};
}

std::optional<nlohmann::json> ReadJson(const std::string& path) {
  std::ifstream in{path};
  if (!in) return std::nullopt;
  std::stringstream text;
  text << in.rdbuf();
  auto j = nlohmann::json::parse(text.str(), nullptr, false);
  if (j.is_discarded()) return std::nullopt;
  return j;
}

std::string Errno(const std::string& what) {
  return what + ": " + std::system_category().message(errno);
}

/// Where the image's two members go: manifest.json into memory (checked
/// before the first byte of the root file system), rootfs.img onto the
/// slot's partition.
class SlotSink final : public pkg::Sink {
 public:
  SlotSink(int fd, std::uint64_t capacity, const Release& running,
           std::atomic<std::uint64_t>& written,
           std::atomic<std::uint64_t>& total)
      : fd_(fd),
        capacity_(capacity),
        running_(running),
        written_(written),
        total_(total) {}

  std::expected<void, std::string> Begin(std::string_view name,
                                         std::uint64_t size) override {
    member_ = std::string{name};
    if (name == pkg::kRootfsFile) {
      if (!manifest_) return std::unexpected("no manifest before the image");
      if (size > capacity_) {
        return std::unexpected("the root file system (" + std::to_string(size) +
                               " bytes) doesn't fit the slot (" +
                               std::to_string(capacity_) + " bytes)");
      }
      total_ = size;
      offset_ = 0;
    }
    return {};
  }

  std::expected<void, std::string> Write(
      std::span<const std::uint8_t> data) override {
    if (member_ == pkg::kManifestFile) {
      manifest_text_.append(data.begin(), data.end());
      return {};
    }
    while (!data.empty()) {
      const auto n =
          ::pwrite(fd_, data.data(), data.size(), static_cast<off_t>(offset_));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return std::unexpected(Errno("writing the slot"));
      offset_ += static_cast<std::uint64_t>(n);
      data = data.subspan(static_cast<std::size_t>(n));
    }
    written_ = offset_;
    return {};
  }

  std::expected<void, std::string> End() override {
    if (member_ == pkg::kManifestFile) return ParseManifest();
    if (::fsync(fd_) != 0) return std::unexpected(Errno("syncing the slot"));
    return {};
  }

  [[nodiscard]] const std::string& Version() const { return version_; }

 private:
  std::expected<void, std::string> ParseManifest() {
    const auto j = nlohmann::json::parse(manifest_text_, nullptr, false);
    if (!j.is_object()) return std::unexpected("manifest.json isn't an object");
    const auto version = j.find("version");
    if (version == j.end() || !version->is_string() ||
        version->get<std::string>().empty()) {
      return std::unexpected("manifest.json has no version");
    }
    const auto arch = j.find("arch");
    if (arch == j.end() || !arch->is_string()) {
      return std::unexpected("manifest.json has no arch");
    }
    if (!running_.arch.empty() && arch->get<std::string>() != running_.arch) {
      return std::unexpected("the image is for " + arch->get<std::string>() +
                             ", this device is " + running_.arch);
    }
    version_ = version->get<std::string>();
    manifest_ = j;
    return {};
  }

  int fd_;
  std::uint64_t capacity_;
  const Release& running_;
  std::atomic<std::uint64_t>& written_;
  std::atomic<std::uint64_t>& total_;
  std::string member_;
  std::string manifest_text_;
  std::optional<nlohmann::json> manifest_;
  std::string version_;
  std::uint64_t offset_{0};
};

}  // namespace

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

std::expected<UpdateConfig, std::string> ParseUpdateConfig(
    const nlohmann::json& json) {
  if (!json.is_object()) return std::unexpected("update.json isn't an object");
  UpdateConfig c;
  const auto number = [&](const char* key,
                          int& out,
                          int lo,
                          int hi) -> std::expected<void, std::string> {
    const auto it = json.find(key);
    if (it == json.end()) return {};
    if (!it->is_number_integer() || it->get<long long>() < lo ||
        it->get<long long>() > hi) {
      return std::unexpected(std::string{key} + " must be " +
                             std::to_string(lo) + ".." + std::to_string(hi));
    }
    out = it->get<int>();
    return {};
  };
  const auto flag = [&](const char* key,
                        bool& out) -> std::expected<void, std::string> {
    const auto it = json.find(key);
    if (it == json.end()) return {};
    if (!it->is_boolean())
      return std::unexpected(std::string{key} + " is true or false");
    out = it->get<bool>();
    return {};
  };
  for (const auto& r :
       {number("max_tries", c.max_tries, 1, 100),
        number("commit_after_s", c.commit_after_s, 0, 86400),
        number("health_timeout_s", c.health_timeout_s, 1, 86400),
        flag("allow_unsigned", c.allow_unsigned),
        flag("require_containers", c.require_containers)}) {
    if (!r) return std::unexpected(r.error());
  }
  if (c.health_timeout_s <= c.commit_after_s) {
    return std::unexpected(
        "health_timeout_s must be longer than commit_after_s");
  }
  return c;
}

Release ReadRelease(const std::string& path) {
  Release r;
  if (const auto j = ReadJson(path); j && j->is_object()) {
    r.version = Text(*j, "version");
    r.arch = Text(*j, "arch");
  }
  return r;
}

bool Healthy(const nlohmann::json& status, bool require_containers) {
  if (!status.is_object()) return false;
  const auto services = status.find("services");
  if (services == status.end() || !services->is_array() || services->empty()) {
    return false;
  }
  return std::ranges::all_of(*services, [&](const nlohmann::json& s) {
    if (!s.is_object()) return false;
    if (Text(s, "type", "process") == "container" && !require_containers) {
      return true;
    }
    // Disabled: somebody stopped it on purpose, no fault of this system.
    const auto state = Text(s, "state");
    return state == "running" ||
           (state == "disabled" && Text(s, "type") == "container");
  });
}

// ---------------------------------------------------------------------------
// Updater
// ---------------------------------------------------------------------------

Updater::Updater(UpdatedOptions options, UpdateConfig config, Release release)
    : options_(std::move(options)),
      config_(config),
      release_(std::move(release)) {}

Updater::~Updater() {
  JoinInstall();
}

std::expected<slots::State, std::string> Updater::LoadState() {
  auto loaded = slots::Load(options_.state);
  if (!loaded) return std::unexpected(loaded.error());
  if (std::optional<slots::State>& state = *loaded; state) {
    return std::move(*state);
  }
  return std::unexpected("no A/B state (" + options_.state +
                         "): this system didn't boot from A/B slots");
}

nlohmann::json Updater::Status() {
  nlohmann::json out;
  {
    std::lock_guard lock{mutex_};
    if (auto state = LoadState(); state) {
      out = slots::ToJson(*state);
    } else {
      out["error"] = state.error();
    }
  }
  out["running"] = {{"version", release_.version}, {"arch", release_.arch}};
  std::lock_guard lock{install_mutex_};
  const auto result = install_result_;
  out["install"] = {
      {"state",
       installing_
           ? "running"
           : (result.empty() ? "idle" : (result == "ok" ? "done" : "failed"))},
      {"written", written_.load()},
      {"total", total_.load()},
  };
  if (!installing_ && !result.empty() && result != "ok") {
    out["install"]["error"] = result;
  }
  return out;
}

std::expected<void, std::string> Updater::Install(const std::string& path) {
  written_ = 0;
  total_ = 0;
  pkg::Policy policy;
  std::vector<std::string> key_errors;
  policy.keys = pkg::LoadKeys(options_.keys_dir, key_errors);
  for (const auto& e : key_errors) Log().warn("key: {}", e);
  policy.allow_unsigned = config_.allow_unsigned;

  const auto verified = pkg::Verify(path, policy, pkg::kSystem);
  if (!verified) return std::unexpected(verified.error());

  std::string target;
  {
    std::lock_guard lock{mutex_};
    auto state = LoadState();
    if (!state) return std::unexpected(state.error());
    auto begun = slots::BeginWrite(*state);
    if (!begun) return std::unexpected(begun.error());
    target = *begun;
    if (auto saved = slots::Save(options_.state, *state); !saved) {
      return std::unexpected(saved.error());
    }
  }
  const auto abort = [&](std::string why) -> std::expected<void, std::string> {
    std::lock_guard lock{mutex_};
    if (auto state = LoadState(); state) {
      slots::AbortWrite(*state, target);
      std::ignore = slots::Save(options_.state, *state);
    }
    return std::unexpected(std::move(why));
  };

  const auto device = options_.find_partition(slots::PartitionName(target));
  if (device.empty()) {
    return abort("no partition " + std::string{slots::PartitionName(target)});
  }
  Log().info("installing {} (signed by {}) into slot {} ({})",
             path,
             verified->signed_by.value_or("nobody"),
             target,
             device);
  const int fd = ::open(device.c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0) return abort(Errno(device));
  struct Close {
    int fd;
    ~Close() { ::close(fd); }
  } close_fd{fd};
  const auto end = ::lseek(fd, 0, SEEK_END);
  if (end < 0) return abort(Errno(device));

  SlotSink sink{
      fd, static_cast<std::uint64_t>(end), release_, written_, total_};
  if (auto ok = pkg::Unpack(path, verified->footer, sink, pkg::kSystem); !ok) {
    return abort(path + ": " + ok.error());
  }

  std::lock_guard lock{mutex_};
  auto state = LoadState();
  if (!state) return std::unexpected(state.error());
  slots::FinishWrite(*state, target, sink.Version(), config_.max_tries);
  if (auto saved = slots::Save(options_.state, *state); !saved) {
    return std::unexpected(saved.error());
  }
  Log().info("slot {} holds {} now; it boots next ({} tries)",
             target,
             sink.Version(),
             config_.max_tries);
  return {};
}

std::expected<void, std::string> Updater::StartInstall(
    const std::string& path) {
  std::lock_guard lock{install_mutex_};
  if (installing_) return std::unexpected("an install is running already");
  if (install_thread_.joinable()) install_thread_.join();
  installing_ = true;
  install_result_.clear();
  install_thread_ = std::jthread{[this, path] {
    const auto r = Install(path);
    if (!r) Log().error("install failed: {}", r.error());
    std::lock_guard l{install_mutex_};
    install_result_ = r ? "ok" : r.error();
    installing_ = false;
  }};
  return {};
}

void Updater::JoinInstall() {
  std::jthread t;
  {
    std::lock_guard lock{install_mutex_};
    t = std::move(install_thread_);
  }
  if (t.joinable()) t.join();
}

std::expected<void, std::string> Updater::Rollback() {
  std::lock_guard lock{mutex_};
  auto state = LoadState();
  if (!state) return std::unexpected(state.error());
  if (!slots::SwitchToPrevious(*state)) {
    return std::unexpected(
        "no previous system to go back to (the other slot isn't a committed "
        "one, or an update is pending)");
  }
  if (auto saved = slots::Save(options_.state, *state); !saved) {
    return std::unexpected(saved.error());
  }
  Log().info("{}; reboot to use it", state->last_event);
  return {};
}

void Updater::Reboot() {
  Log().info("rebooting");
  if (options_.reboot) {
    options_.reboot();
  } else {
    ::kill(1, SIGTERM);  // PID 1: SIGTERM = reboot
  }
}

bool Updater::OnTrial() {
  std::lock_guard lock{mutex_};
  const auto state = LoadState();
  if (!state) return false;
  const auto& trial = state->trial;
  return trial.has_value() && trial.value().slot == state->booted;
}

bool Updater::WatchTrial(std::chrono::steady_clock::time_point now) {
  if (!OnTrial()) return true;
  if (!watch_start_.has_value()) {
    watch_start_ = now;
    Log().info("this system is on trial: committing it after {} s healthy",
               config_.commit_after_s);
  }
  // Missing, or a read that overlapped PID 1's rewrite (not JSON): no
  // decision this tick, only the timeout counts.
  const auto status = ReadJson(options_.status_file);
  if (!status) {
  } else if (Healthy(*status, config_.require_containers)) {
    const auto since = healthy_since_.value_or(now);
    healthy_since_ = since;
    if (now - since >= std::chrono::seconds{config_.commit_after_s}) {
      std::lock_guard lock{mutex_};
      auto state = LoadState();
      if (state && slots::Commit(*state)) {
        if (auto saved = slots::Save(options_.state, *state); !saved) {
          Log().error("cannot save the commit: {}", saved.error());
          return false;  // try again next tick
        }
        Log().info("{}", state->last_event);
      }
      return true;
    }
  } else {
    healthy_since_.reset();
  }
  if (now - watch_start_.value_or(now) >=
      std::chrono::seconds{config_.health_timeout_s}) {
    Log().error("the trial system isn't healthy after {} s",
                config_.health_timeout_s);
    Reboot();
    return true;
  }
  return false;
}

nlohmann::json Updater::Handle(const nlohmann::json& request) {
  try {
    if (!request.is_object() || !request.contains("op") ||
        !request["op"].is_string()) {
      return Error("want {\"op\": ...}");
    }
    const auto op = request["op"].get<std::string>();
    if (op == "status") return {{"ok", true}, {"status", Status()}};
    if (op == "install") {
      const auto p = request.find("path");
      if (p == request.end() || !p->is_string() ||
          !p->get<std::string>().starts_with('/')) {
        return Error("install needs an absolute \"path\"");
      }
      if (auto ok = StartInstall(p->get<std::string>()); !ok) {
        return Error(ok.error());
      }
      return {{"ok", true}};
    }
    if (op == "rollback") {
      if (auto ok = Rollback(); !ok) return Error(ok.error());
      return {{"ok", true}};
    }
    if (op == "reboot") {
      if (installing_) return Error("an install is running");
      Reboot();
      return {{"ok", true}};
    }
    return Error("unknown op '" + op + "'");
  } catch (const std::exception& e) { return Error(e.what()); }
}

// ---------------------------------------------------------------------------
// The service
// ---------------------------------------------------------------------------

int RunUpdated(const UpdatedOptions& options) {
  auto& log = Log();
  ::prctl(PR_SET_NAME, "aember-updated");

  sigset_t signals;
  sigemptyset(&signals);
  for (const int s : {SIGTERM, SIGINT, SIGHUP}) sigaddset(&signals, s);
  pthread_sigmask(SIG_BLOCK, &signals, nullptr);  // before any thread
  const int sigfd = ::signalfd(-1, &signals, SFD_CLOEXEC | SFD_NONBLOCK);

  auto channel = ipc::Channel::Inherited();
  ipc::ReceiveControl(channel);
  aember::utils::logging::enable_file_logging(options.log_file);

  UpdateConfig config;
  if (const auto j = ReadJson(options.config)) {
    auto parsed = ParseUpdateConfig(*j);
    if (!parsed) {
      log.critical("{}: {}", options.config, parsed.error());
      return 1;
    }
    config = *parsed;
  } else {
    log.warn("{} missing or not JSON: defaults", options.config);
  }

  Updater updater{options, config, ReadRelease(options.release)};
  const int listen_fd = ipc::OpenControlSocket(options.socket);
  if (listen_fd < 0) {
    log.critical("control socket {}: {}",
                 options.socket,
                 std::system_category().message(-listen_fd));
    return 1;
  }
  channel.Send(ipc::Ready());
  log.info("updated ready (system {})", ReadRelease(options.release).version);

  bool watching = true;  // until the trial (if any) is decided
  while (true) {
    std::array<pollfd, 3> fds{
        {{sigfd, POLLIN, 0},
         {channel.Closed() ? -1 : channel.Fd(), POLLIN, 0},
         {listen_fd, POLLIN, 0}}};
    const int r = ::poll(fds.data(), fds.size(), watching ? 2000 : -1);
    if (r > 0) {
      if (fds[1].revents != 0) ipc::ReceiveControl(channel);
      if ((fds[2].revents & POLLIN) != 0) {
        ipc::ServeControlConnection(listen_fd, [&](std::string_view text) {
          const auto request = nlohmann::json::parse(text, nullptr, false);
          const auto answer = request.is_discarded()
                                  ? Error("request is not JSON")
                                  : updater.Handle(request);
          return answer.dump(
              -1, ' ', false, nlohmann::json::error_handler_t::replace);
        });
      }
      if ((fds[0].revents & POLLIN) != 0) {
        signalfd_siginfo si{};
        if (::read(sigfd, &si, sizeof(si)) == sizeof(si) &&
            si.ssi_signo != SIGHUP) {
          break;
        }
      }
    }
    if (watching)
      watching = !updater.WatchTrial(std::chrono::steady_clock::now());
  }
  log.info("updated stopping");
  updater.JoinInstall();
  ::close(listen_fd);
  return 0;
}

// ---------------------------------------------------------------------------
// The client
// ---------------------------------------------------------------------------

int RunClient(const UpdatedOptions& options, int argc, char** argv) {
  const std::string command = argv[1];
  const auto usage = [] {
    std::cerr << "usage: aember-updated [status | install FILE [--no-wait] "
                 "[--reboot] | reboot | rollback]\n"
                 "       aember-updated (no arguments: the service)\n";
    return 2;
  };
  const auto ask =
      [&](const nlohmann::json& request) -> std::optional<nlohmann::json> {
    const auto answer = ipc::ControlRequest(options.socket, request);
    if (!answer) {
      std::cerr << "aember-updated: " << answer.error() << "\n";
      return std::nullopt;
    }
    if (!Flag(*answer, "ok")) {
      std::cerr << "aember-updated: " << Text(*answer, "error", "failed")
                << "\n";
      return std::nullopt;
    }
    return *answer;
  };

  if (command == "status" && argc == 2) {
    const auto a = ask({{"op", "status"}});
    if (!a) return 1;
    std::cout << (*a)["status"].dump(2) << "\n";
    return 0;
  }
  if ((command == "reboot" || command == "rollback") && argc == 2) {
    return ask({{"op", command}}) ? 0 : 1;
  }
  if (command != "install" || argc < 3) return usage();

  bool wait = true;
  bool reboot = false;
  for (int i = 3; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--no-wait") {
      wait = false;
    } else if (arg == "--reboot") {
      reboot = true;
    } else {
      return usage();
    }
  }
  std::array<char, PATH_MAX> resolved{};
  if (::realpath(argv[2], resolved.data()) == nullptr) {
    std::perror(argv[2]);
    return 1;
  }
  if (!ask({{"op", "install"}, {"path", std::string{resolved.data()}}})) {
    return 1;
  }
  if (!wait) return 0;
  std::uint64_t last_percent = 101;
  while (true) {
    std::this_thread::sleep_for(std::chrono::seconds{1});
    const auto a = ask({{"op", "status"}});
    if (!a) return 1;
    const auto& install = (*a)["status"]["install"];
    const auto state = Text(install, "state");
    const auto total = Count(install, "total");
    if (total > 0) {
      const auto percent = Count(install, "written") * 100 / total;
      if (percent / 10 != last_percent / 10) {
        std::cout << "writing: " << percent << " %\n" << std::flush;
        last_percent = percent;
      }
    }
    if (state == "running") continue;
    if (state != "done") {
      std::cerr << "aember-updated: install failed: "
                << Text(install, "error", "?") << "\n";
      return 1;
    }
    std::cout << Text((*a)["status"], "last_event", "installed") << "\n";
    break;
  }
  if (reboot) return ask({{"op", "reboot"}}) ? 0 : 1;
  return 0;
}

}  // namespace aember::updated
