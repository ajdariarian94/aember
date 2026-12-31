/**
 * @file containerd.cpp
 * @author Arian Ajdari
 * @brief The containerd daemon end to end (RunContainerd in a forked child
 *        with a channel on fd 3): readiness, bridges (root, private network
 *        namespace), a container that can't start being retried and
 *        reported, signals and control messages.
 * @version 0.1
 * @date 2026-11-19
 *
 * @copyright Copyright (c) 2025, Aember, All rights reserved.
 */

#include <aember-libs/utils/ipc/channel.h>
#include <aember-libs/utils/package/writer.h>
#include <aember-services/containerd/containerd.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "../../../tests-common/daemon-runner.h"

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using aember_test::DaemonRunner;

std::string ReadFile(const fs::path& path) {
  std::ifstream file{path};
  std::stringstream ss;
  ss << file.rdbuf();
  return ss.str();
}

class ContainerdDaemonTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string tmpl =
        (fs::temp_directory_path() / "containerd-test-XXXXXX").string();
    ASSERT_NE(::mkdtemp(tmpl.data()), nullptr);
    dir_ = tmpl;
    options_.containers_json = (dir_ / "containers.json").string();
    options_.log_file = (dir_ / "containerd.log").string();
    options_.packages_root = (dir_ / "lib").string();
    options_.added_json = (dir_ / "lib" / "containers.json").string();
    options_.disabled_json = (dir_ / "lib" / "disabled.json").string();
    options_.inbox = (dir_ / "lib" / "packages").string();
    options_.keys_dir = (dir_ / "keys").string();
    options_.control_socket.clear();
  }
  void TearDown() override {
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }

  void Config(const nlohmann::json& config) {
    std::ofstream{options_.containers_json} << config.dump();
  }
  std::string Log() const { return ReadFile(options_.log_file); }

  DaemonRunner Run() {
    const auto options = options_;
    return DaemonRunner{
        [options] { return aember::containerd::RunContainerd(options); }};
  }

  fs::path dir_;
  aember::containerd::ContainerdOptions options_;
};

TEST_F(ContainerdDaemonTest, NoContainersReadyThenStopsOnSigterm) {
  Config({{"containers", nlohmann::json::array()}});
  auto ctrd = Run();
  ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
  EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
  EXPECT_NE(Log().find("containerd ready (0 container(s))"), std::string::npos);
}

TEST_F(ContainerdDaemonTest, MissingConfigStillReportsReady) {
  auto ctrd = Run();  // no containers.json: nothing to run, but up
  ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
  EXPECT_EQ(ctrd.Stop(SIGINT, 15s), std::optional<int>{0});
}

TEST_F(ContainerdDaemonTest, SighupAndConsoleMessagesDontStopIt) {
  Config({{"containers", nlohmann::json::array()}});
  auto ctrd = Run();
  ASSERT_TRUE(ctrd.Expect("ready", 10s));
  ASSERT_TRUE(ctrd.Channel().Send(aember::utils::ipc::Console(false)));
  ::kill(ctrd.Pid(), SIGHUP);
  EXPECT_FALSE(ctrd.Wait(500ms)) << "containerd exited on SIGHUP";
  EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
}

TEST_F(ContainerdDaemonTest, ContainerThatCannotStartIsRetriedAndReported) {
  // Installed (its directory), but its image is missing: the start fails.
  fs::create_directories(dir_ / "lib" / "broken");
  std::ofstream{dir_ / "lib" / "broken" / "config.json"} << nlohmann::json{
      {"name", "broken"},
      {"command", {"/bin/true"}},
      {"restart_policy", "always"},
      {"max_restart_attempts", 2},
      {"restart_delay", 1}}.dump();
  Config({{"containers", nlohmann::json::array({{{"name", "broken"}}})}});
  auto ctrd = Run();
  ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
  // The failed start shows up as the container's state, then the retries.
  const auto event = ctrd.Expect("event", 10s);
  ASSERT_TRUE(event) << Log();
  EXPECT_EQ((*event)["data"].value("name", ""), "broken");
  std::this_thread::sleep_for(2500ms);
  EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
  EXPECT_NE(Log().find("containerd ready (1 container(s))"), std::string::npos);
  EXPECT_NE(Log().find("restart 2/2"), std::string::npos) << Log();
}

TEST_F(ContainerdDaemonTest, NotInstalledOrSkippedIsReportedTheRestGoesOn) {
  Config({{"containers",
           nlohmann::json::array({{{"name", "missing"}},
                                  {{"name", "x"}, {"dependencies", {"y"}}},
                                  {{"name", "y"}, {"dependencies", {"x"}}}})}});
  auto ctrd = Run();
  // Reported before ready (nothing of it can start).
  const auto event = ctrd.Expect("event", 10s);
  ASSERT_TRUE(event) << Log();
  EXPECT_EQ((*event)["data"].value("name", ""), "missing");
  EXPECT_EQ((*event)["data"].value("state", ""), "failed");
  ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
  EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
  EXPECT_NE(Log().find("container 'x' not started"), std::string::npos)
      << Log();
}

namespace pkg = aember::utils::package;

void WritePackage(const fs::path& path, const std::string& name,
                  const std::optional<pkg::KeyPair>& key,
                  const std::string& lxc_extra = "") {
  fs::create_directories(path.parent_path());
  const auto bytes = pkg::Seal(
      *pkg::Compress(pkg::MakeTar(
          nlohmann::json{{"name", name}, {"command", {"/app"}}}.dump(),
          "lxc.uts.name = " + name + "\n" + lxc_extra,
          "IMAGE")),
      key);
  std::ofstream{path, std::ios::binary}.write(
      reinterpret_cast<const char*>(bytes.data()),
      static_cast<std::streamsize>(bytes.size()));
}

TEST_F(ContainerdDaemonTest, PackagesAreInstalledFromTheInbox) {
  std::array<std::uint8_t, 32> seed{};
  seed.fill(3);
  const auto key = pkg::KeyPairFromSeed(seed);
  fs::create_directories(dir_ / "keys");
  std::ofstream{dir_ / "keys" / "board.pub"}
      << pkg::PublicKeyText(key.public_key);
  const auto inbox = dir_ / "lib" / "packages";
  WritePackage(inbox / "good.aember", "good", key);
  WritePackage(inbox / "unsigned.aember", "unsigned", std::nullopt);
  WritePackage(inbox / "wrong.aember", "other", key);  // config names "other"
  Config({{"containers", nlohmann::json::array()}});   // signed only

  auto ctrd = Run();
  ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
  EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
  EXPECT_TRUE(fs::exists(dir_ / "lib" / "good" / "image.squashfs")) << Log();
  EXPECT_FALSE(fs::exists(inbox / "good.aember"));
  EXPECT_NE(Log().find("installed good (signed by board"), std::string::npos)
      << Log();
  // Refused, kept aside so they aren't tried on every start.
  EXPECT_FALSE(fs::exists(dir_ / "lib" / "unsigned"));
  EXPECT_TRUE(fs::exists(inbox / "unsigned.aember.rejected"));
  EXPECT_TRUE(fs::exists(inbox / "wrong.aember.rejected"));
}

TEST_F(ContainerdDaemonTest, UnsignedPackagesOnlyWhenTheBoardAllowsThem) {
  WritePackage(dir_ / "lib" / "packages" / "dev.aember", "dev", std::nullopt);
  Config({{"allow_unsigned", true}, {"containers", nlohmann::json::array()}});
  auto ctrd = Run();
  ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
  EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
  EXPECT_TRUE(fs::exists(dir_ / "lib" / "dev" / "package.json")) << Log();
  EXPECT_NE(Log().find("installed dev (unsigned"), std::string::npos) << Log();
}

// lxc.hook.* runs on the host as root: only a signed package may use it.
TEST_F(ContainerdDaemonTest, HostHooksOnlyFromSignedPackages) {
  std::array<std::uint8_t, 32> seed{};
  seed.fill(4);
  const auto key = pkg::KeyPairFromSeed(seed);
  fs::create_directories(dir_ / "keys");
  std::ofstream{dir_ / "keys" / "board.pub"}
      << pkg::PublicKeyText(key.public_key);
  const auto inbox = dir_ / "lib" / "packages";
  const std::string hook = "lxc.hook.pre-start = /bin/sh -c 'touch /pwned'\n";
  WritePackage(inbox / "hooked.aember", "hooked", std::nullopt, hook);
  WritePackage(inbox / "included.aember",
               "included",
               std::nullopt,
               "lxc.include = /etc/shadow\n");
  WritePackage(inbox / "signed.aember", "signed", key, hook);
  Config({{"allow_unsigned", true}, {"containers", nlohmann::json::array()}});

  auto ctrd = Run();
  ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
  EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
  EXPECT_FALSE(fs::exists(dir_ / "lib" / "hooked")) << Log();
  EXPECT_TRUE(fs::exists(inbox / "hooked.aember.rejected"));
  EXPECT_FALSE(fs::exists(dir_ / "lib" / "included")) << Log();
  EXPECT_NE(Log().find("lxc.hook.pre-start would run on the host"),
            std::string::npos)
      << Log();
  EXPECT_TRUE(fs::exists(dir_ / "lib" / "signed" / "package.json")) << Log();
  EXPECT_NE(Log().find("deprecated: use \"host_dirs\""), std::string::npos)
      << Log();
}

/// One request on containerd's control socket; the answer.
nlohmann::json Ask(const std::string& socket, const nlohmann::json& request) {
  const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket.c_str());
  nlohmann::json answer;
  for (int i = 0; i < 100; ++i) {  // until containerd listens
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
      const auto text = request.dump();
      std::ignore = ::send(fd, text.data(), text.size(), 0);
      std::array<char, 4096> buf{};
      const auto n = ::recv(fd, buf.data(), buf.size(), 0);
      if (n > 0) answer = nlohmann::json::parse(std::string(buf.data(), n));
      break;
    }
    std::this_thread::sleep_for(50ms);
  }
  ::close(fd);
  return answer;
}

std::string Digest(const fs::path& dir) {
  std::ifstream in{dir / "package.json"};
  return nlohmann::json::parse(in, nullptr, false).value("digest", "");
}

// The fleet agent's update: the new package into the inbox, then "install";
// a bad version: "rollback".
TEST_F(ContainerdDaemonTest, ControlSocketInstallsAndRollsBack) {
  options_.control_socket = (dir_ / "control.sock").string();
  const auto inbox = dir_ / "lib" / "packages";
  WritePackage(inbox / "app.aember", "app", std::nullopt);
  Config({{"allow_unsigned", true},
          {"containers", nlohmann::json::array({{{"name", "app"}}})}});
  auto ctrd = Run();
  ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
  const auto v1 = Digest(dir_ / "lib" / "app");
  ASSERT_FALSE(v1.empty()) << Log();

  // Version 2 (another image, so another digest).
  fs::create_directories(inbox);
  {
    const auto bytes = pkg::Seal(
        *pkg::Compress(pkg::MakeTar(
            nlohmann::json{{"name", "app"}, {"command", {"/app2"}}}.dump(),
            "lxc.uts.name = app\n",
            "IMAGE-2")),
        std::nullopt);
    std::ofstream{inbox / "app.aember", std::ios::binary}.write(
        reinterpret_cast<const char*>(bytes.data()),
        static_cast<std::streamsize>(bytes.size()));
  }
  auto a = Ask(options_.control_socket, {{"op", "install"}, {"name", "app"}});
  EXPECT_TRUE(a.value("ok", false)) << a.dump() << Log();
  const auto v2 = Digest(dir_ / "lib" / "app");
  EXPECT_NE(v2, v1);
  EXPECT_EQ(Digest(dir_ / "lib" / "app.prev"), v1);
  EXPECT_FALSE(fs::exists(inbox / "app.aember"));

  a = Ask(options_.control_socket, {{"op", "rollback"}, {"name", "app"}});
  EXPECT_TRUE(a.value("ok", false)) << a.dump() << Log();
  EXPECT_EQ(Digest(dir_ / "lib" / "app"), v1);
  EXPECT_EQ(Digest(dir_ / "lib" / "app.prev"), v2);

  // Nothing waiting: the install says why.
  a = Ask(options_.control_socket, {{"op", "install"}, {"name", "app"}});
  EXPECT_FALSE(a.value("ok", true)) << a.dump();
  EXPECT_EQ(Digest(dir_ / "lib" / "app"), v1);
  EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
}

// A container the image doesn't have: added, there after a restart, removed.
TEST_F(ContainerdDaemonTest, ControlSocketAddsAndRemovesContainers) {
  options_.control_socket = (dir_ / "control.sock").string();
  const auto lib = dir_ / "lib";
  const auto ask = [&](const char* op, const char* name) {
    return Ask(options_.control_socket, {{"op", op}, {"name", name}});
  };
  const auto list = [&] {
    return Ask(options_.control_socket, {{"op", "list"}})["containers"];
  };
  WritePackage(lib / "packages" / "own.aember", "own", std::nullopt);
  Config({{"allow_unsigned", true},
          {"containers", nlohmann::json::array({{{"name", "own"}}})}});
  {
    auto ctrd = Run();
    ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
    // Nothing waiting: refused, nothing remembered.
    EXPECT_FALSE(ask("add", "web").value("ok", true));
    EXPECT_FALSE(fs::exists(options_.added_json));

    WritePackage(lib / "packages" / "web.aember", "web", std::nullopt);
    const auto a = ask("add", "web");
    EXPECT_TRUE(a.value("ok", false)) << a.dump() << Log();
    EXPECT_TRUE(fs::exists(lib / "web" / "package.json"));
    ASSERT_EQ(list().size(), 2u);
    EXPECT_EQ(list()[0]["added"], false);
    EXPECT_EQ(list()[1]["name"], "web");
    EXPECT_EQ(list()[1]["added"], true);
    EXPECT_FALSE(ask("add", "web").value("ok", true));  // it is there
    EXPECT_FALSE(ask("add", "own").value("ok", true));
    EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
  }
  {
    auto ctrd = Run();  // a reboot
    ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
    ASSERT_EQ(list().size(), 2u) << Log();
    // The image's own container stays.
    const auto own = ask("remove", "own");
    EXPECT_NE(own.value("error", "").find("system image"), std::string::npos);
    EXPECT_TRUE(fs::exists(lib / "own" / "package.json"));

    // As after an update.
    fs::create_directories(lib / "web.prev");
    const auto a = ask("remove", "web");
    EXPECT_TRUE(a.value("ok", false)) << a.dump() << Log();
    EXPECT_EQ(list().size(), 1u);
    EXPECT_FALSE(fs::exists(lib / "web"));
    EXPECT_FALSE(fs::exists(lib / "web.prev"));
    EXPECT_TRUE(ask("remove", "web").value("ok", false));  // asked again
    // And it can come back.
    WritePackage(lib / "packages" / "web.aember", "web", std::nullopt);
    EXPECT_TRUE(ask("add", "web").value("ok", false)) << Log();
    EXPECT_TRUE(ask("remove", "web").value("ok", false)) << Log();
    EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
  }
  EXPECT_EQ(nlohmann::json::parse(ReadFile(options_.added_json))["containers"],
            nlohmann::json::array());
}

// Stopped for good: also after a restart, and through an update.
TEST_F(ContainerdDaemonTest, ADisabledContainerStaysStopped) {
  options_.control_socket = (dir_ / "control.sock").string();
  const auto lib = dir_ / "lib";
  const auto ask = [&](const char* op, const char* name) {
    return Ask(options_.control_socket, {{"op", op}, {"name", name}});
  };
  const auto state = [&](const std::string& name) -> std::string {
    const auto list = Ask(options_.control_socket, {{"op", "list"}});
    for (const auto& c : list["containers"]) {
      if (c["name"] == name) return c["state"];
    }
    return "";
  };
  WritePackage(lib / "packages" / "own.aember", "own", std::nullopt);
  Config({{"allow_unsigned", true},
          {"containers", nlohmann::json::array({{{"name", "own"}}})}});
  {
    auto ctrd = Run();
    ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
    // (It can't really start here and may be busy trying.)
    bool ok = false;
    for (int i = 0; i < 50 && !ok; ++i) {
      ok = ask("disable", "own").value("ok", false);
      if (!ok) std::this_thread::sleep_for(100ms);
    }
    ASSERT_TRUE(ok) << Log();
    EXPECT_EQ(state("own"), "disabled");
    EXPECT_FALSE(ask("start", "own").value("ok", true));
    EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
  }
  {
    auto ctrd = Run();
    ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
    EXPECT_EQ(state("own"), "disabled");
    WritePackage(lib / "packages" / "own.aember", "own", std::nullopt);
    EXPECT_TRUE(ask("install", "own").value("ok", false)) << Log();
    EXPECT_EQ(state("own"), "disabled");
    std::ignore = ask("enable", "own");
    EXPECT_NE(state("own"), "disabled");
    // Not under aember's PID 1: never signals whatever PID 1 is here.
    EXPECT_FALSE(
        Ask(options_.control_socket, {{"op", "reboot"}}).value("ok", true));
    EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
  }
  EXPECT_EQ(
      nlohmann::json::parse(ReadFile(options_.disabled_json))["containers"],
      nlohmann::json::array());
}

// The board decides about unsigned packages, not the list of added ones.
TEST_F(ContainerdDaemonTest, AddRefusesAnUnsignedPackage) {
  options_.control_socket = (dir_ / "control.sock").string();
  const auto lib = dir_ / "lib";
  fs::create_directories(lib);
  std::ofstream{options_.added_json}
      << R"({"allow_unsigned": true, "containers": []})";
  Config({{"containers", nlohmann::json::array()}});
  auto ctrd = Run();
  ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
  WritePackage(lib / "packages" / "web.aember", "web", std::nullopt);
  const auto a = Ask(options_.control_socket, {{"op", "add"}, {"name", "web"}});
  EXPECT_FALSE(a.value("ok", true)) << a.dump();
  EXPECT_FALSE(fs::exists(lib / "web"));
  EXPECT_FALSE(fs::exists(lib / "packages" / "web.aember"));
  EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
}

TEST_F(ContainerdDaemonTest, ABrokenListOfAddedContainersIsKeptAside) {
  fs::create_directories(dir_ / "lib");
  std::ofstream{options_.added_json} << "{";
  Config({{"containers", nlohmann::json::array()}});
  auto ctrd = Run();
  ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
  EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
  EXPECT_TRUE(fs::exists(options_.added_json + ".broken")) << Log();
}

TEST_F(ContainerdDaemonTest, BridgesAreCreatedAndAddressed) {
  if (::geteuid() != 0)
    GTEST_SKIP() << "needs root (private network namespace)";
  Config({{"bridges",
           nlohmann::json::array(
               {{{"name", "aemtest0"}, {"address", "10.123.45.1/24"}}})},
          {"containers", nlohmann::json::array()}});
  auto ctrd = Run();
  ASSERT_TRUE(ctrd.Expect("ready", 10s)) << Log();
  // The daemon's network namespace, seen through its /proc entry.
  const auto proc = fs::path{"/proc"} / std::to_string(ctrd.Pid()) / "net";
  EXPECT_NE(ReadFile(proc / "dev").find("aemtest0"), std::string::npos);
  EXPECT_NE(ReadFile(proc / "fib_trie").find("10.123.45.1"), std::string::npos);
  EXPECT_EQ(ctrd.Stop(SIGTERM, 15s), std::optional<int>{0});
}

TEST(EnsureBridgesTest, UnreadableConfigCreatesNothing) {
  EXPECT_EQ(aember::containerd::EnsureBridges("/nonexistent/containers.json"),
            0);
}

}  // namespace
