/**
 * @file updated.h
 * @author Arian Ajdari
 * @brief aember-updated: system updates on A/B slots (doc/system-updates.md).
 *
 * Writes a verified system image (`.aember-os`) to the slot that isn't
 * running, makes it the trial for the next boots, and commits the trial
 * once the new system has been healthy for a while; if it never gets
 * healthy, it reboots, and the initramfs rolls back when the tries are
 * used up.
 *
 * Control socket (default /run/aember-updated/control.sock, directory
 * 0700), one JSON request per connection:
 *
 *   {"op": "status"}               -> {"ok": true, "status": {...}}
 *   {"op": "install", "path": p}   start writing the image at p (in the
 *                                  background; "status" shows progress)
 *   {"op": "reboot"}               reboot now (into the trial)
 *   {"op": "rollback"}             boot the previous (good) system next
 *
 * The same program is its own client: `aember-updated status`,
 * `aember-updated install FILE [--no-wait] [--reboot]`,
 * `aember-updated reboot`, `aember-updated rollback`.
 */
#pragma once

#include <aember-libs/utils/package/package.h>
#include <aember-libs/utils/slots/slots.h>

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace aember::updated {

/// The board's /etc/aember/update.json (only the device's part; the packer
/// reads the sizes).
struct UpdateConfig {
  int max_tries{aember::utils::slots::kDefaultMaxTries};
  /// How long the new system must be healthy before it is committed.
  int commit_after_s{30};
  /// A trial that isn't healthy after this long is rebooted.
  int health_timeout_s{300};
  /// Accept unsigned system images (development boards only).
  bool allow_unsigned{false};
  /// Healthy means every service runs and, with this, every container too.
  bool require_containers{true};
};
std::expected<UpdateConfig, std::string> ParseUpdateConfig(
    const nlohmann::json& json);

/// /etc/aember/release.json, written by the packer: what this system is.
struct Release {
  std::string version;
  std::string arch;
};
Release ReadRelease(const std::string& path);

struct UpdatedOptions {
  std::string config = "/etc/aember/update.json";
  std::string release = "/etc/aember/release.json";
  std::string state = "/var/lib/aember-slots/slots.json";
  std::string keys_dir = "/etc/aember/keys";
  std::string socket = "/run/aember-updated/control.sock";
  std::string status_file = "/var/log/aember-status.json";
  std::string log_file = "/var/log/aember-updated.log";
  /// The block device of a GPT partition (tests: a plain file).
  std::function<std::string(std::string_view)> find_partition =
      [](std::string_view name) {
        return aember::utils::slots::FindPartition(name);
      };
  /// Ask PID 1 to reboot (SIGTERM; tests: a flag).
  std::function<void()> reboot;
};

/// Whether PID 1's status (/var/log/aember-status.json) says the system is
/// healthy: every service "running", and every container too if
/// @p require_containers. An empty or missing list isn't healthy.
bool Healthy(const nlohmann::json& status, bool require_containers);

class Updater {
 public:
  Updater(UpdatedOptions options, UpdateConfig config, Release release);
  ~Updater();
  Updater(const Updater&) = delete;
  Updater& operator=(const Updater&) = delete;

  /// State, booted slot, versions, install progress.
  nlohmann::json Status();

  /// Write the image at @p path to the other slot now (blocking).
  std::expected<void, std::string> Install(const std::string& path);
  /// The same on a background thread; one at a time.
  std::expected<void, std::string> StartInstall(const std::string& path);
  /// Wait for a background install (tests, shutdown).
  void JoinInstall();

  /// Boot the previous, good system next time.
  std::expected<void, std::string> Rollback();
  void Reboot();

  /// The booted system is a trial (it may be committed).
  bool OnTrial();
  /// Called periodically: commits the trial once healthy for
  /// commit_after_s, reboots after health_timeout_s. @p now is steady time.
  /// Returns true once there's nothing more to watch.
  bool WatchTrial(std::chrono::steady_clock::time_point now);

  /// One control request (never throws).
  nlohmann::json Handle(const nlohmann::json& request);

 private:
  std::expected<aember::utils::slots::State, std::string> LoadState();

  UpdatedOptions options_;
  UpdateConfig config_;
  Release release_;
  std::mutex mutex_;  ///< the state file

  // Background install.
  std::mutex install_mutex_;
  std::jthread install_thread_;
  std::atomic<bool> installing_{false};
  std::atomic<std::uint64_t> written_{0};
  std::atomic<std::uint64_t> total_{0};
  std::string install_result_;  ///< "", "ok", or the error (install_mutex_)

  // Trial watch.
  std::optional<std::chrono::steady_clock::time_point> watch_start_;
  std::optional<std::chrono::steady_clock::time_point> healthy_since_;
};

/// The service: control socket, trial watch, ready on the PID 1 channel.
int RunUpdated(const UpdatedOptions& options);

/// The client: `aember-updated <command> ...`; returns the exit code.
int RunClient(const UpdatedOptions& options, int argc, char** argv);

}  // namespace aember::updated
