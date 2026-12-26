/**
 * @file process-manager.cpp
 * @author Arian Ajdari
 * @brief Spawn(): posix_spawn of a service (stdout/stderr through the output
 *        relay, the ipc channel on fd 3) and its pidfd. ServiceManager
 *        supervises.
 * @version 0.4
 * @date 2026-12-27
 *
 * @copyright Copyright (c) 2025, Aember, All rights reserved.
 */

#include <aember-libs/process-manager/process-manager.h>
#include <aember-libs/utils/ipc/channel.h>
#include <aember-libs/utils/logging/logging.h>

#include <algorithm>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/syscall.h>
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

namespace {

/// environ with @p overrides set (replaced or appended), as "K=V" strings.
std::vector<std::string> Environment(
    const std::map<std::string, std::string>& overrides) {
  std::vector<std::string> env;
  for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
    const std::string_view entry{*e};
    const auto key = entry.substr(0, entry.find('='));
    if (!overrides.contains(std::string{key})) { env.emplace_back(entry); }
  }
  for (const auto& [key, value] : overrides) {
    std::string entry{key};
    entry.append("=").append(value);
    env.push_back(std::move(entry));
  }
  return env;
}

/// RAII for the posix_spawn attribute and file-action objects.
struct SpawnSetup {
  posix_spawn_file_actions_t actions{};
  posix_spawnattr_t attr{};
  SpawnSetup() {
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attr);
  }
  ~SpawnSetup() {
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
  }
  SpawnSetup(const SpawnSetup&) = delete;
  SpawnSetup& operator=(const SpawnSetup&) = delete;
};

}  // namespace

Spawned Spawn(const ProcessConfig& config, int ipc_fd) {
  SpawnSetup setup;
  // PID 1 blocks signals for its signalfd: the child starts with none
  // blocked and every handler at its default.
  sigset_t none;
  sigemptyset(&none);
  sigset_t all;
  sigfillset(&all);
  posix_spawnattr_setsigmask(&setup.attr, &none);
  posix_spawnattr_setsigdefault(&setup.attr, &all);
  posix_spawnattr_setflags(&setup.attr,
                           POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);

  // stdout/stderr through the relay (falls back to inheriting ours).
  const auto [out_read, out_write] = OutputRelay::Pipe();
  if (out_write >= 0) {
    posix_spawn_file_actions_adddup2(&setup.actions, out_write, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&setup.actions, out_write, STDERR_FILENO);
  }

  // The channel as fd 3. dup2 clears close-on-exec, but not on itself:
  // an fd that already is 3 goes through a copy first.
  int ipc_copy = -1;
  if (ipc_fd >= 0) {
    const int kFd = aember::utils::ipc::kInheritedFd;
    int from = ipc_fd;
    if (ipc_fd == kFd) {
      ipc_copy = ::fcntl(ipc_fd, F_DUPFD_CLOEXEC, kFd + 1);
      from = ipc_copy;
    }
    posix_spawn_file_actions_adddup2(&setup.actions, from, kFd);
  }

  if (!config.working_directory.empty()) {
    posix_spawn_file_actions_addchdir_np(&setup.actions,
                                         config.working_directory.c_str());
  }

  std::vector<char*> argv;
  argv.reserve(config.args.size() + 2);
  argv.push_back(const_cast<char*>(config.executable.c_str()));
  std::ranges::transform(
      config.args, std::back_inserter(argv), [](const std::string& a) {
        return const_cast<char*>(a.c_str());
      });
  argv.push_back(nullptr);

  auto env = Environment(config.environment);
  std::vector<char*> envp;
  envp.reserve(env.size() + 1);
  std::ranges::transform(
      env, std::back_inserter(envp), [](const std::string& e) {
        return const_cast<char*>(e.c_str());
      });
  envp.push_back(nullptr);

  // posix_spawn (clone with CLONE_VM|CLONE_VFORK in glibc and musl): no
  // copy of a multi-threaded PID 1's address space, nothing but exec in the
  // child, and a failed exec is reported here.
  pid_t pid = -1;
  const int err = ::posix_spawnp(&pid,
                                 config.executable.c_str(),
                                 &setup.actions,
                                 &setup.attr,
                                 argv.data(),
                                 envp.data());
  if (ipc_copy >= 0) { ::close(ipc_copy); }
  if (out_write >= 0) { ::close(out_write); }
  if (err != 0) {
    if (out_read >= 0) { ::close(out_read); }
    errno = err;
    return {};
  }
  if (out_read >= 0) { OutputRelay::Get().Add(out_read, config.name); }

  // A pidfd: signals reach this process even if its pid is reused later.
  const int pidfd =
      static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));  // NOLINT(*-vararg)
  return {pid, pidfd};
}

bool SendSignal(const Spawned& process, int signal) {
  if (process.pidfd >= 0) {
    // NOLINTNEXTLINE(*-vararg)
    return ::syscall(
               SYS_pidfd_send_signal, process.pidfd, signal, nullptr, 0) == 0;
  }
  return process.pid > 0 && ::kill(process.pid, signal) == 0;
}

}  // namespace aember::process_manager
