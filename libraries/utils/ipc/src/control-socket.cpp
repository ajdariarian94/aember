/**
 * @file control-socket.cpp
 * @author Arian Ajdari
 * @brief Control sockets (see control-socket.h).
 * @version 0.1
 * @date 2026-12-08
 *
 * @copyright Copyright (c) 2026, Aember, All rights reserved.
 */
#include <aember-libs/utils/ipc/control-socket.h>

#include <cerrno>
#include <filesystem>
#include <system_error>
#include <tuple>
#include <vector>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace aember::utils::ipc {

namespace {

void SetTimeouts(int fd, std::chrono::milliseconds timeout) {
  timeval tv{};
  tv.tv_sec = static_cast<time_t>(timeout.count() / 1000);
  tv.tv_usec = static_cast<suseconds_t>((timeout.count() % 1000) * 1000);
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

}  // namespace

int OpenControlSocket(const std::string& path) {
  sockaddr_un addr{};
  if (path.size() >= sizeof(addr.sun_path)) return -ENAMETOOLONG;
  std::error_code ec;
  const auto dir = std::filesystem::path{path}.parent_path();
  std::filesystem::create_directories(dir, ec);
  ::chmod(dir.c_str(), 0700);
  ::unlink(path.c_str());
  const int fd =
      ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) return -errno;
  addr.sun_family = AF_UNIX;
  path.copy(addr.sun_path, sizeof(addr.sun_path) - 1);
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      ::listen(fd, 8) != 0) {
    const int err = errno;
    ::close(fd);
    return -err;
  }
  return fd;
}

bool ServeControlConnection(
    int listen_fd, const std::function<std::string(std::string_view)>& answer) {
  const int fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
  if (fd < 0) return false;
  // A client that connects and says nothing must not stall the service.
  SetTimeouts(fd, std::chrono::seconds{2});
  std::vector<char> buf(kControlMessageMax);
  const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
  const auto out =
      n <= 0
          ? nlohmann::json{{"ok", false}, {"error", "no request"}}.dump()
          : answer(std::string_view{buf.data(), static_cast<std::size_t>(n)});
  std::ignore = ::send(fd, out.data(), out.size(), MSG_NOSIGNAL);
  ::close(fd);
  return true;
}

std::expected<nlohmann::json, std::string> ControlRequest(
    const std::string& path, const nlohmann::json& request,
    std::chrono::milliseconds timeout) {
  sockaddr_un addr{};
  if (path.size() >= sizeof(addr.sun_path)) {
    return std::unexpected(path + ": path too long");
  }
  const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd < 0) return std::unexpected(std::system_category().message(errno));
  struct Close {
    int fd;
    ~Close() { ::close(fd); }
  } close_fd{fd};
  SetTimeouts(fd, timeout);
  addr.sun_family = AF_UNIX;
  path.copy(addr.sun_path, sizeof(addr.sun_path) - 1);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    return std::unexpected(path + ": " + std::system_category().message(errno));
  }
  const auto text = request.dump();
  if (::send(fd, text.data(), text.size(), MSG_NOSIGNAL) !=
      static_cast<ssize_t>(text.size())) {
    return std::unexpected("send: " + std::system_category().message(errno));
  }
  std::vector<char> buf(kControlMessageMax);
  const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
  if (n <= 0) {
    return std::unexpected(n == 0 ? std::string{"no answer"}
                                  : "recv: " +
                                        std::system_category().message(errno));
  }
  auto answer = nlohmann::json::parse(
      std::string_view{buf.data(), static_cast<std::size_t>(n)},
      nullptr,
      false);
  if (answer.is_discarded()) return std::unexpected("the answer is not JSON");
  return answer;
}

}  // namespace aember::utils::ipc
