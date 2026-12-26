/**
 * @file service-manager.cpp
 * @author Arian Ajdari
 * @brief ServiceManager implementation: one table per service, one lock.
 * @version 0.7
 * @date 2026-12-27
 *
 * @copyright Copyright (c) 2025, Aember, All rights reserved.
 */

#include <aember-libs/process-manager/process-manager.h>
#include <aember-libs/service-manager/service-manager.h>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <ranges>
#include <system_error>
#include <thread>

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace aember::service_manager {

using ProcessState = ServiceManager::ProcessState;
using Clock = std::chrono::steady_clock;

// ---------------------------------------------------------------------------
// Ctor / Dtor
// ---------------------------------------------------------------------------

ServiceManager::ServiceManager(
    DependencyResolver& dependency_resolver,
    aember::child_supervisor::ChildSupervisor& supervisor)
    : dependency_resolver_(dependency_resolver), child_supervisor_(supervisor) {
  log_.info("ServiceManager initialized");
}

ServiceManager::~ServiceManager() {
  StopAll();
  std::lock_guard lock{mutex_};
  for (auto& [name, s] : services_) {
    if (s.pid < 0) { continue; }
    log_.info("Killing '{}' (pid {})", name, s.pid);
    aember::process_manager::SendSignal({s.pid, s.pidfd}, SIGKILL);
    if (s.pidfd >= 0) { ::close(s.pidfd); }
  }
}

// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------

bool ServiceManager::Add(const ProcessConfig& config) {
  if (config.name.empty()) {
    log_.error("Cannot add a service with an empty name");
    return false;
  }
  if (config.executable.empty()) {
    log_.error("Cannot add service '{}' with an empty executable", config.name);
    return false;
  }
  std::lock_guard lock{mutex_};
  if (services_.contains(config.name)) {
    log_.warn("Service '{}' already registered", config.name);
    return false;
  }
  services_[config.name].config = config;
  log_.info("Registered '{}' ({})", config.name, config.executable);
  return true;
}

bool ServiceManager::Remove(std::string_view name) {
  if (!Stop(name)) {
    if (!Has(name)) {
      log_.warn("Remove: '{}' not found", name);
      return false;
    }
  }
  std::lock_guard lock{mutex_};
  const auto it = services_.find(std::string{name});
  if (it == services_.end()) { return false; }
  if (it->second.pid >= 0) { pid_to_name_.erase(it->second.pid); }
  if (it->second.pidfd >= 0) { ::close(it->second.pidfd); }
  services_.erase(it);
  log_.info("Removed '{}'", name);
  return true;
}

std::vector<ServiceManager::ProcessConfig> ServiceManager::Load(
    std::string_view source, std::string_view services_dir) {
  aember::utils::config::ConfigError error;
  parser_.SetServicesDir(std::string{services_dir});
  if (!parser_.ParseFile(std::string{source}, error)) {
    log_.error("Failed to load services from '{}': {}", source, error.message);
    return {};
  }
  for (const auto& [name, why] : parser_.GetSkipped()) {
    log_.error("Service '{}' not started: {}", name, why);
  }
  log_.info("Loaded service configs from '{}'", source);
  return parser_.GetProcesses();
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

bool ServiceManager::Start(std::string_view name) {
  return StartInternal(name, false);
}

DependencyResolver::DependencyGraph ServiceManager::Graph() const {
  std::lock_guard lock{mutex_};
  DependencyResolver::DependencyGraph graph;
  for (const auto& [name, s] : services_) {
    graph[name] = s.config.dependencies;
  }
  return graph;
}

bool ServiceManager::StartInternal(std::string_view name, bool is_restart) {
  const std::string key{name};
  const auto already = [](ProcessState st) {
    return st == ProcessState::Running || st == ProcessState::Starting;
  };

  {
    std::lock_guard lock{mutex_};
    const auto it = services_.find(key);
    if (it == services_.end()) {
      log_.error("Start: '{}' not registered", name);
      return false;
    }
    if (already(it->second.state)) { return true; }
    if (it->second.state == ProcessState::Stopping) { return false; }
  }

  // Without the lock: the resolver asks whether each dependency is running,
  // and that query (GetState) takes mutex_ (std::mutex, not recursive).
  if (!dependency_resolver_.CheckDependencies(key, Graph())) {
    // Remembered: it starts as soon as its dependencies run (also for
    // restarts, which happen while a dependency may itself be restarting).
    log_.info("'{}' waits for its dependencies", name);
    std::lock_guard lock{mutex_};
    if (const auto it = services_.find(key); it != services_.end()) {
      it->second.waiting = true;
    }
    return false;
  }

  pid_t pid = -1;
  bool needs_ready = false;
  {
    // Spawn under the lock: an exit the reaper reports right away waits
    // until the pid is recorded.
    std::lock_guard lock{mutex_};
    const auto it = services_.find(key);
    // Another thread may have started (or removed) it meanwhile.
    if (it == services_.end()) { return false; }
    Service& s = it->second;
    if (already(s.state)) { return true; }
    if (s.state == ProcessState::Stopping) { return false; }
    s.waiting = false;
    SetState(key, s, ProcessState::Starting);
    log_.info("Starting '{}'{}", name, is_restart ? " (restart)" : "");

    // `ipc`: a channel pair; the child gets its end as fd 3. Ours goes to
    // the owner (PID 1's hub) before the fork: what the hub sends on Add
    // (e.g. "console muted" while a debug shell is open) is then already
    // waiting when the daemon starts.
    aember::utils::ipc::Channel theirs;
    if (s.config.ipc) {
      auto pair = aember::utils::ipc::Channel::Pair();
      if (!pair) {
        log_.error("'{}': no channel: {}", name, pair.error());
        SetState(key, s, ProcessState::Failed);
        return false;
      }
      if (channel_callback_) { channel_callback_(key, std::move(pair->first)); }
      theirs = std::move(pair->second);
    }

    const auto spawned = aember::process_manager::Spawn(
        s.config, theirs.Valid() ? theirs.Fd() : -1);
    if (spawned.pid < 0) {
      // E.g. the program is missing: a failed run, restarted per its policy
      // (it may appear later, on a filesystem mounted after boot).
      log_.error("Could not start '{}': {}",
                 name,
                 std::system_category().message(errno));
      s.started_at = Clock::now();
      SetState(key, s, ProcessState::Failed);
      ScheduleRestart(key, s);
      return false;
    }
    pid = spawned.pid;
    s.pid = pid;
    s.pidfd = spawned.pidfd;
    s.started_at = Clock::now();
    pid_to_name_[pid] = key;
    log_.info("Started '{}' (pid {})", name, pid);

    if (s.config.ipc) {
      s.ready_deadline = s.started_at + s.config.ready_timeout;
      needs_ready = true;
    } else {
      SetState(key, s, ProcessState::Running);
    }
  }

  child_supervisor_.AddChild(pid, key);
  if (!needs_ready) { StartWaiting(); }
  return true;
}

void ServiceManager::MarkReady(std::string_view name) {
  {
    std::lock_guard lock{mutex_};
    const auto it = services_.find(std::string{name});
    if (it == services_.end() || !it->second.ready_deadline) {
      log_.debug("'{}' ready, but no start was waiting for it", name);
      return;
    }
    it->second.ready_deadline.reset();
    log_.info("'{}' is ready", name);
    SetState(it->first, it->second, ProcessState::Running);
  }
  StartWaiting();
}

bool ServiceManager::AwaitingReady() const {
  std::lock_guard lock{mutex_};
  return std::ranges::any_of(services_, [](const auto& kv) {
    return kv.second.ready_deadline.has_value();
  });
}

void ServiceManager::CheckReadyTimeouts() {
  bool changed = false;
  {
    std::lock_guard lock{mutex_};
    const auto now = Clock::now();
    for (auto& [name, s] : services_) {
      if (!s.ready_deadline || now < *s.ready_deadline) { continue; }
      log_.warn("'{}' didn't report ready in time; treating it as up", name);
      s.ready_deadline.reset();
      SetState(name, s, ProcessState::Running);
      changed = true;
    }
  }
  if (changed) { StartWaiting(); }
}

void ServiceManager::StartWaiting() {
  std::vector<std::string> candidates;
  {
    std::lock_guard lock{mutex_};
    for (const auto& [name, s] : services_) {
      if (s.waiting) { candidates.push_back(name); }
    }
  }
  for (const auto& name : candidates) { StartInternal(name, false); }
}

bool ServiceManager::Stop(std::string_view name) {
  const std::string key{name};
  pid_t pid = -1;
  int pidfd = -1;  // our own copy: HandleExit closes the service's
  std::chrono::milliseconds stop_timeout{};
  {
    std::lock_guard lock{mutex_};
    const auto it = services_.find(key);
    if (it == services_.end()) {
      log_.error("Stop: '{}' not registered", name);
      return false;
    }
    Service& s = it->second;
    s.waiting = false;
    s.ready_deadline.reset();
    if (s.state == ProcessState::Stopped || s.state == ProcessState::Stopping) {
      return true;
    }
    if (s.pid < 0) {
      // Nothing running (failed, or a restart pending, which then sees the
      // state and doesn't start it): stopped now.
      SetState(key, s, ProcessState::Stopped);
      return true;
    }
    SetState(key, s, ProcessState::Stopping);
    pid = s.pid;
    if (s.pidfd >= 0) { pidfd = ::fcntl(s.pidfd, F_DUPFD_CLOEXEC, 0); }
    stop_timeout = s.config.stop_timeout;
  }
  struct CloseFd {
    int fd;
    ~CloseFd() {
      if (fd >= 0) { ::close(fd); }
    }
  } close_pidfd{pidfd};
  const aember::process_manager::Spawned process{pid, pidfd};

  log_.info("Stopping '{}' (pid {}) — SIGTERM", name, pid);
  aember::process_manager::SendSignal(process, SIGTERM);

  // In PID 1 the reaper collects the child and calls HandleExit, which drops
  // the pid. Without a reaper (tests, plain processes) we collect it
  // ourselves and call HandleExit so the bookkeeping matches.
  const auto exited = [&] {
    if (int status = 0; ::waitpid(pid, &status, WNOHANG) == pid) {
      HandleExit(pid, status);
      return true;
    }
    std::lock_guard lock{mutex_};
    return !pid_to_name_.contains(pid);
  };

  const auto deadline = Clock::now() + stop_timeout;
  while (Clock::now() < deadline) {
    if (exited()) {
      log_.info("'{}' exited after SIGTERM", name);
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
  }

  // Only kill the pid while it is still ours: after a reap it may be reused
  // (the pidfd makes this safe anyway, where the kernel has it).
  if (exited()) { return true; }
  log_.warn("'{}' did not exit after SIGTERM — SIGKILL", name);
  aember::process_manager::SendSignal(process, SIGKILL);
  // SIGKILL can't be ignored: wait until it is collected (by us or the
  // reaper), so Stop() returns with the state Stopped, not Stopping and a
  // zombie, also without a reaper.
  const auto kill_deadline = Clock::now() + std::chrono::seconds{2};
  while (Clock::now() < kill_deadline) {
    if (exited()) { return true; }
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  log_.error("'{}' (pid {}) still there after SIGKILL", name, pid);
  return false;
}

bool ServiceManager::Restart(std::string_view name) {
  if (!Stop(name)) { return false; }
  std::this_thread::sleep_for(std::chrono::milliseconds{100});
  return StartInternal(name, true);
}

// ---------------------------------------------------------------------------
// Exits and restarts
// ---------------------------------------------------------------------------

bool ServiceManager::HandleExit(pid_t pid, int exit_code) {
  std::lock_guard lock{mutex_};
  const auto pit = pid_to_name_.find(pid);
  if (pit == pid_to_name_.end()) { return false; }
  const std::string name = std::move(pit->second);
  pid_to_name_.erase(pit);
  const auto it = services_.find(name);
  if (it == services_.end()) { return true; }
  Service& s = it->second;
  s.pid = -1;
  if (s.pidfd >= 0) {
    ::close(s.pidfd);
    s.pidfd = -1;
  }
  s.ready_deadline.reset();

  const bool was_stopping = s.state == ProcessState::Stopping;
  const bool clean_exit = WIFEXITED(exit_code) && WEXITSTATUS(exit_code) == 0;

  // It ran fine for a while: a fresh failure, max_restarts counts again.
  if (Clock::now() - s.started_at >= s.config.stable_run) { s.restarts = 0; }

  if (was_stopping || clean_exit) {
    log_.info("'{}' (pid {}) stopped (exit_code={})", name, pid, exit_code);
    SetState(name, s, ProcessState::Stopped);
  } else {
    log_.warn("'{}' (pid {}) exited unexpectedly (exit_code={})",
              name,
              pid,
              exit_code);
    SetState(name, s, ProcessState::Failed);
  }
  if (!was_stopping) { ScheduleRestart(name, s); }
  return true;
}

void ServiceManager::ScheduleRestart(const std::string& name, Service& s) {
  if (!s.config.restart_on_failure) {
    log_.info("Restart disabled for '{}'", name);
    return;
  }
  if (!restarts_enabled_) {
    log_.info("Not restarting '{}': shutting down", name);
    return;
  }
  if (s.config.max_restarts > 0 && s.restarts >= s.config.max_restarts) {
    log_.error("'{}' reached max restarts ({}), giving up",
               name,
               s.config.max_restarts);
    SetState(name, s, ProcessState::Failed);
    return;
  }
  ++s.restarts;
  SetState(name, s, ProcessState::Restarting);
  const auto delay = s.config.restart_delay;
  log_.info("Scheduling restart #{} for '{}' in {}ms",
            s.restarts,
            name,
            delay.count());

  // The thread never takes mutex_ before its delay, and CancelRestarts
  // (which joins it) is never called with mutex_ held: no deadlock.
  auto done = std::make_shared<std::atomic<bool>>(false);
  std::jthread thread{[this, name, delay, done](std::stop_token st) {
    struct Done {
      std::atomic<bool>& flag;
      ~Done() { flag = true; }
    } mark{*done};
    // An exception escaping a thread calls std::terminate: fatal in PID 1.
    try {
      // Interruptible: CancelRestarts stops a pending restart at once.
      std::mutex m;
      std::unique_lock wait_lock{m};
      std::condition_variable_any{}.wait_for(
          wait_lock, st, delay, [] { return false; });
      if (st.stop_requested()) return;
      {
        // Stopped (or removed) meanwhile: no restart.
        std::lock_guard lock{mutex_};
        const auto it = services_.find(name);
        if (it == services_.end() ||
            it->second.state != ProcessState::Restarting) {
          return;
        }
      }
      log_.info("Restarting '{}'", name);
      StartInternal(name, true);
    } catch (const std::exception& e) {
      log_.error("Restart of '{}' failed: {}", name, e.what());
    } catch (...) { log_.error("Restart of '{}' failed", name); }
  }};

  std::lock_guard restarts_lock{restarts_mutex_};
  if (!restarts_enabled_) {
    // CancelRestarts() ran since the check above: cancelled too. Stopped
    // here (without waiting: the thread checks the token before it takes
    // mutex_, which we hold) and joined by the list's owner.
    thread.request_stop();
  }
  std::erase_if(restarts_, [](PendingRestart& r) {
    if (!r.done->load()) return false;
    r.thread.join();  // finished: joining is immediate
    return true;
  });
  restarts_.push_back({std::move(done), std::move(thread)});
}

void ServiceManager::CancelRestarts() {
  restarts_enabled_ = false;
  std::list<PendingRestart> pending;
  {
    std::lock_guard lock{restarts_mutex_};
    pending.swap(restarts_);
  }
  if (!pending.empty()) {
    log_.info("Cancelling {} pending restart(s)", pending.size());
  }
  pending.clear();  // request_stop + join each (outside every lock)
}

// ---------------------------------------------------------------------------
// Bulk operations
// ---------------------------------------------------------------------------

void ServiceManager::StartAll() {
  restarts_enabled_ = true;
  const auto order = dependency_resolver_.ResolveStartOrder(Graph());
  {
    std::lock_guard lock{mutex_};
    for (const auto& name : order) {
      if (const auto it = services_.find(name); it != services_.end()) {
        it->second.waiting = true;
      }
    }
  }
  for (const auto& name : order) {
    if (Has(name)) { StartInternal(name, false); }
  }
}

void ServiceManager::StopAll() {
  // First: a restart pending now would otherwise fire during (or after) the
  // shutdown and start its service again, or call into a destroyed
  // ServiceManager (spec/tla/StartGraph.tla, NoStartAfterShutdown).
  CancelRestarts();
  {
    std::lock_guard lock{mutex_};
    for (auto& [name, s] : services_) { s.waiting = false; }
  }
  // Dependents first: the reverse of the start order, then anything the
  // resolver left out (cycles, unknown dependencies).
  auto order = dependency_resolver_.ResolveStartOrder(Graph());
  std::ranges::reverse(order);
  for (const auto& name : GetNames()) {
    if (std::ranges::find(order, name) == order.end()) {
      order.push_back(name);
    }
  }
  for (const auto& name : order) {
    if (Has(name)) { Stop(name); }
  }
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

bool ServiceManager::Has(std::string_view name) const {
  std::lock_guard lock{mutex_};
  return services_.contains(std::string{name});
}

ProcessState ServiceManager::GetState(std::string_view name) const {
  std::lock_guard lock{mutex_};
  const auto it = services_.find(std::string{name});
  return it != services_.end() ? it->second.state : ProcessState::Failed;
}

std::vector<std::string> ServiceManager::GetNames() const {
  std::lock_guard lock{mutex_};
  std::vector<std::string> names;
  names.reserve(services_.size());
  for (const auto& [name, _] : services_) { names.push_back(name); }
  return names;
}

std::optional<pid_t> ServiceManager::GetPid(std::string_view name) const {
  std::lock_guard lock{mutex_};
  const auto it = services_.find(std::string{name});
  if (it == services_.end() || it->second.pid < 0) { return std::nullopt; }
  return it->second.pid;
}

std::optional<ServiceManager::ProcessConfig> ServiceManager::GetConfig(
    std::string_view name) const {
  std::lock_guard lock{mutex_};
  const auto it = services_.find(std::string{name});
  if (it == services_.end()) { return std::nullopt; }
  return it->second.config;
}

// ---------------------------------------------------------------------------
// Callbacks
// ---------------------------------------------------------------------------

void ServiceManager::SetStateChangeCallback(StateChangeCallback callback) {
  std::lock_guard lock{mutex_};
  state_change_callback_ = std::move(callback);
}

void ServiceManager::SetChannelCallback(ChannelCallback callback) {
  std::lock_guard lock{mutex_};
  channel_callback_ = std::move(callback);
}

void ServiceManager::SetState(const std::string& name, Service& s,
                              ProcessState new_state) {
  const auto old = s.state;
  if (old == new_state) { return; }
  s.state = new_state;
  log_.info("'{}': {} -> {}", name, ToString(old), ToString(new_state));
  if (state_change_callback_) { state_change_callback_(name, old, new_state); }
}

}  // namespace aember::service_manager
