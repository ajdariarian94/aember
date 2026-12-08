/**
 * @file slots.cpp
 * @author Arian Ajdari
 * @brief A/B slots: transitions, the state file, partitions; a property
 *        test that runs random updates, boots and power losses.
 * @version 0.1
 * @date 2026-12-08
 *
 * @copyright Copyright (c) 2026, Aember, All rights reserved.
 */

#include <aember-libs/utils/slots/slots.h>

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#include <aember-test/property.h>

namespace {

namespace slots = aember::utils::slots;
namespace fs = std::filesystem;
using slots::SlotState;

class TempDir {
 public:
  TempDir() {
    std::string tmpl = (fs::temp_directory_path() / "slots-XXXXXX").string();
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

void WriteFile(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream{path} << text;
}

// ---------------------------------------------------------------------------
// Transitions
// ---------------------------------------------------------------------------

TEST(SlotsTest, FreshBootsA) {
  auto s = slots::Fresh("1.0");
  EXPECT_EQ(slots::ChooseBoot(s), "a");
  EXPECT_EQ(s.booted, "a");
  EXPECT_EQ(s.Info("a").state, SlotState::kGood);
  EXPECT_EQ(s.Info("b").state, SlotState::kEmpty);
}

TEST(SlotsTest, AnUpdateIsTriedThenCommitted) {
  auto s = slots::Fresh("1.0");
  slots::ChooseBoot(s);
  const auto target = slots::BeginWrite(s);
  ASSERT_TRUE(target) << target.error();
  EXPECT_EQ(*target, "b");
  EXPECT_EQ(s.Info("b").state, SlotState::kWriting);
  slots::FinishWrite(s, "b", "2.0", 3);
  EXPECT_EQ(s.Info("b").state, SlotState::kReady);
  EXPECT_EQ(s.last_event, "installed 2.0");

  // No second write while on trial.
  EXPECT_FALSE(slots::BeginWrite(s));

  EXPECT_EQ(slots::ChooseBoot(s), "b");
  EXPECT_EQ(s.trial->tries_left, 2);
  EXPECT_FALSE(slots::BeginWrite(s));  // booted b isn't committed yet
  EXPECT_TRUE(slots::Commit(s));
  EXPECT_EQ(s.primary, "b");
  EXPECT_FALSE(s.trial);
  EXPECT_EQ(s.Info("b").state, SlotState::kGood);
  EXPECT_EQ(s.last_event, "committed 2.0");
  EXPECT_FALSE(slots::Commit(s));  // nothing left to commit

  // The next update goes to a, the previous system.
  const auto next = slots::BeginWrite(s);
  ASSERT_TRUE(next);
  EXPECT_EQ(*next, "a");
}

TEST(SlotsTest, ATrialOutOfTriesRollsBack) {
  auto s = slots::Fresh("1.0");
  slots::ChooseBoot(s);
  ASSERT_TRUE(slots::BeginWrite(s));
  slots::FinishWrite(s, "b", "2.0", 2);
  EXPECT_EQ(slots::ChooseBoot(s), "b");
  EXPECT_EQ(slots::ChooseBoot(s), "b");
  // Two boots and no commit: the third boot is the old system's.
  EXPECT_EQ(slots::ChooseBoot(s), "a");
  EXPECT_FALSE(s.trial);
  EXPECT_EQ(s.primary, "a");
  EXPECT_EQ(s.Info("b").state, SlotState::kBad);
  EXPECT_EQ(s.last_event, "rolled back 2.0");
  // A new update may overwrite the bad slot.
  EXPECT_TRUE(slots::BeginWrite(s));
}

TEST(SlotsTest, ATrialThatDoesntMountRollsBackAtOnce) {
  auto s = slots::Fresh("1.0");
  slots::ChooseBoot(s);
  ASSERT_TRUE(slots::BeginWrite(s));
  slots::FinishWrite(s, "b", "2.0", 3);
  ASSERT_EQ(slots::ChooseBoot(s), "b");
  EXPECT_EQ(slots::MountFailed(s, "b"), "a");
  EXPECT_EQ(s.booted, "a");
  EXPECT_FALSE(s.trial);
  EXPECT_EQ(s.Info("b").state, SlotState::kBad);
  // The primary failing leaves nothing.
  EXPECT_EQ(slots::MountFailed(s, "a"), "");
}

TEST(SlotsTest, AnAbortedWriteLeavesTheSlotEmpty) {
  auto s = slots::Fresh("1.0");
  slots::ChooseBoot(s);
  const auto target = slots::BeginWrite(s);
  ASSERT_TRUE(target);
  slots::AbortWrite(s, *target);
  EXPECT_EQ(s.Info("b").state, SlotState::kEmpty);
  EXPECT_FALSE(s.trial);
  EXPECT_EQ(slots::ChooseBoot(s), "a");
}

TEST(SlotsTest, SwitchToPreviousOnlyToAGoodSlot) {
  auto s = slots::Fresh("1.0");
  slots::ChooseBoot(s);
  EXPECT_FALSE(slots::SwitchToPrevious(s));  // b is empty
  ASSERT_TRUE(slots::BeginWrite(s));
  slots::FinishWrite(s, "b", "2.0", 3);
  EXPECT_FALSE(slots::SwitchToPrevious(s));  // a trial is pending
  slots::ChooseBoot(s);
  ASSERT_TRUE(slots::Commit(s));
  EXPECT_TRUE(slots::SwitchToPrevious(s));
  EXPECT_EQ(s.primary, "a");
  EXPECT_EQ(slots::ChooseBoot(s), "a");
  EXPECT_EQ(s.last_event, "switched back to 1.0");
}

TEST(SlotsTest, AtLeastOneTry) {
  auto s = slots::Fresh();
  slots::ChooseBoot(s);
  ASSERT_TRUE(slots::BeginWrite(s));
  slots::FinishWrite(s, "b", "2", 0);
  EXPECT_EQ(s.trial->tries_left, 1);
  EXPECT_EQ(s.last_event, "installed 2");
  EXPECT_EQ(slots::ChooseBoot(s), "b");
}

// ---------------------------------------------------------------------------
// JSON and the file
// ---------------------------------------------------------------------------

TEST(SlotsJsonTest, RoundTrip) {
  auto s = slots::Fresh("1.0");
  slots::ChooseBoot(s);
  ASSERT_TRUE(slots::BeginWrite(s));
  slots::FinishWrite(s, "b", "2.0", 3);
  const auto back = slots::FromJson(slots::ToJson(s));
  ASSERT_TRUE(back) << back.error();
  EXPECT_EQ(slots::ToJson(*back), slots::ToJson(s));
}

TEST(SlotsJsonTest, RejectsNonsense) {
  const auto bad = [](const char* text) {
    return !slots::FromJson(nlohmann::json::parse(text));
  };
  EXPECT_TRUE(bad("[]"));
  EXPECT_TRUE(bad(R"({"primary":"c"})"));
  EXPECT_TRUE(bad(R"({"primary":1})"));
  EXPECT_TRUE(bad(R"({"primary":"a","booted":"x"})"));
  EXPECT_TRUE(bad(R"({"primary":"a","trial":{"slot":"a","tries_left":1}})"));
  EXPECT_TRUE(bad(R"({"primary":"a","trial":{"slot":"b","tries_left":-1}})"));
  EXPECT_TRUE(bad(R"({"primary":"a","trial":{"slot":"b"}})"));
  EXPECT_TRUE(bad(R"({"primary":"a","slots":{"c":{"state":"good"}}})"));
  EXPECT_TRUE(bad(R"({"primary":"a","slots":{"a":{"state":"great"}}})"));
  EXPECT_TRUE(bad(R"({"primary":"a","slots":{"a":{}}})"));
  EXPECT_FALSE(bad(R"({"primary":"b"})"));
  EXPECT_FALSE(bad(R"({"primary":"a","trial":null,"slots":{}})"));
}

TEST(SlotsFileTest, SaveAndLoad) {
  TempDir tmp;
  const auto path = tmp.path() + "/data/aember-slots/slots.json";
  auto missing = slots::Load(path);
  ASSERT_TRUE(missing);
  EXPECT_FALSE(missing->has_value());

  auto s = slots::Fresh("1.0");
  slots::ChooseBoot(s);
  ASSERT_TRUE(slots::Save(path, s));  // creates the directory
  const auto loaded = slots::Load(path);
  ASSERT_TRUE(loaded && loaded->has_value());
  EXPECT_EQ(slots::ToJson(**loaded), slots::ToJson(s));
  EXPECT_FALSE(fs::exists(path + ".tmp"));

  WriteFile(path, "{broken");
  EXPECT_FALSE(slots::Load(path));
  WriteFile(path, R"({"primary":"z"})");
  EXPECT_FALSE(slots::Load(path));
}

TEST(SlotsPartitionTest, FoundByGptName) {
  TempDir tmp;
  const auto sys = tmp.path() + "/sys";
  WriteFile(sys + "/vda/uevent",
            "MAJOR=253\nMINOR=0\nDEVNAME=vda\nDEVTYPE=disk\n");
  WriteFile(sys + "/vda1/uevent",
            "MAJOR=253\nMINOR=1\nDEVNAME=vda1\nDEVTYPE=partition\nPARTN=1\n"
            "PARTNAME=aember-a\n");
  WriteFile(sys + "/vda2/uevent",
            "DEVNAME=vda2\nDEVTYPE=partition\nPARTN=2\nPARTNAME=aember-b\n");
  WriteFile(sys + "/vda3/uevent",
            "DEVNAME=vda3\nDEVTYPE=partition\nPARTN=3\nPARTNAME=aember-data\n");
  EXPECT_EQ(slots::FindPartition("aember-b", sys, "/dev"), "/dev/vda2");
  EXPECT_EQ(slots::FindPartition("aember-data", sys, "/dev"), "/dev/vda3");
  EXPECT_EQ(slots::FindPartition("aember", sys, "/dev"), "");
  EXPECT_EQ(slots::FindPartition("aember-a", tmp.path() + "/none", "/dev"), "");
}

TEST(SlotsCmdlineTest, Flag) {
  TempDir tmp;
  const auto path = tmp.path() + "/cmdline";
  WriteFile(path, "console=ttyS0 aember.ab quiet\n");
  EXPECT_TRUE(slots::AbEnabled(path));
  WriteFile(path, "console=ttyS0 aember.ab=1\n");
  EXPECT_TRUE(slots::AbEnabled(path));
  WriteFile(path, "root=/dev/vda1 aember.abc aember.ab=0\n");
  EXPECT_FALSE(slots::AbEnabled(path));
  EXPECT_FALSE(slots::AbEnabled(tmp.path() + "/missing"));
}

// ---------------------------------------------------------------------------
// Property: a device through random updates, boots and power losses
// ---------------------------------------------------------------------------

/// What's really on a slot: a version (healthy or not), garbage, nothing.
struct Content {
  std::string version;  ///< "" = garbage or empty
  bool healthy{false};
};

TEST(SlotsProperty, TheDeviceAlwaysHasAWorkingSystemToFallBackTo) {
  aember::test::ForAll(400, [](aember::test::Gen& g) {
    // The disk: what the slots hold and the saved state. A power loss
    // throws away whatever wasn't saved (every transition is followed by
    // Save, which is atomic), and interrupts a write half way.
    std::map<std::string, Content> disk{{"a", {"v0", true}}, {"b", {}}};
    slots::State saved = slots::Fresh("v0");
    std::map<std::string, bool> healthy{{"v0", true}};
    int next_version = 1;
    const int max_tries = g.Int(1, 3);

    const auto check = [&](const slots::State& s) {
      // The primary is good and really holds a healthy, committed system.
      ASSERT_EQ(s.Info(s.primary).state, SlotState::kGood);
      ASSERT_TRUE(disk[s.primary].healthy) << "primary " << s.primary;
      ASSERT_EQ(disk[s.primary].version, s.Info(s.primary).version);
      if (s.trial) {
        ASSERT_NE(s.trial->slot, s.primary);
        ASSERT_EQ(s.Info(s.trial->slot).state, SlotState::kReady);
        // A trial slot holds exactly what was verified and recorded.
        ASSERT_EQ(disk[s.trial->slot].version, s.Info(s.trial->slot).version);
        ASSERT_GE(s.trial->tries_left, 0);
      }
    };

    for (int step = 0; step < 60; ++step) {
      // Boot: the initramfs decides and saves before mounting.
      slots::State s = saved;
      const auto slot = slots::ChooseBoot(s);
      saved = s;
      check(saved);
      ASSERT_TRUE(slot == saved.primary ||
                  (saved.trial && slot == saved.trial->slot));
      const auto& booted = disk[slot];
      ASSERT_FALSE(booted.version.empty()) << "booted garbage in " << slot;
      if (!booted.healthy) {
        continue;  // it hangs or fails; the watchdog/health check reboots
      }
      // Up and healthy. Maybe the power goes before the commit.
      if (g.Chance(0.2)) continue;
      if (slots::State c = saved; slots::Commit(c)) {
        saved = c;
        check(saved);
      }
      // Maybe an update, maybe a switch back, maybe nothing.
      const int action = g.Int(0, 9);
      if (action < 6) {
        slots::State w = saved;
        const auto target = slots::BeginWrite(w);
        if (!target) continue;
        saved = w;  // "writing" saved before the first byte
        disk[*target] = Content{};
        check(saved);
        if (g.Chance(0.25)) continue;  // power loss mid-write: garbage
        const auto version = "v" + std::to_string(next_version++);
        const bool ok = g.Chance(0.6);
        healthy[version] = ok;
        disk[*target] = Content{version, ok};
        if (g.Chance(0.1)) continue;  // power loss before the state update
        slots::State f = saved;
        slots::FinishWrite(f, *target, version, max_tries);
        saved = f;
        check(saved);
      } else if (action == 6) {
        slots::State p = saved;
        if (slots::SwitchToPrevious(p)) {
          saved = p;
          check(saved);
        }
      }
    }
  });
}

}  // namespace
