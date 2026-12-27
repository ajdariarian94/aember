/**
 * @file control-socket.cpp
 * @author Arian Ajdari
 * @brief Control socket tests: one JSON request, one JSON answer per
 *        connection (the paths the mutation run showed untested).
 * @version 0.1
 * @date 2026-12-27
 *
 * @copyright Copyright (c) 2026, Aember, All rights reserved.
 */

#include <aember-libs/utils/ipc/control-socket.h>

#include <gtest/gtest.h>

#include <cerrno>
#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <tuple>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

namespace ipc = aember::utils::ipc;
using nlohmann::json;
using namespace std::chrono_literals;

class ControlSocketTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() /
           ("aember-ctl-" + std::to_string(::getpid()));
    path_ = (dir_ / "ctl.sock").string();
  }
  void TearDown() override {
    if (fd_ >= 0) ::close(fd_);
    std::filesystem::remove_all(dir_);
  }
  int Open() {
    fd_ = ipc::OpenControlSocket(path_);
    return fd_;
  }

  std::filesystem::path dir_;
  std::string path_;
  int fd_{-1};
};

int Connect(const std::string& path) {
  const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  path.copy(addr.sun_path, sizeof(addr.sun_path) - 1);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

// Wait until a client is pending, then serve it (the socket is non-blocking).
bool ServeOne(int fd,
              const std::function<std::string(std::string_view)>& answer) {
  for (int i = 0; i < 300; ++i) {
    if (ipc::ServeControlConnection(fd, answer)) return true;
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

TEST_F(ControlSocketTest, RequestAndAnswer) {
  ASSERT_GE(Open(), 0);
  EXPECT_EQ(
      std::filesystem::status(dir_).permissions() & std::filesystem::perms::all,
      std::filesystem::perms::owner_all);
  std::string seen;
  std::thread server([&] {
    EXPECT_TRUE(ServeOne(fd_, [&](std::string_view request) {
      seen = request;
      return json{{"ok", true}, {"n", 7}}.dump();
    }));
  });
  const auto answer = ipc::ControlRequest(path_, json{{"cmd", "list"}});
  server.join();
  ASSERT_TRUE(answer.has_value()) << answer.error();
  EXPECT_EQ((*answer)["n"], 7);
  EXPECT_EQ(json::parse(seen), (json{{"cmd", "list"}}));
}

TEST_F(ControlSocketTest, PathsTooLongForAUnixSocketAreRefused) {
  const std::string path(sizeof(sockaddr_un::sun_path), 'x');
  EXPECT_EQ(ipc::OpenControlSocket("/tmp/" + path), -ENAMETOOLONG);
  const auto answer = ipc::ControlRequest("/tmp/" + path, json::object());
  ASSERT_FALSE(answer.has_value());
  EXPECT_NE(answer.error().find("path too long"), std::string::npos);
}

TEST_F(ControlSocketTest, NobodyListeningNamesThePath) {
  const auto answer = ipc::ControlRequest(path_, json::object(), 500ms);
  ASSERT_FALSE(answer.has_value());
  EXPECT_NE(answer.error().find(path_), std::string::npos) << answer.error();
}

TEST_F(ControlSocketTest, AStaleSocketFileIsReplaced) {
  ASSERT_GE(Open(), 0);
  ::close(fd_);
  fd_ = -1;
  ASSERT_TRUE(std::filesystem::exists(path_));
  EXPECT_GE(Open(), 0);
}

TEST_F(ControlSocketTest, NothingToAcceptIsFalse) {
  ASSERT_GE(Open(), 0);
  EXPECT_FALSE(ipc::ServeControlConnection(
      fd_, [](std::string_view) { return std::string{"{}"}; }));
  EXPECT_FALSE(ipc::ServeControlConnection(
      -1, [](std::string_view) { return std::string{"{}"}; }));
}

TEST_F(ControlSocketTest, ASilentClientGetsNoRequest) {
  ASSERT_GE(Open(), 0);
  const int client = Connect(path_);
  ASSERT_GE(client, 0);
  ::shutdown(client, SHUT_WR);  // says nothing
  bool called = false;
  EXPECT_TRUE(ServeOne(fd_, [&](std::string_view) {
    called = true;
    return std::string{"{}"};
  }));
  EXPECT_FALSE(called);
  char buf[256]{};
  const auto n = ::recv(client, buf, sizeof(buf), 0);
  ::close(client);
  ASSERT_GT(n, 0);
  const auto answer = json::parse(std::string{buf, static_cast<size_t>(n)});
  EXPECT_EQ(answer["ok"], false);
  EXPECT_EQ(answer["error"], "no request");
}

TEST_F(ControlSocketTest, AServerThatClosesGivesNoAnswer) {
  ASSERT_GE(Open(), 0);
  std::thread server([&] {
    for (int i = 0; i < 300; ++i) {
      const int c = ::accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC);
      if (c >= 0) {
        char buf[256];
        std::ignore = ::recv(c, buf, sizeof(buf), 0);
        ::close(c);  // no answer
        return;
      }
      std::this_thread::sleep_for(10ms);
    }
  });
  const auto answer = ipc::ControlRequest(path_, json::object(), 3s);
  server.join();
  ASSERT_FALSE(answer.has_value());
  EXPECT_EQ(answer.error(), "no answer");
}

TEST_F(ControlSocketTest, AnAnswerThatIsntJsonIsAnError) {
  ASSERT_GE(Open(), 0);
  std::thread server([&] {
    EXPECT_TRUE(
        ServeOne(fd_, [](std::string_view) { return std::string{"oops"}; }));
  });
  const auto answer = ipc::ControlRequest(path_, json::object());
  server.join();
  ASSERT_FALSE(answer.has_value());
  EXPECT_EQ(answer.error(), "the answer is not JSON");
}

}  // namespace
