/**
 * @file process-manager.h
 * @author Arian Ajdari
 * @brief Spawn(): starts one native (non-LXC) process (posix_spawn +
 *        pidfd). The supervision
 *        (state, restarts, stop) is ServiceManager's.
 * @version 0.4
 * @date 2026-12-27
 *
 * @copyright Copyright (c) 2025, Aember, All rights reserved.
 */
#pragma once

#include <aember-libs/utils/process/process-config.h>

#include <sys/types.h>

namespace aember::process_manager {

using ProcessConfig = aember::utils::process::ProcessConfig;

/// A started process: its pid and a pidfd for it (-1 if the kernel has no
/// pidfd_open, before 5.3). The owner closes the pidfd once it is reaped.
struct Spawned {
  pid_t pid = -1;
  int pidfd = -1;
};

/**
 * posix_spawn @p config (PATH lookup like execvp): no signals blocked and
 * every handler at its default in the child, working directory,
 * environment (ours plus the config's); stdout/stderr go through PID 1's
 * output relay (to the console, or to the log file while console logging
 * is off); @p ipc_fd (if >= 0) becomes the child's fd 3. On failure
 * (including a missing or non-executable program) pid is -1 and errno says
 * why.
 */
Spawned Spawn(const ProcessConfig& config, int ipc_fd = -1);

/// Signal @p process through its pidfd (kill() without one). False if it is
/// gone.
bool SendSignal(const Spawned& process, int signal);

}  // namespace aember::process_manager
