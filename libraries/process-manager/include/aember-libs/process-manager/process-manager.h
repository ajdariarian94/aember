/**
 * @file process-manager.h
 * @author Arian Ajdari
 * @brief Spawn(): starts one native (non-LXC) process. The supervision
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

/**
 * fork/exec @p config: signals unblocked, working directory, environment;
 * stdout/stderr go through PID 1's output relay (to the console, or to the
 * log file while console logging is off); @p ipc_fd (if >= 0) becomes the
 * child's fd 3. Returns the pid, or -1 if fork failed (a failed exec exits
 * the child with 1).
 */
pid_t Spawn(const ProcessConfig& config, int ipc_fd = -1);

}  // namespace aember::process_manager
