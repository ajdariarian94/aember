/**
 * @file updated.cpp
 * @author Arian Ajdari
 * @brief aember-updated: installs into a slot (plain files stand in for the
 *        partitions), refuses what it must, commits a healthy trial,
 *        reboots an unhealthy one, answers on its control socket.
 * @version 0.1
 * @date 2026-12-08
 *
 * @copyright Copyright (c) 2026, Aember, All rights reserved.
 */
#include <aember-libs/utils/ipc/control-socket.h>
#include <aember-libs/utils/package/writer.h>
#include <aember-services/updated/updated.h>

#include <gtest/gtest.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#include <poll.h>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;
namespace pkg = aember::utils::package;
namespace slots = aember::utils::slots;
namespace up = aember::updated;
using namespace std::chrono_literals;

class TempDir {
 public:
  TempDir() {
    std::string tmpl = (fs::temp_directory_path() / "updated-XXXXXX").string();
    path_ = ::mkdtemp(tmpl.data());
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }
  [[nodiscard]] const std::string& path() const { return path_; }

 private:
  std::string path_;
};

void WriteFile(const fs::path& path, const std::string& bytes) {
  fs::create_directories(path.parent_path());
  std::ofstream{path, std::ios::binary} << bytes;
}

std::string ReadFile(const fs::path& path) {
  std::ifstream in{path, std::ios::binary};
  std::stringstream s;
  s << in.rdbuf();
  return s.str();
}

pkg::KeyPair Key(std::uint8_t n) {
  std::array<std::uint8_t, 32> seed{};
  seed.fill(n);
  return pkg::KeyPairFromSeed(seed);
}

std::vector<std::uint8_t> Image(
    const std::string& manifest, const std::string& rootfs,
    const std::optional<pkg::KeyPair>& key,
    std::string_view context = pkg::kSystemSignatureContext) {
  const std::array<std::pair<std::string_view, std::string_view>, 2> members{
      {{pkg::kManifestFile, manifest}, {pkg::kRootfsFile, rootfs}}};
  return pkg::Seal(*pkg::Compress(pkg::MakeTar(members)), key, context);
}

std::string Manifest(const std::string& version,
                     const std::string& arch = "x64-poky-linux") {
  return nlohmann::json{{"version", version}, {"arch", arch}}.dump();
}

struct UpdatedTest : ::testing::Test {
  TempDir tmp;
  pkg::KeyPair key = Key(7);
  up::UpdatedOptions options;
  up::UpdateConfig config;
  int reboots = 0;
  std::string slot_a = tmp.path() + "/dev/slot-a";
  std::string slot_b = tmp.path() + "/dev/slot-b";

  void SetUp() override {
    options.state = tmp.path() + "/var/lib/aember-slots/slots.json";
    options.keys_dir = tmp.path() + "/etc/aember/keys";
    options.status_file = tmp.path() + "/status.json";
    options.socket = tmp.path() + "/run/control.sock";
    options.find_partition = [this](std::string_view name) -> std::string {
      if (name == "aember-a") return slot_a;
      if (name == "aember-b") return slot_b;
      return {};
    };
    options.reboot = [this] { ++reboots; };
    WriteFile(options.keys_dir + "/release.pub",
              pkg::PublicKeyText(key.public_key));
    WriteFile(slot_a, std::string(4096, 'A'));
    WriteFile(slot_b, std::string(4096, 'B'));
    auto state = slots::Fresh("1.0");
    slots::ChooseBoot(state);
    ASSERT_TRUE(slots::Save(options.state, state));
  }

  up::Updater Make() {
    return up::Updater{options, config, up::Release{"1.0", "x64-poky-linux"}};
  }

  std::string Put(const std::string& name, const std::vector<std::uint8_t>& b) {
    const auto path = tmp.path() + "/var/lib/aember/system/" + name;
    WriteFile(path, std::string(b.begin(), b.end()));
    return path;
  }

  slots::State State() {
    auto s = slots::Load(options.state);
    EXPECT_TRUE(s && s->has_value());
    return **s;
  }

  void Status(const std::string& services) {
    WriteFile(options.status_file, R"({"services":)" + services + "}");
  }
};

TEST_F(UpdatedTest, InstallsIntoTheOtherSlot) {
  auto updater = Make();
  const auto ok =
      updater.Install(Put("os", Image(Manifest("2.0"), "EXT4", key)));
  ASSERT_TRUE(ok) << ok.error();
  EXPECT_EQ(ReadFile(slot_b).substr(0, 5), "EXT4B");  // written from 0
  EXPECT_EQ(ReadFile(slot_a), std::string(4096, 'A'));
  const auto s = State();
  ASSERT_TRUE(s.trial);
  EXPECT_EQ(s.trial->slot, "b");
  EXPECT_EQ(s.trial->tries_left, config.max_tries);
  EXPECT_EQ(s.Info("b").state, slots::SlotState::kReady);
  EXPECT_EQ(s.Info("b").version, "2.0");
  // On trial now: no second install until the trial is decided.
  EXPECT_FALSE(updater.Install(Put("os3", Image(Manifest("3.0"), "X", key))));
}

TEST_F(UpdatedTest, RefusesWhatItMust) {
  auto updater = Make();
  const auto refused = [&](const std::string& name,
                           const std::vector<std::uint8_t>& bytes) {
    const auto r = updater.Install(Put(name, bytes));
    EXPECT_FALSE(r) << name;
    // Nothing on trial, slot b not left "writing".
    const auto s = State();
    EXPECT_FALSE(s.trial) << name;
    EXPECT_NE(s.Info("b").state, slots::SlotState::kWriting) << name;
    EXPECT_NE(s.Info("b").state, slots::SlotState::kReady) << name;
    return r ? std::string{} : r.error();
  };
  // Unsigned (not allowed on this board), unknown key.
  refused("unsigned", Image(Manifest("2.0"), "X", std::nullopt));
  refused("other-key", Image(Manifest("2.0"), "X", Key(9)));
  // A container package signed by the right key is no system image.
  refused("package", Image(Manifest("2.0"), "X", key, pkg::kSignatureContext));
  // Another architecture, no version.
  EXPECT_NE(
      refused("arch", Image(Manifest("2.0", "aarch64-poky-linux"), "X", key))
          .find("aarch64"),
      std::string::npos);
  refused("noversion", Image(R"({"arch":"x64-poky-linux"})", "X", key));
  // Too large for the slot.
  EXPECT_NE(refused("big", Image(Manifest("2.0"), std::string(5000, 'x'), key))
                .find("doesn't fit"),
            std::string::npos);
  // Still installable afterwards.
  EXPECT_TRUE(updater.Install(Put("good", Image(Manifest("2.0"), "OK", key))));
}

TEST_F(UpdatedTest, UnsignedOnlyWhereAllowed) {
  config.allow_unsigned = true;
  auto updater = Make();
  const auto r = updater.Install(
      Put("unsigned", Image(Manifest("2.0"), "X", std::nullopt)));
  EXPECT_TRUE(r) << r.error();
}

TEST_F(UpdatedTest, NotOnAnABDevice) {
  fs::remove(options.state);
  auto updater = Make();
  const auto r = updater.Install(Put("os", Image(Manifest("2.0"), "X", key)));
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("A/B"), std::string::npos);
  EXPECT_TRUE(updater.Status().contains("error"));
}

TEST_F(UpdatedTest, BackgroundInstallReportsProgress) {
  auto updater = Make();
  ASSERT_TRUE(
      updater.StartInstall(Put("os", Image(Manifest("2.0"), "DATA", key))));
  updater.JoinInstall();
  const auto st = updater.Status();
  EXPECT_EQ(st["install"]["state"], "done");
  EXPECT_EQ(st["install"]["written"], 4);
  EXPECT_EQ(st["install"]["total"], 4);
  EXPECT_EQ(st["running"]["version"], "1.0");
  EXPECT_EQ(st["trial"]["slot"], "b");

  // A failing one says why.
  auto other = Make();
  ASSERT_TRUE(other.StartInstall(tmp.path() + "/missing.aember-os"));
  other.JoinInstall();
  const auto failed = other.Status();
  EXPECT_EQ(failed["install"]["state"], "failed");
  EXPECT_TRUE(failed["install"].contains("error"));
}

TEST_F(UpdatedTest, AHealthyTrialIsCommitted) {
  {
    auto s = State();
    ASSERT_TRUE(slots::BeginWrite(s));
    slots::FinishWrite(s, "b", "2.0", 3);
    slots::ChooseBoot(s);  // booted b, on trial
    ASSERT_TRUE(slots::Save(options.state, s));
  }
  config.commit_after_s = 30;
  auto updater = Make();
  ASSERT_TRUE(updater.OnTrial());
  const auto t0 = std::chrono::steady_clock::now();
  Status(R"([{"name":"aember-netd","state":"starting","type":"process"}])");
  EXPECT_FALSE(updater.WatchTrial(t0));
  Status(R"([{"name":"aember-netd","state":"running","type":"process"},
             {"name":"app","state":"running","type":"container"}])");
  EXPECT_FALSE(updater.WatchTrial(t0 + 10s));  // healthy since 10 s
  // A torn read of the status file (not JSON) decides nothing: the
  // healthy time keeps counting.
  WriteFile(options.status_file, R"({"services":[{"name":"aember-ne)");
  EXPECT_FALSE(updater.WatchTrial(t0 + 20s));
  Status(R"([{"name":"aember-netd","state":"running","type":"process"}])");
  EXPECT_FALSE(updater.WatchTrial(t0 + 39s));
  EXPECT_TRUE(updater.WatchTrial(t0 + 40s));
  const auto s = State();
  EXPECT_EQ(s.primary, "b");
  EXPECT_FALSE(s.trial);
  EXPECT_EQ(s.last_event, "committed 2.0");
  EXPECT_EQ(reboots, 0);
  EXPECT_FALSE(updater.OnTrial());
}

TEST_F(UpdatedTest, AnUnhealthyTrialIsRebooted) {
  {
    auto s = State();
    ASSERT_TRUE(slots::BeginWrite(s));
    slots::FinishWrite(s, "b", "2.0", 3);
    slots::ChooseBoot(s);
    ASSERT_TRUE(slots::Save(options.state, s));
  }
  config.commit_after_s = 30;
  config.health_timeout_s = 120;
  auto updater = Make();
  const auto t0 = std::chrono::steady_clock::now();
  Status(R"([{"name":"aember-netd","state":"running","type":"process"},
             {"name":"app","state":"failed","type":"container"}])");
  EXPECT_FALSE(updater.WatchTrial(t0));
  EXPECT_FALSE(updater.WatchTrial(t0 + 119s));
  EXPECT_TRUE(updater.WatchTrial(t0 + 120s));
  EXPECT_EQ(reboots, 1);
  EXPECT_TRUE(State().trial);  // the initramfs counts the tries
}

TEST_F(UpdatedTest, RollbackOnlyToACommittedSystem) {
  auto updater = Make();
  EXPECT_FALSE(updater.Rollback());  // b is empty
  auto s = State();
  ASSERT_TRUE(slots::BeginWrite(s));
  slots::FinishWrite(s, "b", "2.0", 3);
  slots::ChooseBoot(s);
  ASSERT_TRUE(slots::Commit(s));
  ASSERT_TRUE(slots::Save(options.state, s));
  ASSERT_TRUE(updater.Rollback());
  EXPECT_EQ(State().primary, "a");
}

TEST(UpdatedHealthTest, Rules) {
  const auto j = [](const char* t) { return nlohmann::json::parse(t); };
  EXPECT_FALSE(up::Healthy(j("{}"), true));
  EXPECT_FALSE(up::Healthy(j(R"({"services":[]})"), true));
  EXPECT_TRUE(up::Healthy(
      j(R"({"services":[{"name":"n","state":"running","type":"process"}]})"),
      true));
  const auto failed_container = j(
      R"({"services":[{"name":"n","state":"running","type":"process"},
                      {"name":"c","state":"failed","type":"container"}]})");
  EXPECT_FALSE(up::Healthy(failed_container, true));
  EXPECT_TRUE(up::Healthy(failed_container, false));
  // Stopped on purpose is healthy, but only a container can be.
  const auto disabled = [&](const char* type) {
    return nlohmann::json{
        {"services",
         {{{"name", "a"}, {"type", "process"}, {"state", "running"}},
          {{"name", "b"}, {"type", type}, {"state", "disabled"}}}}};
  };
  EXPECT_TRUE(up::Healthy(disabled("container"), true));
  EXPECT_FALSE(up::Healthy(disabled("process"), true));
  EXPECT_FALSE(up::Healthy(
      j(R"({"services":[{"name":"n","state":"restarting","type":"process"}]})"),
      false));
  // Regression: value() threw on a non-string "type"/"state" (found by
  // fuzz_slots), which would have ended aember-updated's trial watch.
  EXPECT_FALSE(
      up::Healthy(j(R"({"services":[{"name":"n","state":1}]})"), true));
  // A type that isn't a string counts as a process.
  EXPECT_TRUE(
      up::Healthy(j(R"({"services":[{"state":"running","type":[]}]})"), true));
}

// Regression: ReadRelease threw on a release.json with non-string fields.
TEST(UpdatedReleaseTest, OddFieldsAreEmpty) {
  const auto dir = std::filesystem::temp_directory_path() /
                   ("release-" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  std::ofstream{dir / "release.json"} << R"({"version":1,"arch":null})";
  const auto r = up::ReadRelease((dir / "release.json").string());
  EXPECT_EQ(r.version, "");
  EXPECT_EQ(r.arch, "");
  std::filesystem::remove_all(dir);
}

TEST(UpdatedConfigTest, Parse) {
  const auto p = [](const char* t) {
    return up::ParseUpdateConfig(nlohmann::json::parse(t));
  };
  const auto c = p(R"({"slot_size_mb":256,"max_tries":2,"commit_after_s":10,
                       "health_timeout_s":60,"allow_unsigned":true})");
  ASSERT_TRUE(c) << c.error();
  EXPECT_EQ(c->max_tries, 2);
  EXPECT_EQ(c->commit_after_s, 10);
  EXPECT_TRUE(c->allow_unsigned);
  EXPECT_TRUE(c->require_containers);
  EXPECT_FALSE(p(R"({"max_tries":0})"));
  EXPECT_FALSE(p(R"({"max_tries":"3"})"));
  EXPECT_FALSE(p(R"({"allow_unsigned":1})"));
  EXPECT_FALSE(p(R"({"commit_after_s":60,"health_timeout_s":60})"));
  EXPECT_FALSE(p("[]"));
}

TEST_F(UpdatedTest, ControlSocket) {
  auto updater = Make();
  const int fd = aember::utils::ipc::OpenControlSocket(options.socket);
  ASSERT_GE(fd, 0);
  std::jthread server{[&] {
    for (int i = 0; i < 3; ++i) {
      std::array<pollfd, 1> p{{{fd, POLLIN, 0}}};
      if (::poll(p.data(), 1, 5000) <= 0) return;
      aember::utils::ipc::ServeControlConnection(fd, [&](std::string_view t) {
        return updater.Handle(nlohmann::json::parse(t)).dump();
      });
    }
  }};
  const auto status =
      aember::utils::ipc::ControlRequest(options.socket, {{"op", "status"}});
  ASSERT_TRUE(status) << status.error();
  EXPECT_TRUE((*status)["ok"]);
  EXPECT_EQ((*status)["status"]["booted"], "a");
  const auto bad = aember::utils::ipc::ControlRequest(
      options.socket, {{"op", "install"}, {"path", "relative"}});
  ASSERT_TRUE(bad);
  EXPECT_FALSE((*bad)["ok"]);
  const auto unknown =
      aember::utils::ipc::ControlRequest(options.socket, {{"op", "dance"}});
  ASSERT_TRUE(unknown);
  EXPECT_FALSE((*unknown)["ok"]);
  server.join();
  ::close(fd);
}

}  // namespace
