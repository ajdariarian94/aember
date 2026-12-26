/**
 * @file process-manager.cpp
 * @author Arian Ajdari
 * @brief ProcessManager implementation — native processes only.
 * @version 0.3
 * @date 2026-06-12
 *
 * @copyright Copyright (c) 2025, Aember, All rights reserved.
 */

#include <aember-libs/process-manager/process-manager.h>
#include <aember-libs/utils/logging/logging.h>

#include <condition_variable>
#include <map>
#include <mutex>
#include <ranges>
#include <system_error>
#include <thread>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

/// Services' stdout/stderr: one pipe each into this process. Lines go to
/// our stderr (the console) while console logging is on; while it is off
/// (a debug shell owns the console) to the log, i.e. the file only. So raw
/// output (liblxc's stderr, printf) no longer writes over the shell.
/// Process-wide and never destroyed: a service outliving the manager must
/// not get SIGPIPE.
class OutputRelay {
 public:
  static OutputRelay& Get() {
    static auto* relay = new OutputRelay;  // NOLINT: never destroyed
    return *relay;
  }

  /// A pipe for a child: returns {read end (ours), write end (theirs)},
  /// both close-on-exec, or {-1,-1}.
  static std::pair<int, int> Pipe() {
    int fds[2] = {-1, -1};
    if (::pipe2(fds, O_CLOEXEC) != 0) return {-1, -1};
    return {fds[0], fds[1]};
  }

  void Add(int fd, std::string name) {
    {
      std::lock_guard lock{mutex_};
      pending_.emplace_back(fd, std::move(name));
    }
    const char c = 0;
    std::ignore = ::write(wake_[1], &c, 1);
  }

 private:
  OutputRelay() {
    if (::pipe2(wake_, O_CLOEXEC | O_NONBLOCK) != 0) return;
    std::thread{[this] { Run(); }}.detach();
  }

  struct Stream {
    std::string name;
    std::string partial;
  };

  void Run() {
    std::map<int, Stream> streams;
    std::vector<pollfd> fds;
    for (;;) {
      fds.clear();
      fds.push_back({wake_[0], POLLIN, 0});
      for (const auto& [fd, _] : streams) fds.push_back({fd, POLLIN, 0});
      if (::poll(fds.data(), fds.size(), -1) < 0) {
        if (errno == EINTR) continue;
        return;
      }
      if (fds[0].revents != 0) {
        char drain[64];
        while (::read(wake_[0], drain, sizeof drain) > 0) {}
        std::lock_guard lock{mutex_};
        for (auto& [fd, name] : pending_) streams[fd].name = std::move(name);
        pending_.clear();
      }
      for (std::size_t i = 1; i < fds.size(); ++i) {
        if (fds[i].revents == 0) continue;
        auto it = streams.find(fds[i].fd);
        if (it == streams.end()) continue;
        char buf[4096];
        const ssize_t n = ::read(fds[i].fd, buf, sizeof buf);
        if (n > 0) {
          Forward(it->second, std::string_view{buf, std::size_t(n)});
        } else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
          if (!it->second.partial.empty()) Emit(it->second, "\n");
          ::close(fds[i].fd);
          streams.erase(it);
        }
      }
    }
  }

  static void Forward(Stream& s, std::string_view data) {
    while (!data.empty()) {
      const auto nl = data.find('\n');
      if (nl == std::string_view::npos) {
        s.partial.append(data);
        if (s.partial.size() > 4096) Emit(s, "\n");
        return;
      }
      s.partial.append(data.substr(0, nl));
      Emit(s, "\n");
      data.remove_prefix(nl + 1);
    }
  }

  static void Emit(Stream& s, std::string_view eol) {
    if (aember::utils::logging::console_logging_enabled()) {
      s.partial.append(eol);
      std::ignore = ::write(STDERR_FILENO, s.partial.data(), s.partial.size());
    } else {
      aember::utils::logging::global_logger().info(
          "[{}] {}", s.name, s.partial);
    }
    s.partial.clear();
  }

  int wake_[2] = {-1, -1};
  std::mutex mutex_;
  std::vector<std::pair<int, std::string>> pending_;
};

}  // namespace

namespace aember::process_manager {

// ---------------------------------------------------------------------------
// Ctor / Dtor
// ---------------------------------------------------------------------------

ProcessManager::ProcessManager(ExitCallback on_exit)
    : on_exit_(std::move(on_exit)) {
  log_.info("ProcessManager initialized");
}

ProcessManager::~ProcessManager() {
  // Pending restarts first (outside mutex_: they may be inside Start()).
  {
    std::list<PendingRestart> pending;
    {
      std::lock_guard lock{restarts_mutex_};
      pending.swap(restarts_);
    }
    pending.clear();  // request_stop + join each
  }
  std::lock_guard lock{mutex_};
  for (const auto& [name, pid] : name_to_pid_) {
    log_.info("Killing '{}' (pid {})", name, pid);
    kill(pid, SIGKILL);
  }
}

// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------

bool ProcessManager::AddProcess(const ProcessConfig& config) {
  std::lock_guard lock{mutex_};

  if (config.name.empty()) {
    log_.error("Cannot add process with empty name");
    return false;
  }

  if (config.executable.empty()) {
    log_.error("Cannot add process '{}' with empty executable", config.name);
    return false;
  }

  if (configs_.contains(config.name)) {
    log_.warn("Process '{}' already registered", config.name);
    return false;
  }

  configs_[config.name] = config;
  states_[config.name] = ProcessState::Stopped;
  restart_counts_[config.name] = 0;

  log_.info("Registered process '{}' ({})", config.name, config.executable);
  return true;
}

bool ProcessManager::RemoveProcess(std::string_view name) {
  Stop(name);  // acquires its own lock

  std::lock_guard lock{mutex_};
  const std::string key{name};

  if (!configs_.contains(key)) {
    log_.warn("RemoveProcess: '{}' not found", name);
    return false;
  }

  configs_.erase(key);
  states_.erase(key);
  restart_counts_.erase(key);
  started_at_.erase(key);

  log_.info("Removed process '{}'", name);
  return true;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

std::optional<pid_t> ProcessManager::Start(std::string_view name) {
  std::lock_guard lock{mutex_};
  const std::string key{name};

  auto cfg_it = configs_.find(key);
  if (cfg_it == configs_.end()) {
    log_.error("Start: '{}' not registered", name);
    return std::nullopt;
  }

  const auto state = states_.at(key);
  if (state == ProcessState::Running || state == ProcessState::Starting) {
    log_.warn("Process '{}' already running", name);
    return name_to_pid_.contains(key)
               ? std::optional<pid_t>{name_to_pid_.at(key)}
               : std::nullopt;
  }

  states_[key] = ProcessState::Starting;

  const pid_t pid = SpawnProcess(cfg_it->second);
  if (pid < 0) {
    log_.error("Failed to spawn '{}'", name);
    states_[key] = ProcessState::Failed;
    return std::nullopt;
  }

  pid_to_name_[pid] = key;
  name_to_pid_[key] = pid;
  started_at_[key] = std::chrono::steady_clock::now();
  states_[key] = ProcessState::Running;

  log_.info("Started '{}' (pid {})", name, pid);
  return pid;
}

bool ProcessManager::Stop(std::string_view name) {
  std::unique_lock lock{mutex_};
  const std::string key{name};

  auto it = name_to_pid_.find(key);
  if (it == name_to_pid_.end()) { return true; }

  const pid_t pid = it->second;
  const auto stop_timeout = configs_.contains(key)
                                ? configs_.at(key).stop_timeout
                                : std::chrono::milliseconds{5000};

  states_[key] = ProcessState::Stopping;
  log_.info("Stopping '{}' (pid {}) — SIGTERM", name, pid);
  kill(pid, SIGTERM);

  // Release lock while polling so HandleExit can acquire it.
  lock.unlock();

  // In PID 1 the reaper collects the child and calls HandleExit, which drops
  // the pid from name_to_pid_. Without a reaper (tests, plain processes) we
  // collect it ourselves and call HandleExit so the bookkeeping matches.
  const auto exited = [&] {
    if (int status = 0; waitpid(pid, &status, WNOHANG) == pid) {
      HandleExit(pid, status);
      return true;
    }
    std::lock_guard relock{mutex_};
    const auto cur = name_to_pid_.find(key);
    return cur == name_to_pid_.end() || cur->second != pid;
  };

  const auto deadline = std::chrono::steady_clock::now() + stop_timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (exited()) {
      log_.info("'{}' exited after SIGTERM", name);
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
  }

  // Only kill the pid while it is still ours: after a reap it may be reused.
  if (exited()) { return true; }
  log_.warn("'{}' did not exit after SIGTERM — SIGKILL", name);
  kill(pid, SIGKILL);
  // SIGKILL can't be ignored: wait until it is collected (by us or the
  // reaper), so Stop() returns with the state Stopped, not Stopping and a
  // zombie, also without a reaper.
  const auto kill_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (std::chrono::steady_clock::now() < kill_deadline) {
    if (exited()) { return true; }
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  log_.error("'{}' (pid {}) still there after SIGKILL", name, pid);
  return false;
}

// ---------------------------------------------------------------------------
// SIGCHLD integration
// ---------------------------------------------------------------------------

bool ProcessManager::HandleExit(pid_t pid, int exit_code) {
  std::unique_lock lock{mutex_};

  auto it = pid_to_name_.find(pid);
  if (it == pid_to_name_.end()) { return false; }

  const std::string name = std::move(it->second);
  pid_to_name_.erase(it);
  name_to_pid_.erase(name);

  const bool was_stopping = (states_.at(name) == ProcessState::Stopping);
  const bool clean_exit = WIFEXITED(exit_code) && (WEXITSTATUS(exit_code) == 0);

  // It ran fine for a while: a fresh failure, max_restarts counts again.
  if (const auto started = started_at_.find(name);
      started != started_at_.end() &&
      std::chrono::steady_clock::now() - started->second >=
          configs_.at(name).stable_run) {
    restart_counts_[name] = 0;
  }

  if (was_stopping || clean_exit) {
    states_[name] = ProcessState::Stopped;
    log_.info("'{}' (pid {}) stopped (exit_code={})", name, pid, exit_code);
  } else {
    states_[name] = ProcessState::Failed;
    log_.warn("'{}' (pid {}) exited unexpectedly (exit_code={})",
              name,
              pid,
              exit_code);
  }

  // Release lock before firing callback — callback may call back into us.
  lock.unlock();

  if (on_exit_) { on_exit_(name, pid, exit_code); }

  if (!was_stopping) { ScheduleRestart(name); }

  return true;
}

// ---------------------------------------------------------------------------
// Restart scheduling
// ---------------------------------------------------------------------------

void ProcessManager::ScheduleRestart(std::string_view name) {
  std::unique_lock lock{mutex_};
  const std::string key{name};

  if (!configs_.contains(key)) { return; }

  const auto& config = configs_.at(key);

  if (!config.restart_on_failure) {
    log_.info("Restart disabled for '{}'", name);
    return;
  }

  if (!restarts_enabled_) {
    log_.info("Not restarting '{}': shutting down", name);
    return;
  }

  auto& count = restart_counts_.at(key);

  if (config.max_restarts > 0 && count >= config.max_restarts) {
    log_.error(
        "'{}' reached max restarts ({}), giving up", name, config.max_restarts);
    states_[key] = ProcessState::Failed;
    return;
  }

  ++count;
  states_[key] = ProcessState::Restarting;

  const auto delay = config.restart_delay;
  log_.info(
      "Scheduling restart #{} for '{}' in {}ms", count, name, delay.count());

  lock.unlock();

  auto done = std::make_shared<std::atomic<bool>>(false);
  std::jthread thread{[this, key, delay, done](std::stop_token st) {
    struct Done {
      std::atomic<bool>& flag;
      ~Done() { flag = true; }
    } mark{*done};
    // An exception escaping a thread calls std::terminate: fatal in PID 1.
    try {
      // Interruptible: the destructor stops a pending restart at once.
      std::mutex m;
      std::unique_lock wait_lock{m};
      std::condition_variable_any{}.wait_for(
          wait_lock, st, delay, [] { return false; });
      if (st.stop_requested()) return;
      log_.info("Restarting '{}'", key);
      if (on_restart_) {
        on_restart_(key);
      } else {
        std::ignore = Start(key);
      }
    } catch (const std::exception& e) {
      log_.error("Restart of '{}' failed: {}", key, e.what());
    } catch (...) { log_.error("Restart of '{}' failed", key); }
  }};

  {
    std::lock_guard restarts_lock{restarts_mutex_};
    if (restarts_enabled_) {
      std::erase_if(restarts_, [](PendingRestart& r) {
        if (!r.done->load()) return false;
        r.thread.join();  // finished: joining is immediate
        return true;
      });
      restarts_.push_back({std::move(done), std::move(thread)});
      return;
    }
  }
  // CancelRestarts() ran since the check above: this one is cancelled too
  // (the jthread's destructor stops and joins it, outside the lock).
}

void ProcessManager::CancelRestarts() {
  restarts_enabled_ = false;
  std::list<PendingRestart> pending;
  {
    std::lock_guard lock{restarts_mutex_};
    pending.swap(restarts_);
  }
  if (!pending.empty()) {
    log_.info("Cancelling {} pending restart(s)", pending.size());
  }
  pending.clear();  // request_stop + join each (outside the lock)
}

void ProcessManager::EnableRestarts() {
  restarts_enabled_ = true;
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

bool ProcessManager::HasProcess(std::string_view name) const {
  std::lock_guard lock{mutex_};
  return configs_.contains(std::string{name});
}

bool ProcessManager::IsRunning(std::string_view name) const {
  std::lock_guard lock{mutex_};
  auto it = states_.find(std::string{name});
  return it != states_.end() && it->second == ProcessState::Running;
}

ProcessManager::ProcessState ProcessManager::GetState(
    std::string_view name) const {
  std::lock_guard lock{mutex_};
  auto it = states_.find(std::string{name});
  return it != states_.end() ? it->second : ProcessState::Failed;
}

std::optional<pid_t> ProcessManager::GetPid(std::string_view name) const {
  std::lock_guard lock{mutex_};
  auto it = name_to_pid_.find(std::string{name});
  return it != name_to_pid_.end() ? std::optional<pid_t>{it->second}
                                  : std::nullopt;
}

std::vector<ProcessManager::ProcessConfig> ProcessManager::GetConfigs() const {
  std::lock_guard lock{mutex_};
  std::vector<ProcessConfig> result;
  result.reserve(configs_.size());
  std::ranges::transform(configs_,
                         std::back_inserter(result),
                         [](const auto& kv) { return kv.second; });
  return result;
}

// ---------------------------------------------------------------------------
// Callbacks
// ---------------------------------------------------------------------------

void ProcessManager::SetExitCallback(ExitCallback callback) {
  std::lock_guard lock{mutex_};
  on_exit_ = std::move(callback);
}

void ProcessManager::SetRestartCallback(RestartCallback callback) {
  on_restart_ = std::move(callback);
}

void ProcessManager::SetChannelCallback(ChannelCallback callback) {
  std::lock_guard lock{mutex_};
  on_channel_ = std::move(callback);
}

std::optional<ProcessManager::ProcessConfig> ProcessManager::GetConfig(
    std::string_view name) const {
  std::lock_guard lock{mutex_};
  const auto it = configs_.find(std::string{name});
  return it == configs_.end() ? std::nullopt
                              : std::optional<ProcessConfig>{it->second};
}

// ---------------------------------------------------------------------------
// Config loading
// ---------------------------------------------------------------------------

std::vector<ProcessManager::ProcessConfig> ProcessManager::LoadProcesses(
    std::string_view source, std::string_view services_dir) {
  aember::utils::config::ConfigError error;

  parser_.SetServicesDir(std::string{services_dir});
  if (!parser_.ParseFile(std::string{source}, error)) {
    log_.error("Failed to load processes from '{}': {}", source, error.message);
    return {};
  }
  for (const auto& [name, why] : parser_.GetSkipped()) {
    log_.error("Service '{}' not started: {}", name, why);
  }

  log_.info("Loaded process configs from '{}'", source);
  return parser_.GetProcesses();
}

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

pid_t ProcessManager::SpawnProcess(const ProcessConfig& config) {
  // `ipc`: a channel pair; the child gets its end as fd 3.
  aember::utils::ipc::Channel mine;
  aember::utils::ipc::Channel theirs;
  if (config.ipc) {
    auto pair = aember::utils::ipc::Channel::Pair();
    if (!pair) {
      log_.error("'{}': no channel: {}", config.name, pair.error());
      return -1;
    }
    mine = std::move(pair->first);
    theirs = std::move(pair->second);
    // Ours goes to the owner (PID 1's hub) before the fork: what the hub
    // sends on Add (e.g. "console muted" while a debug shell is open) is
    // then already waiting when the daemon starts. If the fork fails, the
    // hub just sees the channel close. Called with mutex_ held (from Start).
    if (on_channel_) on_channel_(config.name, std::move(mine));
  }

  // stdout/stderr through the relay (falls back to inheriting ours).
  const auto [out_read, out_write] = OutputRelay::Pipe();
  const pid_t pid = fork();

  if (pid < 0) {
    if (out_read >= 0) {
      ::close(out_read);
      ::close(out_write);
    }
    log_.error("fork() failed for '{}': {}",
               config.name,
               std::system_category().message(errno));
    return -1;
  }

  if (pid == 0) {
    // Unblock all signals in child — PID1 blocks them for signalfd
    // but child processes must receive signals normally
    sigset_t all_signals;
    sigfillset(&all_signals);
    // NOLINTNEXTLINE(concurrency-mt-unsafe): fork child: one thread
    sigprocmask(SIG_UNBLOCK, &all_signals, nullptr);

    if (out_write >= 0) {
      dup2(out_write, STDOUT_FILENO);  // dup2 clears close-on-exec
      dup2(out_write, STDERR_FILENO);
    }

    if (theirs.Valid()) {
      const int kFd = aember::utils::ipc::kInheritedFd;
      if (theirs.Fd() == kFd) {
        fcntl(kFd, F_SETFD, 0);  // keep it across exec
      } else {
        dup2(theirs.Fd(), kFd);  // dup2 clears close-on-exec
      }
    }

    if (!config.working_directory.empty()) {
      chdir(config.working_directory.c_str());
    }

    for (const auto& [key, value] : config.environment) {
      // fork child before exec: one thread.
      // NOLINTNEXTLINE(concurrency-mt-unsafe)
      setenv(key.c_str(), value.c_str(), 1);
    }

    std::vector<char*> argv;
    argv.reserve(config.args.size() + 2);
    argv.push_back(const_cast<char*>(config.executable.c_str()));
    std::ranges::transform(
        config.args, std::back_inserter(argv), [](const auto& a) {
          return const_cast<char*>(a.c_str());
        });
    argv.push_back(nullptr);

    execvp(config.executable.c_str(), argv.data());
    _exit(1);
  }

  // Parent: the child's end is closed here (theirs goes out of scope).
  if (out_read >= 0) {
    ::close(out_write);
    OutputRelay::Get().Add(out_read, config.name);
  }
  return pid;
}

}  // namespace aember::process_manager
