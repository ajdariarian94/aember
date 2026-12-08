/**
 * @file fuzz_slots.cpp
 * @brief A/B updates (doc/system-updates.md): the state file the initramfs
 *        and aember-updated read (utils/slots FromJson), aember-updated's
 *        update.json (ParseUpdateConfig), PID 1's status as its health
 *        check reads it (Healthy), and its control requests (Updater::Handle
 *        on a state file from the input; no partitions, no reboot).
 *        Properties: never crashes or throws; a state that parses survives
 *        ToJson/FromJson unchanged; after any transitions the trial is never
 *        the primary and its tries never negative; an answer is always an
 *        object with "ok".
 */
#include <aember-libs/utils/slots/slots.h>
#include <aember-services/updated/updated.h>

#include "common.h"

namespace slots = aember::utils::slots;
namespace up = aember::updated;

namespace {

void CheckState(const slots::State& s) {
  if (!slots::ValidSlot(s.primary)) fuzz::Fail("primary isn't a slot");
  if (s.trial && s.trial->slot == s.primary) fuzz::Fail("trial is primary");
  if (s.trial && s.trial->tries_left < 0) fuzz::Fail("negative tries");
  // booted may be neither primary nor trial: after SwitchToPrevious the
  // running slot stays booted until the reboot (BeginWrite refuses then).
  if (!s.booted.empty() && !slots::ValidSlot(s.booted)) {
    fuzz::Fail("booted isn't a slot");
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
  fuzz::Quiet();
  const auto text = fuzz::Text(data, size);
  const auto j = nlohmann::json::parse(text, nullptr, false);

  std::ignore = up::ParseUpdateConfig(j);
  std::ignore = up::Healthy(j, true);
  std::ignore = up::Healthy(j, false);

  if (auto state = slots::FromJson(j); state) {
    const auto again = slots::FromJson(slots::ToJson(*state));
    if (!again || slots::ToJson(*again) != slots::ToJson(*state)) {
      fuzz::Fail("state doesn't survive a round trip");
    }
    // The transitions, driven by the input's bytes.
    auto s = *state;
    for (std::size_t i = 0; i < std::min<std::size_t>(size, 32); ++i) {
      switch (data[i] % 7) {
        case 0:
          slots::ChooseBoot(s);
          break;
        case 1:
          std::ignore = slots::MountFailed(s, s.booted);
          break;
        case 2:
          if (auto t = slots::BeginWrite(s)) {
            if (data[i] & 0x80) {
              slots::AbortWrite(s, *t);
            } else {
              slots::FinishWrite(s, *t, "v", 1 + (data[i] & 3));
            }
          }
          break;
        case 3:
          std::ignore = slots::Commit(s);
          break;
        case 4:
          std::ignore = slots::SwitchToPrevious(s);
          break;
        default:
          slots::ChooseBoot(s);
          break;
      }
      CheckState(s);
    }

    // aember-updated's control requests against this state.
    static const auto state_path = fuzz::TempFile("slots.json");
    std::ignore = slots::Save(state_path, *state);
    up::UpdatedOptions options;
    options.state = state_path;
    options.keys_dir = fuzz::TempFile("no-keys");
    options.status_file = fuzz::TempFile("no-status.json");
    options.find_partition = [](std::string_view) { return std::string{}; };
    options.reboot = [] {};
    up::Updater updater{options, up::UpdateConfig{}, up::Release{"1", "x"}};
    for (const char* op : {"status", "rollback", "dance"}) {
      const auto answer = updater.Handle({{"op", op}});
      if (!answer.is_object() || !answer.contains("ok")) {
        fuzz::Fail("answer without ok");
      }
    }
  }
  // Any request: install paths that don't exist, wrong types, ...
  static const auto state_path = fuzz::TempFile("slots-2.json");
  up::UpdatedOptions options;
  options.state = state_path;
  options.find_partition = [](std::string_view) { return std::string{}; };
  options.reboot = [] {};
  up::Updater updater{options, up::UpdateConfig{}, up::Release{}};
  const auto answer = updater.Handle(j);
  if (!answer.is_object() || !answer.contains("ok")) fuzz::Fail("bad answer");
  updater.JoinInstall();
  return 0;
}
