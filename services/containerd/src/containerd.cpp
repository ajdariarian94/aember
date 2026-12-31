/**
 * @file containerd.cpp
 * @author Arian Ajdari
 * @brief `aember containerd`: the containers, out of PID 1.
 * @version 0.1
 * @date 2026-11-17
 *
 * @copyright Copyright (c) 2025, Aember, All rights reserved.
 */

#include <aember-libs/child-supervisor/child-supervisor.h>
#include <aember-libs/mount-manager/mount-manager.h>
#include <aember-libs/utils/ipc/channel.h>
#include <aember-libs/utils/logging/logging.h>
#include <aember-libs/utils/netlink/netlink.h>
#include <aember-libs/utils/package/install.h>
#include <aember-services/containerd/added-containers.h>
#include <aember-services/containerd/container-manager.h>
#include <aember-services/containerd/container-parser.h>
#include <aember-services/containerd/container-state.h>
#include <aember-services/containerd/containerd.h>
#include <aember-services/containerd/control.h>
#include <aember-services/containerd/lxc-api.h>
#include <aember-services/containerd/start-graph.h>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace aember::containerd {

namespace {

/// containerd's poll timeout when nothing is due (doc/performance.md).
constexpr int kIdleTickMs = 10'000;
constexpr int kWatchRetryMs = 200;

using aember::containerd::ContainerState;
using aember::containerd::ContainerStateToString;
namespace ipc = aember::utils::ipc;

int PidfdOpen(pid_t pid) {
  return static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
}

}  // namespace

int EnsureBridges(const std::string& containers_json) {
  aember::utils::logging::Logger log{"containerd"};
  std::ifstream file{containers_json};
  const auto config = nlohmann::json::parse(file, nullptr, false);
  if (config.is_discarded() || !config.is_object()) return 0;  // reported later
  std::vector<std::string> errors;
  const auto bridges = ParseBridges(config, errors);
  for (const auto& error : errors) log.error("{}: {}", containers_json, error);
  int failed = static_cast<int>(errors.size());
  for (const auto& [name, address] : bridges) {
    if (const int rc = aember::utils::netlink::EnsureBridge(name, address);
        rc != 0) {
      log.error("bridge '{}' ({}): {}",
                name,
                address,
                std::system_category().message(-rc));
      ++failed;
      continue;
    }
    log.info(
        "bridge '{}' up ({})", name, address.empty() ? "no address" : address);
  }
  return failed;
}

utils::package::InstallOptions MakeInstallOptions(
    const ContainerdOptions& options, bool allow_unsigned) {
  namespace pkg = aember::utils::package;
  aember::utils::logging::Logger log{"containerd"};
  std::vector<std::string> errors;
  pkg::InstallOptions install{
      .root = options.packages_root,
      .policy = {.keys = pkg::LoadKeys(options.keys_dir, errors),
                 .allow_unsigned = allow_unsigned},
      .check_config = [root =
                           options.packages_root](const nlohmann::json& config)
          -> std::expected<void, std::string> {
        auto parsed = ParseContainerConfig(config, root);
        if (!parsed) return std::unexpected(parsed.error());
        return {};
      },
      // Keys that reach the host (hooks run as root there, includes read
      // host files) only from a signed package, which is trusted by its
      // signature; the image's own containers come with the (signed) OS.
      .check_lxc = [](std::string_view lxc_conf,
                      bool is_signed) -> std::expected<void, std::string> {
        const auto keys = HostReachingKeys(lxc_conf);
        if (keys.empty()) return {};
        if (!is_signed) {
          return std::unexpected(fmt::format(
              "{} would run on the host; unsigned packages may not use it "
              "(use \"host_dirs\" in config.json)",
              fmt::join(keys, ", ")));
        }
        aember::utils::logging::Logger{"containerd"}.warn(
            "package uses {} (signed); deprecated: use \"host_dirs\"",
            fmt::join(keys, ", "));
        return {};
      }};
  for (const auto& error : errors) log.error("key {}", error);
  return install;
}

int InstallPackages(const ContainerdOptions& options, bool allow_unsigned) {
  namespace pkg = aember::utils::package;
  aember::utils::logging::Logger log{"containerd"};

  std::vector<std::string> notes;
  pkg::Recover(options.packages_root, notes);
  for (const auto& note : notes) log.warn("recovered an install: {}", note);

  std::error_code ec;
  if (!std::filesystem::is_directory(options.inbox, ec)) return 0;
  std::vector<std::string> packages;
  for (const auto& entry :
       std::filesystem::directory_iterator{options.inbox, ec}) {
    if (entry.path().extension() == pkg::kExtension) {
      packages.push_back(entry.path().string());
    }
  }
  if (packages.empty()) return 0;
  std::ranges::sort(packages);

  const auto install = MakeInstallOptions(options, allow_unsigned);

  int failed = 0;
  for (const auto& package : packages) {
    const auto result = pkg::Install(package, install);
    if (!result) {
      log.error("not installed: {}", result.error());
      std::filesystem::rename(package, package + ".rejected", ec);
      ++failed;
      continue;
    }
    log.info("{} {} ({}, {})",
             result->changed ? "installed" : "already installed",
             result->name,
             result->signed_by ? "signed by " + *result->signed_by
                               : std::string{"unsigned"},
             result->digest.substr(0, 16));
  }
  return failed;
}

int RunContainerd(const ContainerdOptions& options) {
  aember::utils::logging::Logger log{"containerd"};
  ::prctl(PR_SET_NAME, "aember-ctrd");
  // No PR_SET_CHILD_SUBREAPER: the LXC monitors have a parent-death signal,
  // which also fires when a subreaper they were reparented to dies, so a
  // crashed containerd would take every container down. They stay PID 1's
  // orphans (PID 1 never dies); we follow the containers through pidfds,
  // which don't need us to be the parent.

  // Signals through a signalfd; blocked before anything could start a
  // thread.
  sigset_t signals;
  sigemptyset(&signals);
  for (const int s : {SIGTERM, SIGINT, SIGHUP, SIGCHLD}) sigaddset(&signals, s);
  pthread_sigmask(SIG_BLOCK, &signals, nullptr);
  // liblxc forks its monitor from us without exec and gives the container
  // init the caller's signal mask: with ours (TERM/INT/HUP/CHLD blocked)
  // nothing in a container could be stopped gracefully, and a shell there
  // never saw its children exit. Children start with nothing blocked.
  pthread_atfork(nullptr, nullptr, [] {
    sigset_t none;
    sigemptyset(&none);
    // NOLINTNEXTLINE(concurrency-mt-unsafe): atfork child handler: one thread
    sigprocmask(SIG_SETMASK, &none, nullptr);  // async-signal-safe
  });
  const int sigfd = ::signalfd(-1, &signals, SFD_CLOEXEC | SFD_NONBLOCK);

  auto channel = ipc::Channel::Inherited();
  if (!channel.Valid()) {
    log.warn("no channel to PID 1 on fd 3; running standalone");
  }
  // PID 1's service states (containers.json "services"): the latest copy.
  std::map<std::string, std::string> service_states;
  bool have_service_states = false;
  std::mutex states_mutex;  // the startup listener writes them too
  const auto on_message = [&](const nlohmann::json& message) {
    if (auto states = ipc::ServiceStatesOf(message)) {
      std::lock_guard lock{states_mutex};
      service_states = std::move(*states);
      have_service_states = true;
    }
  };
  // Muted if a debug shell is open; PID 1 queued the service states too.
  ipc::ReceiveControl(channel, on_message);
  // Until the loop below reads the channel, a thread does: containerd
  // starts next to the other services, so a debug shell may open while it
  // still sets up (bridges, package installs, configs), and its log must
  // go quiet then like the rest. It is joined right before the loop.
  std::jthread startup_listener;
  if (channel.Valid()) {
    startup_listener = std::jthread{[&](std::stop_token st) {
      while (!st.stop_requested()) {
        pollfd pfd{channel.Fd(), POLLIN, 0};
        if (::poll(&pfd, 1, 50) > 0) ipc::ReceiveControl(channel, on_message);
        if (channel.Closed()) return;
      }
    }};
  }
  // Keeps what the console doesn't show while a debug shell is open.
  aember::utils::logging::enable_file_logging(options.log_file);

  if (Lxc() == nullptr) {
    log.critical("cannot load liblxc: {}", LxcLoadError());
    return 1;
  }

  // The state events come from the threads that start containers too: one
  // datagram each, sent whole.
  std::mutex send_mutex;
  const auto report = [&](const std::string& name, std::string_view state) {
    std::lock_guard lock{send_mutex};
    channel.Send(ipc::Event("container",
                            {{"name", name}, {"state", std::string{state}}}));
  };
  ContainerManager containers{
      std::make_shared<aember::mount_manager::MountManager>(),
      [&](const std::string& name, ContainerState, ContainerState state) {
        report(name, ContainerStateToString(state));
      }};

  // Container networking is ours, so it works with any network service
  // (or none). A failed bridge only affects the containers that use it.
  std::ignore = EnsureBridges(options.containers_json);

  // The board's list; a broken one starts nothing (logged).
  BoardContainers board;
  std::error_code ec;
  if (std::filesystem::exists(options.containers_json, ec)) {
    auto loaded = LoadBoardContainers(options.containers_json);
    if (loaded) {
      board = std::move(*loaded);
    } else {
      log.error("{}", loaded.error());
    }
  }
  // And the ones added to this device since. The board's entry wins: a
  // system update may bring a container that was added before.
  std::vector<std::string> added;
  if (auto loaded = LoadAddedContainers(options.added_json)) {
    added = std::move(*loaded);
  } else {
    log.error("{}; kept as {}.broken", loaded.error(), options.added_json);
    std::filesystem::rename(
        options.added_json, options.added_json + ".broken", ec);
  }
  std::set<std::string> of_board;
  for (const auto& node : board.containers) of_board.insert(node.name);
  for (const auto& name : added) {
    if (!of_board.contains(name))
      board.containers.push_back({.name = name, .dependencies = {}});
  }
  // The ones somebody stopped for good (control.h "disable").
  std::vector<std::string> disabled;
  if (auto loaded = LoadAddedContainers(options.disabled_json)) {
    disabled = std::move(*loaded);
  } else {
    log.error("{}; kept as {}.broken", loaded.error(), options.disabled_json);
    std::filesystem::rename(
        options.disabled_json, options.disabled_json + ".broken", ec);
  }
  const auto is_disabled = [&](std::string_view name) {
    return std::ranges::contains(disabled, name);
  };
  const auto save_disabled =
      [&](const std::string& name,
          bool disable) -> std::expected<void, std::string> {
    if (is_disabled(name) == disable) return {};
    auto list = disabled;
    if (disable) {
      list.push_back(name);
    } else {
      std::erase(list, name);
    }
    auto ok = SaveAddedContainers(options.disabled_json, list);
    if (ok) disabled = std::move(list);
    return ok;
  };
  const auto is_added = [&](const std::string& name) {
    return !of_board.contains(name) && std::ranges::contains(added, name);
  };
  // New packages (the image's first boot, an update) before anything runs.
  std::ignore = InstallPackages(options, board.allow_unsigned);

  StartGraph graph{board.containers};
  for (const auto& [name, why] : graph.Skipped()) {
    log.error("container '{}' not started: {}", name, why);
  }
  const auto apply_service_states = [&] {
    std::lock_guard lock{states_mutex};
    for (const auto& [service, state] : service_states) {
      graph.SetServiceRunning(service, state == "running");
    }
  };
  apply_service_states();
  for (const auto& service : graph.NeededServices()) {
    if (!channel.Valid()) {
      // Standalone (no PID 1): nobody reports services; don't wait.
      log.warn("no PID 1 to report '{}': not waiting for it", service);
      graph.SetServiceRunning(service, true);
    } else if (std::lock_guard lock{states_mutex};
               have_service_states && !service_states.contains(service)) {
      log.warn(
          "a container needs service '{}', which isn't in services.json: it "
          "waits until PID 1 runs it",
          service);
    }
  }
  std::vector<std::string> names;  // registered, in file order
  for (const auto& name : graph.Names()) {
    auto cfg = LoadContainerConfig(name, options.packages_root);
    if (!cfg) {
      log.error("container '{}': {}", name, cfg.error());
      report(name, "failed");
      continue;
    }
    containers.AddContainer(*cfg);
    names.push_back(name);
    const bool adopted = containers.Adopt(name);
    if (is_disabled(name)) {
      if (adopted) containers.StopContainer(name);  // cut off before the stop
      log.info("container '{}' is disabled: not started", name);
      report(name, "disabled");
    } else if (adopted) {
      graph.SetRunning(name, true);
    } else {
      graph.Want(name);
    }
  }
  log.info("{} container(s), {} start wave(s)", names.size(), graph.Depth());

  // Starts run in threads (independent containers start together); a
  // finished one is reported through `done` and the eventfd.
  const int wake = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  std::mutex done_mutex;
  std::vector<std::pair<std::string, bool>> done;
  std::map<std::string, std::jthread> jobs;
  bool stop = false;
  const auto launch_ready = [&] {
    if (stop) return;
    for (const auto& name : graph.TakeReady()) {
      jobs[name] = std::jthread{[&, name] {
        const bool ok = containers.StartContainer(name);
        {
          std::lock_guard lock{done_mutex};
          done.emplace_back(name, ok);
        }
        const std::uint64_t one = 1;
        std::ignore = ::write(wake, &one, sizeof(one));
      }};
    }
  };

  // Restarts (restart_policy): name -> when to want it again.
  using Clock = std::chrono::steady_clock;
  std::map<std::string, Clock::time_point> restart_at;
  const auto schedule_restart = [&](const std::string& name) {
    if (const auto delay = containers.NextRestart(name)) {
      restart_at[name] = Clock::now() + *delay;
    }
  };
  const auto finish_jobs = [&] {
    std::vector<std::pair<std::string, bool>> finished;
    {
      std::lock_guard lock{done_mutex};
      finished.swap(done);
    }
    for (const auto& [name, ok] : finished) {
      jobs.erase(name);  // joins (the thread has ended or is ending)
      graph.SetRunning(name, ok);
      if (!ok && !stop) schedule_restart(name);
    }
  };

  // The control socket (the aember-fleet agent): requests act like the
  // restart logic does, a requested stop clears a pending restart.
  struct Control final : ControlTarget {
    std::function<std::vector<Entry>()> list;
    std::function<bool(std::string_view)> has, stop, start;
    std::function<std::expected<void, std::string>(std::string_view, bool)>
        replace;
    std::function<std::expected<void, std::string>(std::string_view)> add,
        remove;
    std::function<bool(std::string_view)> disabled;
    std::function<std::expected<void, std::string>(std::string_view, bool)>
        set_disabled;
    std::function<std::expected<void, std::string>(bool)> shutdown;
    [[nodiscard]] std::vector<Entry> List() const override { return list(); }
    [[nodiscard]] bool Has(std::string_view n) const override { return has(n); }
    bool Stop(std::string_view n) override { return stop(n); }
    bool Start(std::string_view n) override { return start(n); }
    std::expected<void, std::string> Install(std::string_view n) override {
      return replace(n, true);
    }
    std::expected<void, std::string> Rollback(std::string_view n) override {
      return replace(n, false);
    }
    std::expected<void, std::string> Add(std::string_view n) override {
      return add(n);
    }
    std::expected<void, std::string> Remove(std::string_view n) override {
      return remove(n);
    }
    [[nodiscard]] bool Disabled(std::string_view n) const override {
      return disabled(n);
    }
    std::expected<void, std::string> SetDisabled(std::string_view n,
                                                 bool disable) override {
      return set_disabled(n, disable);
    }
    std::expected<void, std::string> Shutdown(bool power_off) override {
      return shutdown(power_off);
    }
  } control;
  control.list = [&] {
    std::vector<ControlTarget::Entry> list(names.size());
    std::ranges::transform(names, list.begin(), [&](const std::string& name) {
      return ControlTarget::Entry{
          name,
          is_disabled(name)
              ? "disabled"
              : ContainerStateToString(containers.GetContainerState(name)),
          is_added(name)};
    });
    return list;
  };
  control.has = [&](std::string_view n) { return containers.HasContainer(n); };
  control.stop = [&](std::string_view n) {
    const std::string name{n};
    if (graph.IsStarting(name)) return false;  // busy: ask again
    restart_at.erase(name);
    graph.Unwant(name);
    const bool ok = containers.StopContainer(name);
    graph.SetRunning(name, false);
    return ok;
  };
  control.disabled = is_disabled;
  control.start = [&](std::string_view n) {
    const std::string name{n};
    restart_at.erase(name);
    if (graph.IsStarting(name) || graph.IsRunning(name)) return true;
    if (!graph.DependenciesRun(name)) {
      graph.Want(name);  // starts as soon as they do
      return true;
    }
    const bool ok = containers.StartContainer(name);
    graph.SetRunning(name, ok);
    if (!ok) schedule_restart(name);
    return ok;
  };
  control.set_disabled = [&](std::string_view n,
                             bool disable) -> std::expected<void, std::string> {
    const std::string name{n};
    if (graph.IsStarting(name)) return std::unexpected("it is starting");
    // Remembered first: cut off here, the next start stops it.
    if (auto ok = save_disabled(name, disable); !ok) return ok;
    if (disable) {
      if (!control.stop(name)) {
        return std::unexpected("it could not be stopped");
      }
      report(name, "disabled");
    } else if (!control.start(name)) {
      return std::unexpected("it doesn't start; trying again");
    }
    return {};
  };
  control.shutdown = [&](bool power_off) -> std::expected<void, std::string> {
    // Only aember's PID 1 (it gave us the channel) knows these signals.
    if (!channel.Valid() || channel.Closed() || ::getppid() != 1) {
      return std::unexpected("not started by aember's PID 1");
    }
    log.info("{} requested", power_off ? "poweroff" : "reboot");
    if (::kill(1, power_off ? SIGUSR2 : SIGTERM) != 0) {
      return std::unexpected(std::system_category().message(errno));
    }
    return {};
  };
  // An update (install) or a rollback: the container stops, its directory
  // changes, it starts again with the config that is there now.
  control.replace = [&](std::string_view n,
                        bool install) -> std::expected<void, std::string> {
    namespace pkg = aember::utils::package;
    const std::string name{n};
    if (graph.IsStarting(name)) return std::unexpected("it is starting");
    restart_at.erase(name);
    graph.Unwant(name);
    containers.StopContainer(name);
    graph.SetRunning(name, false);
    std::expected<void, std::string> result;
    if (install) {
      const auto opts = MakeInstallOptions(options, board.allow_unsigned);
      const auto r = pkg::Install(
          options.inbox + "/" + name + std::string{pkg::kExtension}, opts);
      if (r) {
        log.info("installed {} ({}, {})",
                 name,
                 r->signed_by ? "signed by " + *r->signed_by
                              : std::string{"unsigned"},
                 r->digest.substr(0, 16));
      } else {
        result = std::unexpected(r.error());
      }
    } else {
      result = pkg::Rollback(options.packages_root, name);
      if (result) log.info("rolled {} back", name);
    }
    // What is in place now (the new version, or the old one if the install
    // failed), started again either way.
    if (auto cfg = LoadContainerConfig(name, options.packages_root); cfg) {
      containers.UpdateConfig(*cfg);
    } else if (result) {
      result = std::unexpected(cfg.error());
    }
    if (is_disabled(name)) {
      report(name, "disabled");
    } else {
      control.start(name);
    }
    return result;
  };
  // The order of the steps: spec/tla/AddedContainers.tla. Listed only once
  // it is installed; gone from the list before its files go.
  control.add = [&](std::string_view n) -> std::expected<void, std::string> {
    namespace pkg = aember::utils::package;
    const std::string name{n};
    if (of_board.contains(name)) {
      return std::unexpected("it is part of the system image");
    }
    const auto package =
        options.inbox + "/" + name + std::string{pkg::kExtension};
    const auto undo =
        [&](const std::string& why) -> std::expected<void, std::string> {
      ::unlink(package.c_str());  // or the next boot would install it
      if (auto ok = pkg::Remove(options.packages_root, name); !ok) {
        log.warn("{}", ok.error());
      }
      return std::unexpected(why);
    };
    // Listed but not registered: its files were unusable. Start afresh.
    const auto r = pkg::Install(
        package, MakeInstallOptions(options, board.allow_unsigned));
    if (!r) return undo(r.error());
    const auto cfg = LoadContainerConfig(name, options.packages_root);
    if (!cfg) return undo(cfg.error());
    if (!std::ranges::contains(added, name)) {
      auto list = added;
      list.push_back(name);
      if (auto ok = SaveAddedContainers(options.added_json, list); !ok) {
        return undo(ok.error());
      }
      added = std::move(list);
    }
    graph.Add(name);
    containers.AddContainer(*cfg);
    names.push_back(name);
    log.info(
        "added {} ({}, {})",
        name,
        r->signed_by ? "signed by " + *r->signed_by : std::string{"unsigned"},
        r->digest.substr(0, 16));
    control.start(name);
    return {};
  };
  control.remove = [&](std::string_view n) -> std::expected<void, std::string> {
    const std::string name{n};
    if (of_board.contains(name)) {
      return std::unexpected("it is part of the system image");
    }
    if (graph.IsStarting(name)) return std::unexpected("it is starting");
    if (containers.HasContainer(name)) {
      restart_at.erase(name);
      graph.Unwant(name);
      if (!containers.StopContainer(name)) {
        return std::unexpected("it could not be stopped");
      }
      graph.SetRunning(name, false);
    }
    if (std::ranges::contains(added, name)) {
      auto list = added;
      std::erase(list, name);
      if (auto ok = SaveAddedContainers(options.added_json, list); !ok) {
        control.start(name);  // still listed: as it was
        return ok;
      }
      added = std::move(list);
    }
    // Added again later, it starts.
    if (auto ok = save_disabled(name, false); !ok) log.warn("{}", ok.error());
    if (containers.HasContainer(name)) containers.RemoveContainer(name);
    graph.Remove(name);
    std::erase(names, name);
    report(name, "removed");
    if (auto ok = aember::utils::package::Remove(options.packages_root, name);
        !ok) {
      return ok;
    }
    log.info("removed {}", name);
    return {};
  };
  int control_fd = -1;
  if (!options.control_socket.empty()) {
    control_fd = OpenControlSocket(options.control_socket);
    if (control_fd < 0) {
      log.warn("control socket {}: {}",
               options.control_socket,
               std::system_category().message(-control_fd));
    } else {
      log.info("control socket {}", options.control_socket);
    }
  }

  // Watch each running container's init: a pidfd works for processes that
  // aren't our children (the init is the LXC monitor's child).
  std::map<std::string, std::pair<pid_t, int>> watched;  // name -> pid, fd
  // Returns false when one couldn't be watched yet: look again soon.
  const auto watch_running = [&] {
    bool all = true;
    for (const auto& name : names) {
      if (watched.contains(name) || !containers.IsRunning(name)) continue;
      const auto pid = containers.GetInitPid(name);
      const int fd = pid ? PidfdOpen(*pid) : -1;
      if (fd >= 0) {
        watched[name] = {*pid, fd};
      } else if (containers.HandleGone(name)) {
        // It exited before we could watch it. Without this it would count as
        // running forever: never restarted, a broken update never undone.
        log.info("container '{}' exited right after its start", name);
        graph.SetRunning(name, false);
        schedule_restart(name);
      } else {
        all = false;
      }
    }
    return all;
  };

  // The loop reads PID 1's channel from here on.
  if (startup_listener.joinable()) {
    startup_listener.request_stop();
    startup_listener.join();
  }
  ipc::ReceiveControl(channel, on_message);  // what came meanwhile
  apply_service_states();
  launch_ready();
  bool ready_sent = false;
  aember::child_supervisor::ChildSupervisor reaper;
  while (!stop) {
    finish_jobs();
    launch_ready();
    const bool all_watched = watch_running();
    // Ready once the first wave is through: nothing starting, nothing more
    // that can start now (an entry waiting for a failed one keeps waiting).
    if (!ready_sent && !graph.Busy()) {
      channel.Send(ipc::Ready());
      ready_sent = true;
      log.info("containerd ready ({} container(s))", names.size());
    }

    // Everything that changes state wakes poll (signals, PID 1's channel,
    // the control socket, a finished start, a container init's pidfd); the
    // timeout is only the next due restart, or a safety tick.
    int timeout_ms = reaper.HasUntrackedZombies() ? 1000 : kIdleTickMs;
    if (!all_watched) timeout_ms = kWatchRetryMs;
    for (const auto& [name, at] : restart_at) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                            at - Clock::now())
                            .count();
      timeout_ms = std::clamp(static_cast<int>(left), 0, timeout_ms);
    }
    // fds[1]: PID 1's channel (console mute, service states), fds[2]: the
    // control socket,
    // fds[3]: a start finished; negative = ignored by poll.
    std::vector<pollfd> fds{{sigfd, POLLIN, 0},
                            {channel.Closed() ? -1 : channel.Fd(), POLLIN, 0},
                            {control_fd, POLLIN, 0},
                            {wake, POLLIN, 0}};
    std::vector<std::string> watched_names;
    for (const auto& [name, w] : watched) {
      fds.push_back({w.second, POLLIN, 0});
      watched_names.push_back(name);
    }
    if (::poll(fds.data(), fds.size(), timeout_ms) < 0 && errno != EINTR) {
      break;
    }

    bool sigchld = false;
    if ((fds[0].revents & POLLIN) != 0) {
      signalfd_siginfo si{};
      while (::read(sigfd, &si, sizeof(si)) == sizeof(si)) {
        if (si.ssi_signo == SIGCHLD) sigchld = true;
        if (si.ssi_signo != SIGCHLD && si.ssi_signo != SIGHUP) stop = true;
      }
    }
    if (fds[1].revents != 0) {
      ipc::ReceiveControl(channel, on_message);
      apply_service_states();
    }
    if ((fds[3].revents & POLLIN) != 0) {
      std::uint64_t count = 0;
      std::ignore = ::read(wake, &count, sizeof(count));
    }
    finish_jobs();
    if ((fds[2].revents & POLLIN) != 0 && !stop) {
      ServeControlConnection(control_fd, control);
    }

    for (std::size_t i = 4; i < fds.size(); ++i) {
      if (fds[i].revents == 0) continue;
      const auto it = watched.find(watched_names[i - 4]);
      log.info(
          "container '{}' init (pid {}) exited", it->first, it->second.first);
      const std::string name = it->first;
      containers.HandleExit(it->second.first, 1);
      ::close(it->second.second);
      watched.erase(it);
      graph.SetRunning(name, false);
      if (!stop) schedule_restart(name);
    }

    // Due restarts: wanted again, they start once their dependencies run.
    for (auto it = restart_at.begin(); !stop && it != restart_at.end();) {
      if (it->second > Clock::now()) {
        ++it;
        continue;
      }
      graph.Want(it->first);
      it = restart_at.erase(it);
    }

    // Our own children (helpers liblxc waits for itself are left to it).
    // The scan reads every process's /proc stat: only after a SIGCHLD or
    // while an untracked zombie waits out its grace period.
    if (sigchld || reaper.HasUntrackedZombies()) {
      std::ignore = reaper.ReapZombies();
    }
  }

  // No new starts (spec/tla/StartGraph.tla, NoStartAfterShutdown); the ones
  // in progress finish first, then everything stops, dependents first.
  restart_at.clear();
  jobs.clear();  // joins
  finish_jobs();
  if (control_fd >= 0) {
    ::close(control_fd);
    ::unlink(options.control_socket.c_str());
  }
  log.info("stopping all containers");
  for (const auto& [name, w] : watched) ::close(w.second);
  for (const auto& name : graph.StopOrder()) {
    if (containers.HasContainer(name)) containers.StopContainer(name);
  }
  containers.StopAll();  // anything left (adopted, not in the graph)
  if (wake >= 0) ::close(wake);
  log.info("containerd stopped");
  return 0;
}

}  // namespace aember::containerd
