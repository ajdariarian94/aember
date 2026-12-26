/**
 * @file service-manager.h
 * @author Arian Ajdari
 * @brief ServiceManager — PID 1's service supervisor: registry, dependency
 *        order, readiness, restarts, stop; one state per service. Spawning
 *        itself is process_manager::Spawn(). Containers are not its
 *        business (they live in `aember containerd`, one of its services).
 * @version 0.7
 * @date 2026-12-27
 *
 * @copyright Copyright (c) 2025, Aember, All rights reserved.
 */
#pragma once

#include <aember-libs/child-supervisor/child-supervisor.h>
#include <aember-libs/service-manager/dependency-resolver.h>
#include <aember-libs/utils/ipc/channel.h>
#include <aember-libs/utils/logging/logging.h>
#include <aember-libs/utils/process/process-config-parser.h>
#include <aember-libs/utils/process/process-config.h>
#include <aember-libs/utils/process/process-state.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <sys/types.h>

namespace aember::service_manager {

/**
 * Responsibilities:
 *  - registry: one entry per service (config, state, pid, restart count)
 *  - start in dependency order; a service whose dependencies aren't
 *    running yet waits and starts as soon as they are
 *  - readiness: a service started with `ipc` stays Starting until
 *    MarkReady() (or its ready_timeout, see CheckReadyTimeouts())
 *  - restarts after an exit nobody asked for (restart_on_failure,
 *    restart_delay, max_restarts, stable_run)
 *  - stop: SIGTERM, SIGKILL after stop_timeout; dependents first in StopAll
 *  - every state change reported through StateChangeCallback
 */
class ServiceManager {
 public:
  using ProcessConfig = aember::utils::process::ProcessConfig;
  using ProcessState = aember::utils::process::ProcessState;
  using Logger = aember::utils::logging::Logger;

  using StateChangeCallback = std::move_only_function<void(
      const std::string& /*name*/, ProcessState /*old_state*/,
      ProcessState /*new_state*/)>;
  /// PID 1's end of the channel of a service started with `ipc` (one call
  /// per start; a restart brings a new channel). Called before the fork, so
  /// what the owner sends right away is waiting when the process starts.
  /// Called with the manager's lock held: must not call back into it.
  using ChannelCallback = std::move_only_function<void(
      const std::string& /*name*/, aember::utils::ipc::Channel)>;

  ServiceManager(DependencyResolver& dependency_resolver,
                 aember::child_supervisor::ChildSupervisor& supervisor);
  /// StopAll(), then SIGKILL for anything still running.
  ~ServiceManager();

  ServiceManager(const ServiceManager&) = delete;
  ServiceManager& operator=(const ServiceManager&) = delete;

  // ---------------------------------------------------------------------------
  // Registry
  // ---------------------------------------------------------------------------

  /// Register a service (Stopped). False: no name/executable, or a duplicate.
  bool Add(const ProcessConfig& config);
  /// Deregister. Stops first if running.
  bool Remove(std::string_view name);
  /// services.json at @p source, each service's settings from
  /// @p services_dir/<name>/config.json (skipped ones are logged).
  std::vector<ProcessConfig> Load(
      std::string_view source,
      std::string_view services_dir = aember::utils::process::kServicesDir);

  // ---------------------------------------------------------------------------
  // Lifecycle
  // ---------------------------------------------------------------------------

  /** Start now if the dependencies are running; otherwise false, and the
   *  service starts as soon as they are (Stop cancels that). */
  bool Start(std::string_view name);
  /** SIGTERM, SIGKILL after its stop_timeout; also cancels a pending
   *  restart or a start waiting for dependencies. */
  bool Stop(std::string_view name);
  bool Restart(std::string_view name);

  /** Start everything in dependency order; services whose dependencies
   *  aren't running yet start as soon as they are. Enables restarts. */
  void StartAll();
  /** Cancel pending restarts (none fires later), then stop everything,
   *  dependents before their dependencies. */
  void StopAll();

  /** The service reported ready over its channel. */
  void MarkReady(std::string_view name);
  /** Whether a service's ready timeout is still pending (boot, a restart):
   *  then CheckReadyTimeouts() should run about every second. */
  bool AwaitingReady() const;
  /** Treat services that didn't report ready within ready_timeout as up
   *  (logged), so their dependents don't wait forever. Call periodically. */
  void CheckReadyTimeouts();

  // ---------------------------------------------------------------------------
  // Queries
  // ---------------------------------------------------------------------------

  [[nodiscard]] bool Has(std::string_view name) const;
  /// Failed for an unknown name.
  [[nodiscard]] ProcessState GetState(std::string_view name) const;
  [[nodiscard]] std::vector<std::string> GetNames() const;
  [[nodiscard]] std::optional<pid_t> GetPid(std::string_view name) const;
  [[nodiscard]] std::optional<ProcessConfig> GetConfig(
      std::string_view name) const;

  // ---------------------------------------------------------------------------
  // SIGCHLD integration
  // ---------------------------------------------------------------------------

  /** True if @p pid was one of ours (state updated, restart scheduled per
   *  its policy); false if unknown. */
  bool HandleExit(pid_t pid, int exit_code);

  // ---------------------------------------------------------------------------
  // Callbacks (set before StartAll)
  // ---------------------------------------------------------------------------

  /// Called with the manager's lock held: must not call back into it.
  void SetStateChangeCallback(StateChangeCallback callback);
  void SetChannelCallback(ChannelCallback callback);

 private:
  struct Service {
    ProcessConfig config;
    ProcessState state = ProcessState::Stopped;
    pid_t pid = -1;
    int pidfd = -1;  ///< for signals; closed when the exit is handled
    /// Restarts in a row; reset by a run of at least `stable_run`.
    unsigned int restarts = 0;
    std::chrono::steady_clock::time_point started_at{};
    /// Started with `ipc`, waiting for "ready" until then.
    std::optional<std::chrono::steady_clock::time_point> ready_deadline;
    /// Wanted, but blocked on dependencies.
    bool waiting = false;
  };

  bool StartInternal(std::string_view name, bool is_restart);
  /// Set the state and report the change. Caller holds mutex_.
  void SetState(const std::string& name, Service& s, ProcessState new_state);
  /// After an exit nobody asked for. Caller holds mutex_.
  void ScheduleRestart(const std::string& name, Service& s);
  /// Start waiting services whose dependencies are now running.
  void StartWaiting();
  void CancelRestarts();
  DependencyResolver::DependencyGraph Graph() const;

  DependencyResolver& dependency_resolver_;
  aember::child_supervisor::ChildSupervisor& child_supervisor_;

  std::map<std::string, Service> services_;
  std::map<pid_t, std::string> pid_to_name_;
  mutable std::mutex mutex_;

  /// Pending restarts: stopped and joined by CancelRestarts() (StopAll, the
  /// destructor), so none runs on a destroyed manager; finished ones are
  /// pruned when the next one is added.
  struct PendingRestart {
    std::shared_ptr<std::atomic<bool>> done;
    std::jthread thread;
  };
  std::mutex restarts_mutex_;
  std::list<PendingRestart> restarts_;
  /// False between StopAll() and StartAll(). Checked when a restart is
  /// scheduled and again when it is queued (under restarts_mutex_), so none
  /// slips past a CancelRestarts().
  std::atomic<bool> restarts_enabled_{true};

  StateChangeCallback state_change_callback_;
  ChannelCallback channel_callback_;

  aember::utils::process::ProcessConfigParser parser_{};

  mutable Logger log_{"service-manager"};
};

}  // namespace aember::service_manager
