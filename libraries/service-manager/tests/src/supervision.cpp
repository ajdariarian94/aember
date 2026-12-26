/**
 * @file supervision.cpp
 * @author Arian Ajdari
 * @brief ServiceManager's supervision of one service: registry, stop
 *        (SIGTERM, SIGKILL, with and without a reaper), exits, restarts.
 *        (Formerly ProcessManager's tests; the two classes were merged.)
 * @version 0.1
 * @date 2026-12-27
 *
 * @copyright Copyright (c) 2025, Aember, All rights reserved.
 */
#include <aember-libs/child-supervisor/child-supervisor.h>
#include <aember-libs/service-manager/service-manager.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/wait.h>

namespace {

using aember::service_manager::DependencyResolver;
using aember::service_manager::ServiceManager;
using State = ServiceManager::ProcessState;
using Config = ServiceManager::ProcessConfig;
using namespace std::chrono_literals;

Config SleepConfig(const std::string& name) {
  Config cfg;
  cfg.name = name;
  cfg.executable = "sleep";
  cfg.args = {"30"};
  cfg.restart_on_failure = false;
  cfg.stop_timeout = 5s;
  return cfg;
}

bool Alive(pid_t pid) {
  return ::kill(pid, 0) == 0;
}

/// Wait until @p pid runs @p program (its exec happened). A signal sent in
/// the window between fork and exec can get lost under valgrind, which then
/// runs its own code in the child.
bool WaitForExec(pid_t pid, const std::string& program) {
  for (int i = 0; i < 200; ++i) {
    std::ifstream comm{"/proc/" + std::to_string(pid) + "/comm"};
    std::string name;
    std::getline(comm, name);
    if (name == program) return true;
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

/// A manager with no dependencies to wait for; counts restarts (a
/// Restarting -> Starting transition).
struct Manager {
  aember::child_supervisor::ChildSupervisor supervisor;
  DependencyResolver resolver{[](const std::string&) { return true; }};
  std::atomic<int> restarts{0};
  std::optional<ServiceManager> sm{std::in_place, resolver, supervisor};

  Manager() {
    sm->SetStateChangeCallback(
        [this](const std::string&, State from, State to) {
          if (from == State::Restarting && to == State::Starting) ++restarts;
        });
  }
  ServiceManager* operator->() { return &*sm; }

  /// Start @p name, wait for it to exit and hand the exit over.
  void RunToExit(const std::string& name) {
    ASSERT_TRUE(sm->Start(name));
    const auto pid = sm->GetPid(name);
    ASSERT_TRUE(pid);
    int status = 0;
    ASSERT_EQ(::waitpid(*pid, &status, 0), *pid);
    ASSERT_TRUE(sm->HandleExit(*pid, status));
  }

  bool WaitForRestarts(int n) {
    for (int i = 0; i < 200 && restarts.load() < n; ++i) {
      std::this_thread::sleep_for(10ms);
    }
    return restarts.load() >= n;
  }
};

// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------

TEST(SupervisionRegistryTest, RejectsInvalidAndDuplicateConfigs) {
  Manager m;
  auto cfg = SleepConfig("");
  EXPECT_FALSE(m->Add(cfg));  // no name
  cfg = SleepConfig("x");
  cfg.executable.clear();
  EXPECT_FALSE(m->Add(cfg));  // no executable
  EXPECT_TRUE(m->Add(SleepConfig("x")));
  EXPECT_FALSE(m->Add(SleepConfig("x")));  // duplicate
  EXPECT_TRUE(m->Has("x"));
  EXPECT_EQ(m->GetState("x"), State::Stopped);
  EXPECT_EQ(m->GetNames().size(), 1u);
  ASSERT_TRUE(m->GetConfig("x").has_value());
  EXPECT_EQ(m->GetConfig("x")->args, std::vector<std::string>{"30"});
  EXPECT_FALSE(m->GetConfig("y").has_value());
}

TEST(SupervisionRegistryTest, UnknownNames) {
  Manager m;
  EXPECT_FALSE(m->Start("nope"));
  EXPECT_EQ(m->GetState("nope"), State::Failed);
  EXPECT_FALSE(m->GetPid("nope").has_value());
  EXPECT_FALSE(m->HandleExit(999999, 0));  // not ours
}

TEST(SupervisionRegistryTest, LoadFromFile) {
  Manager m;
  EXPECT_TRUE(m->Load("/nonexistent/services.json").empty());
  const auto dir = std::filesystem::temp_directory_path() /
                   ("sm-test-" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir / "a");
  std::filesystem::create_directories(dir / "b");
  std::ofstream{dir / "a" / "config.json"} << R"({"executable":"/bin/true"})";
  std::ofstream{dir / "b" / "config.json"}
      << R"({"executable":"/bin/true","args":["1"]})";
  const auto path = dir / "services.json";
  std::ofstream{path} << R"({"services":[{"name":"a"},{"name":"b"}]})";
  const auto configs = m->Load(path.string(), dir.string());
  std::filesystem::remove_all(dir);
  ASSERT_EQ(configs.size(), 2u);
  EXPECT_EQ(configs[1].args, std::vector<std::string>{"1"});
}

// ---------------------------------------------------------------------------
// Stop
// ---------------------------------------------------------------------------

// No reaper running: Stop() collects the child itself and still updates
// the bookkeeping through HandleExit.
TEST(SupervisionStopTest, StopWithoutReaper) {
  Manager m;
  ASSERT_TRUE(m->Add(SleepConfig("sleeper")));
  ASSERT_TRUE(m->Start("sleeper"));
  const auto pid = m->GetPid("sleeper");
  ASSERT_TRUE(pid.has_value());

  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_TRUE(m->Stop("sleeper"));
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 2s);

  EXPECT_FALSE(m->GetPid("sleeper").has_value());
  EXPECT_EQ(m->GetState("sleeper"), State::Stopped);
  EXPECT_FALSE(Alive(*pid));
}

// Regression: with PID 1's reaper thread collecting the child first, Stop()
// used to waitpid() a child that was already gone, spin until stop_timeout
// and then SIGKILL a pid that might belong to someone else by then.
TEST(SupervisionStopTest, StopWithReaperReturnsPromptly) {
  Manager m;
  ASSERT_TRUE(m->Add(SleepConfig("sleeper")));

  std::atomic<bool> stop{false};
  std::thread reaper{[&] {
    while (!stop) {
      for (const auto& e : m.supervisor.ReapZombies(10ms)) {
        m->HandleExit(e.pid, e.status);
      }
      std::this_thread::sleep_for(1ms);
    }
  }};

  ASSERT_TRUE(m->Start("sleeper"));
  const auto pid = m->GetPid("sleeper");
  ASSERT_TRUE(pid.has_value());
  ASSERT_TRUE(WaitForExec(*pid, "sleep"));

  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_TRUE(m->Stop("sleeper"));
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 2s);

  stop = true;
  reaper.join();

  EXPECT_FALSE(m->GetPid("sleeper").has_value());
  EXPECT_EQ(m->GetState("sleeper"), State::Stopped);
  EXPECT_FALSE(m.supervisor.IsTracked(*pid));
}

TEST(SupervisionStopTest, StopKillsWhatIgnoresSigterm) {
  Manager m;
  auto cfg = SleepConfig("stubborn");
  cfg.executable = "/bin/sh";
  cfg.args = {"-c", "trap '' TERM; while :; do sleep 1; done"};
  cfg.stop_timeout = 300ms;
  ASSERT_TRUE(m->Add(cfg));
  ASSERT_TRUE(m->Start("stubborn"));
  const auto pid = m->GetPid("stubborn");
  ASSERT_TRUE(pid);
  std::this_thread::sleep_for(200ms);  // let the trap be set
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_TRUE(m->Stop("stubborn"));
  EXPECT_GE(std::chrono::steady_clock::now() - t0, 250ms);
  // Regression: the SIGKILL path returned before the child was collected,
  // leaving it Stopping (and a zombie) without a reaper.
  EXPECT_FALSE(m->GetPid("stubborn").has_value());
  EXPECT_EQ(m->GetState("stubborn"), State::Stopped);
  EXPECT_FALSE(Alive(*pid));
}

TEST(SupervisionStopTest, StoppingSomethingNotRunningIsFine) {
  Manager m;
  ASSERT_TRUE(m->Add(SleepConfig("x")));
  EXPECT_TRUE(m->Stop("x"));
  EXPECT_FALSE(m->Stop("unknown"));  // not registered
}

TEST(SupervisionStopTest, RemoveStopsAndForgets) {
  Manager m;
  ASSERT_TRUE(m->Add(SleepConfig("x")));
  ASSERT_TRUE(m->Start("x"));
  const auto pid = m->GetPid("x");
  ASSERT_TRUE(pid);
  EXPECT_TRUE(m->Remove("x"));
  EXPECT_FALSE(m->Has("x"));
  EXPECT_FALSE(Alive(*pid));
  EXPECT_FALSE(m->Remove("x"));  // gone already
}

TEST(SupervisionStopTest, DestructorStopsWhatIsStillRunning) {
  pid_t pid = -1;
  {
    Manager m;
    ASSERT_TRUE(m->Add(SleepConfig("x")));
    ASSERT_TRUE(m->Start("x"));
    pid = m->GetPid("x").value_or(-1);
    ASSERT_GT(pid, 0);
  }
  EXPECT_FALSE(Alive(pid));
}

TEST(SupervisionLifecycleTest, StartingARunningServiceKeepsItsPid) {
  Manager m;
  ASSERT_TRUE(m->Add(SleepConfig("x")));
  ASSERT_TRUE(m->Start("x"));
  const auto first = m->GetPid("x");
  ASSERT_TRUE(first);
  EXPECT_EQ(m->GetState("x"), State::Running);
  EXPECT_TRUE(m->Start("x"));
  EXPECT_EQ(m->GetPid("x"), first);  // no second copy
}

TEST(SupervisionLifecycleTest, IpcServiceGetsItsChannelOnFd3) {
  Manager m;
  std::optional<aember::utils::ipc::Channel> ours;
  m->SetChannelCallback(
      [&](const std::string& name, aember::utils::ipc::Channel channel) {
        EXPECT_EQ(name, "daemon");
        ours = std::move(channel);
      });
  auto cfg = SleepConfig("daemon");
  cfg.executable = "/bin/sh";
  cfg.args = {"-c", R"(printf '{"type":"ready"}' >&3; sleep 30)"};
  cfg.ipc = true;
  ASSERT_TRUE(m->Add(cfg));
  ASSERT_TRUE(m->Start("daemon"));
  EXPECT_EQ(m->GetState("daemon"), State::Starting);  // until ready
  ASSERT_TRUE(ours.has_value());
  const auto msg = ours->Receive(5s);
  ASSERT_TRUE(msg.has_value());
  EXPECT_EQ(aember::utils::ipc::TypeOf(*msg), "ready");
}

// ---------------------------------------------------------------------------
// Exits and restarts
// ---------------------------------------------------------------------------

// A program that can't be started is a failed run: restarted per its
// policy (it may appear later), given up after max_restarts.
TEST(SupervisionRestartTest, MissingProgramFailsAndIsRetried) {
  // Before the manager: its destructor still reports state changes.
  std::vector<State> states;
  std::mutex mutex;
  Manager m;
  auto cfg = SleepConfig("missing");
  cfg.executable = "/nonexistent/aember-test-binary";
  cfg.restart_on_failure = true;
  cfg.max_restarts = 2;
  cfg.restart_delay = 10ms;
  cfg.stable_run = 10s;
  m->SetStateChangeCallback([&](const std::string&, State, State to) {
    std::lock_guard lock{mutex};
    states.push_back(to);
  });
  ASSERT_TRUE(m->Add(cfg));
  EXPECT_FALSE(m->Start("missing"));
  for (int i = 0; i < 100; ++i) {
    {
      std::lock_guard lock{mutex};
      if (std::ranges::count(states, State::Starting) == 3 &&
          states.back() == State::Failed) {
        break;
      }
    }
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_FALSE(m->GetPid("missing").has_value());
  std::lock_guard lock{mutex};
  EXPECT_EQ(std::ranges::count(states, State::Starting), 3);  // 1 + 2
  EXPECT_EQ(std::ranges::count(states, State::Restarting), 2);
  EXPECT_EQ(states.back(), State::Failed);
}

// Found by `aember mutate`: nothing checked how the exit status is recorded.
// Without restarts the status shows in the state: exit 0 is Stopped,
// anything else Failed.
TEST(SupervisionRestartTest, ExitStatusDecidesStoppedOrFailed) {
  for (const auto& [code, expected] :
       {std::pair{0, State::Stopped}, std::pair{3, State::Failed}}) {
    Manager m;
    auto cfg = SleepConfig("exiting");  // restart_on_failure false
    cfg.executable = "/bin/sh";
    cfg.args = {"-c", "exit " + std::to_string(code)};
    ASSERT_TRUE(m->Add(cfg));
    m.RunToExit("exiting");
    EXPECT_EQ(m->GetState("exiting"), expected) << "exit " << code;
  }
}

// Any unrequested exit restarts (restart_on_failure: "on unexpected exit").
TEST(SupervisionRestartTest, EveryUnrequestedExitIsRestarted) {
  for (const int code : {0, 3}) {
    Manager m;
    auto cfg = SleepConfig("exiting");
    cfg.executable = "/bin/sh";
    cfg.args = {"-c", "sleep 0.1; exit " + std::to_string(code)};
    cfg.restart_on_failure = true;
    cfg.restart_delay = 10ms;
    ASSERT_TRUE(m->Add(cfg));
    m.RunToExit("exiting");
    EXPECT_TRUE(m.WaitForRestarts(1)) << "exit " << code;
    EXPECT_TRUE(m->GetPid("exiting").has_value()) << "a new process";
  }
}

// Found by `aember mutate`: nothing checked that a restart waits for its
// restart_delay.
TEST(SupervisionRestartTest, RestartWaitsForItsDelay) {
  Manager m;
  auto cfg = SleepConfig("delayed");
  cfg.executable = "false";
  cfg.args = {};
  cfg.restart_on_failure = true;
  cfg.restart_delay = 600ms;
  ASSERT_TRUE(m->Add(cfg));
  m.RunToExit("delayed");
  EXPECT_EQ(m->GetState("delayed"), State::Restarting);
  std::this_thread::sleep_for(300ms);
  EXPECT_EQ(m.restarts.load(), 0) << "restarted before its delay";
  EXPECT_TRUE(m.WaitForRestarts(1));
}

TEST(SupervisionRestartTest, GivesUpAfterMaxRestarts) {
  Manager m;
  auto cfg = SleepConfig("flaky");
  cfg.executable = "/bin/sh";
  cfg.args = {"-c", "exit 3"};
  cfg.restart_on_failure = true;
  cfg.max_restarts = 2;
  cfg.restart_delay = 1h;  // restarted by hand
  cfg.stable_run = 10s;
  ASSERT_TRUE(m->Add(cfg));
  for (int i = 0; i < 2; ++i) {
    m.RunToExit("flaky");
    EXPECT_EQ(m->GetState("flaky"), State::Restarting);
  }
  m.RunToExit("flaky");  // third failure in a row: over the limit
  EXPECT_EQ(m->GetState("flaky"), State::Failed);
}

// Regression: services counted every failure since boot against
// max_restarts, containers only failures in a row; a service that failed
// once a day was given up after max_restarts days. A run of stable_run now
// starts the count over, like containerd's kStableRun.
TEST(SupervisionRestartTest, StableRunResetsTheRestartCount) {
  Manager m;
  auto cfg = SleepConfig("flaky");
  cfg.executable = "/bin/sh";
  cfg.args = {"-c", "sleep 0.2; exit 3"};
  cfg.restart_on_failure = true;
  cfg.max_restarts = 1;
  cfg.restart_delay = 1h;  // restarted by hand
  cfg.stable_run = 100ms;
  ASSERT_TRUE(m->Add(cfg));
  for (int run = 0; run < 3; ++run) {
    m.RunToExit("flaky");  // ran 200 ms >= stable_run: a fresh failure
    EXPECT_EQ(m->GetState("flaky"), State::Restarting) << "run " << run;
  }
}

// A due restart happens again and again (finished threads are pruned).
TEST(SupervisionRestartTest, ScheduledRestartRuns) {
  Manager m;
  auto cfg = SleepConfig("quitter");
  cfg.executable = "/bin/sh";
  cfg.args = {"-c", "sleep 0.1; exit 1"};
  cfg.restart_on_failure = true;
  cfg.restart_delay = 50ms;
  ASSERT_TRUE(m->Add(cfg));
  std::atomic<bool> stop{false};
  std::thread reaper{[&] {
    while (!stop) {
      for (const auto& e : m.supervisor.ReapZombies(10ms)) {
        m->HandleExit(e.pid, e.status);
      }
      std::this_thread::sleep_for(1ms);
    }
  }};
  ASSERT_TRUE(m->Start("quitter"));
  EXPECT_TRUE(m.WaitForRestarts(3));
  m->StopAll();
  stop = true;
  reaper.join();
}

// Regression: a restart pending at shutdown ran on a destroyed manager (the
// manager detached the restart thread). Now the destructor stops it at once
// and the restart never happens.
TEST(SupervisionRestartTest, DestructorCancelsPendingRestart) {
  Manager m;
  auto cfg = SleepConfig("quitter");
  cfg.executable = "false";
  cfg.args = {};
  cfg.restart_on_failure = true;
  cfg.restart_delay = 30s;
  ASSERT_TRUE(m->Add(cfg));
  m.RunToExit("quitter");  // schedules the restart in 30 s
  EXPECT_EQ(m->GetState("quitter"), State::Restarting);

  const auto t0 = std::chrono::steady_clock::now();
  m.sm.reset();
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 2s);
  EXPECT_EQ(m.restarts.load(), 0);
}

// StopAll (shutdown) cancels a pending restart at once, and no new one is
// scheduled until StartAll.
TEST(SupervisionRestartTest, StopAllStopsPendingAndNewRestarts) {
  Manager m;
  auto cfg = SleepConfig("quitter");
  cfg.executable = "false";
  cfg.args = {};
  cfg.restart_on_failure = true;
  cfg.restart_delay = 50ms;
  ASSERT_TRUE(m->Add(cfg));

  m.RunToExit("quitter");  // pending
  m->StopAll();
  EXPECT_EQ(m->GetState("quitter"), State::Stopped);
  m.RunToExit("quitter");  // not scheduled at all
  std::this_thread::sleep_for(200ms);
  EXPECT_EQ(m.restarts.load(), 0);

  m->StartAll();  // enables restarts (and starts it)
  const auto pid = m->GetPid("quitter");
  ASSERT_TRUE(pid);
  int status = 0;
  ASSERT_EQ(::waitpid(*pid, &status, 0), *pid);
  ASSERT_TRUE(m->HandleExit(*pid, status));
  EXPECT_TRUE(m.WaitForRestarts(1));
}

// New with the merge: stopping a service while its restart is pending
// cancels the restart (ProcessManager's timer used to start it again).
TEST(SupervisionRestartTest, StopDuringTheRestartDelayKeepsItStopped) {
  Manager m;
  auto cfg = SleepConfig("quitter");
  cfg.executable = "false";
  cfg.args = {};
  cfg.restart_on_failure = true;
  cfg.restart_delay = 100ms;
  ASSERT_TRUE(m->Add(cfg));
  m.RunToExit("quitter");
  ASSERT_EQ(m->GetState("quitter"), State::Restarting);
  EXPECT_TRUE(m->Stop("quitter"));
  std::this_thread::sleep_for(400ms);
  EXPECT_EQ(m.restarts.load(), 0);
  EXPECT_EQ(m->GetState("quitter"), State::Stopped);
}

}  // namespace
