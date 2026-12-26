/**
 * @file process-manager.cpp
 * @author Arian Ajdari
 * @brief Tests for Spawn(): arguments, environment, working directory, a
 *        failed exec, the ipc channel on fd 3, output through the relay.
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

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using aember::process_manager::ProcessConfig;
using aember::process_manager::Spawn;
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

TEST(SpawnTest, MissingExecutableExitsWithOne) {
  ProcessConfig cfg;
  cfg.name = "missing";
  cfg.executable = "/nonexistent/aember-test-binary";
  const pid_t pid = Spawn(cfg);
  ASSERT_GT(pid, 0);  // fork worked; the exec in the child didn't
  const int status = WaitStatus(pid);
  EXPECT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 1);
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
