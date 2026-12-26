/**
 * @file process-manager.cpp
 * @author Arian Ajdari
 * @brief Tests for Spawn(): arguments, environment, working directory, a
 *        failed exec, the ipc channel on fd 3, the pidfd, output through
 *        the relay.
 *        Supervision (state, restarts, stop) is tested in service-manager.
 * @version 0.4
 * @date 2026-12-27
 *
 * @copyright Copyright (c) 2025, Aember, All rights reserved.
 */
#include <aember-libs/process-manager/process-manager.h>
#include <aember-libs/utils/ipc/channel.h>
#include <aember-libs/utils/logging/logging.h>

#include <gtest/gtest.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using aember::process_manager::ProcessConfig;
using aember::process_manager::SendSignal;
using aember::process_manager::Spawned;

/// Spawn and drop the pidfd (most tests only need the pid).
pid_t Spawn(const ProcessConfig& config, int ipc_fd = -1) {
  const Spawned s = aember::process_manager::Spawn(config, ipc_fd);
  if (s.pidfd >= 0) ::close(s.pidfd);
  return s.pid;
}
using namespace std::chrono_literals;

ProcessConfig Shell(const std::string& name, const std::string& script) {
  ProcessConfig cfg;
  cfg.name = name;
  cfg.executable = "/bin/sh";
  cfg.args = {"-c", script};
  return cfg;
}

int WaitStatus(pid_t pid) {
  int status = 0;
  EXPECT_EQ(::waitpid(pid, &status, 0), pid);
  return status;
}

TEST(SpawnTest, ArgsEnvironmentAndWorkingDirectory) {
  const auto dir = std::filesystem::temp_directory_path() /
                   ("pm-cwd-" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  ProcessConfig cfg;
  cfg.name = "env";
  cfg.executable = "/bin/sh";
  // An absolute output path: a broken chdir (e.g. under `aember mutate`)
  // must fail the check, not drop a file wherever the test runs.
  cfg.args = {"-c", "echo \"$GREETING $1 $(pwd)\" > \"$OUT\"", "sh", "arg1"};
  cfg.environment = {{"GREETING", "hello"}, {"OUT", (dir / "out").string()}};
  cfg.working_directory = dir.string();
  const pid_t pid = Spawn(cfg);
  ASSERT_GT(pid, 0);
  WaitStatus(pid);
  std::ifstream out{dir / "out"};
  std::string line;
  std::getline(out, line);
  std::filesystem::remove_all(dir);
  EXPECT_EQ(line, "hello arg1 " + dir.string());
}

// posix_spawn reports a failed exec to the caller (fork/exec used to leave
// a child that exited with 1).
TEST(SpawnTest, MissingExecutableFailsInTheCaller) {
  ProcessConfig cfg;
  cfg.name = "missing";
  cfg.executable = "/nonexistent/aember-test-binary";
  errno = 0;
  const Spawned s = aember::process_manager::Spawn(cfg);
  EXPECT_EQ(s.pid, -1);
  EXPECT_EQ(s.pidfd, -1);
  EXPECT_EQ(errno, ENOENT);
}

TEST(SpawnTest, PathLookupLikeExecvp) {
  ProcessConfig cfg;
  cfg.name = "true";
  cfg.executable = "true";  // no slash: found in PATH
  const pid_t pid = Spawn(cfg);
  ASSERT_GT(pid, 0);
  const int status = WaitStatus(pid);
  EXPECT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
}

// The pidfd signals exactly that process; once it is reaped, a signal
// fails (ESRCH) instead of hitting whoever got the pid next.
TEST(SpawnTest, SignalsGoThroughThePidfd) {
  const Spawned s =
      aember::process_manager::Spawn(Shell("sleeper", "sleep 30"));
  ASSERT_GT(s.pid, 0);
  ASSERT_GE(s.pidfd, 0) << "kernel without pidfd_open";
  EXPECT_TRUE(SendSignal(s, SIGTERM));
  const int status = WaitStatus(s.pid);
  EXPECT_TRUE(WIFSIGNALED(status));
  EXPECT_FALSE(SendSignal(s, SIGTERM));  // reaped: gone
  ::close(s.pidfd);
}

TEST(SpawnTest, EnvironmentKeepsOursAndOverrides) {
  ::setenv("AEMBER_SPAWN_KEEP", "kept", 1);
  ::setenv("AEMBER_SPAWN_OVER", "old", 1);
  const auto out = std::filesystem::temp_directory_path() /
                   ("pm-env-" + std::to_string(::getpid()));
  auto cfg =
      Shell("env",
            "echo \"$AEMBER_SPAWN_KEEP $AEMBER_SPAWN_OVER\" > " + out.string());
  cfg.environment = {{"AEMBER_SPAWN_OVER", "new"}};
  const pid_t pid = Spawn(cfg);
  ASSERT_GT(pid, 0);
  WaitStatus(pid);
  std::ifstream in{out};
  std::string line;
  std::getline(in, line);
  std::filesystem::remove(out);
  EXPECT_EQ(line, "kept new");
}

// The channel fd may already be 3 (a fresh process's first free fd).
TEST(SpawnTest, IpcFdThatIsAlready3) {
  auto pair = aember::utils::ipc::Channel::Pair();
  ASSERT_TRUE(pair);
  // Put the channel on fd 3 here, keeping whatever the test runner has
  // there aside and restoring it afterwards.
  const int saved = ::fcntl(3, F_DUPFD_CLOEXEC, 10);  // -1: fd 3 was free
  ASSERT_EQ(::dup3(pair->second.Fd(), 3, O_CLOEXEC), 3);
  const pid_t pid =
      Spawn(Shell("daemon", R"(printf '{"type":"ready"}' >&3)"), 3);
  if (saved >= 0) {
    ::dup3(saved, 3, O_CLOEXEC);
    ::close(saved);
  } else {
    ::close(3);
  }
  ASSERT_GT(pid, 0);
  pair->second = {};
  const auto msg = pair->first.Receive(5s);
  ASSERT_TRUE(msg.has_value());
  EXPECT_EQ(aember::utils::ipc::TypeOf(*msg), "ready");
  WaitStatus(pid);
}

TEST(SpawnTest, IpcFdBecomesFd3) {
  auto pair = aember::utils::ipc::Channel::Pair();
  ASSERT_TRUE(pair);
  const pid_t pid = Spawn(Shell("daemon", R"(printf '{"type":"ready"}' >&3)"),
                          pair->second.Fd());
  ASSERT_GT(pid, 0);
  pair->second = {};  // the parent closes the child's end
  const auto msg = pair->first.Receive(5s);
  ASSERT_TRUE(msg.has_value());
  EXPECT_EQ(aember::utils::ipc::TypeOf(*msg), "ready");
  WaitStatus(pid);
}

// Regression: a child inherited PID 1's blocked signals (signalfd) and
// SIGTERM never reached it.
TEST(SpawnTest, ChildHasNoSignalsBlocked) {
  sigset_t block;
  sigemptyset(&block);
  sigaddset(&block, SIGTERM);
  sigset_t old;
  ASSERT_EQ(::pthread_sigmask(SIG_BLOCK, &block, &old), 0);
  const pid_t pid = Spawn(Shell("blocked", "sleep 30"));
  ::pthread_sigmask(SIG_SETMASK, &old, nullptr);
  ASSERT_GT(pid, 0);
  std::this_thread::sleep_for(100ms);
  ::kill(pid, SIGTERM);
  const int status = WaitStatus(pid);
  EXPECT_TRUE(WIFSIGNALED(status));
  EXPECT_EQ(WTERMSIG(status), SIGTERM);
}

}  // namespace

// Regression: services' raw output (liblxc's stderr, printf) inherited PID
// 1's console and wrote over an open debug shell. Now it goes through a
// relay: to the log file only while console logging is off.
TEST(SpawnOutputTest, RawOutputGoesToTheLogWhileTheConsoleIsMuted) {
  namespace logging = aember::utils::logging;
  const auto log = std::filesystem::temp_directory_path() /
                   ("pm-relay-" + std::to_string(::getpid()) + ".log");
  std::filesystem::remove(log);
  logging::enable_file_logging(log);
  logging::set_console_logging(false);

  const pid_t pid = Spawn(Shell("talker", "echo out-line; echo err-line >&2"));
  ASSERT_GT(pid, 0);
  WaitStatus(pid);

  std::string text;
  for (int i = 0; i < 200; ++i) {
    logging::flush();
    std::ifstream in{log};
    text.assign(std::istreambuf_iterator<char>{in}, {});
    if (text.find("[talker] err-line") != std::string::npos &&
        text.find("[talker] out-line") != std::string::npos) {
      break;
    }
    std::this_thread::sleep_for(10ms);
  }
  logging::set_console_logging(true);
  EXPECT_NE(text.find("[talker] out-line"), std::string::npos) << text;
  EXPECT_NE(text.find("[talker] err-line"), std::string::npos) << text;
  std::filesystem::remove(log);
}
