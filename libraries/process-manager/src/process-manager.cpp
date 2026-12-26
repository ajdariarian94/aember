/**
 * @file process-manager.cpp
 * @author Arian Ajdari
 * @brief Spawn(): fork/exec of a service (stdout/stderr through the output
 *        relay, the ipc channel on fd 3). ServiceManager supervises.
 * @version 0.4
 * @date 2026-12-27
 *
 * @copyright Copyright (c) 2025, Aember, All rights reserved.
 */

#include <aember-libs/process-manager/process-manager.h>
#include <aember-libs/utils/ipc/channel.h>
#include <aember-libs/utils/logging/logging.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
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

pid_t Spawn(const ProcessConfig& config, int ipc_fd) {
  // stdout/stderr through the relay (falls back to inheriting ours).
  const auto [out_read, out_write] = OutputRelay::Pipe();
  const pid_t pid = ::fork();

  if (pid < 0) {
    if (out_read >= 0) {
      ::close(out_read);
      ::close(out_write);
    }
    return -1;
  }

  if (pid == 0) {
    // Unblock all signals in the child: PID 1 blocks them for signalfd,
    // but child processes must receive signals normally.
    sigset_t all_signals;
    sigfillset(&all_signals);
    // NOLINTNEXTLINE(concurrency-mt-unsafe): fork child: one thread
    sigprocmask(SIG_UNBLOCK, &all_signals, nullptr);

    if (out_write >= 0) {
      dup2(out_write, STDOUT_FILENO);  // dup2 clears close-on-exec
      dup2(out_write, STDERR_FILENO);
    }

    if (ipc_fd >= 0) {
      const int kFd = aember::utils::ipc::kInheritedFd;
      if (ipc_fd == kFd) {
        fcntl(kFd, F_SETFD, 0);  // keep it across exec
      } else {
        dup2(ipc_fd, kFd);  // dup2 clears close-on-exec
      }
    }

    if (!config.working_directory.empty()) {
      std::ignore = chdir(config.working_directory.c_str());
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

  if (out_read >= 0) {
    ::close(out_write);
    OutputRelay::Get().Add(out_read, config.name);
  }
  return pid;
}

}  // namespace aember::process_manager
