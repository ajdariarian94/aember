/**
 * @file slots.cpp
 * @author Arian Ajdari
 * @brief A/B system slots (see slots.h).
 * @version 0.1
 * @date 2026-12-08
 *
 * @copyright Copyright (c) 2026, Aember, All rights reserved.
 */

#include <aember-libs/utils/slots/slots.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

#include <fcntl.h>
#include <unistd.h>

namespace aember::utils::slots {

namespace {

constexpr std::array<std::pair<SlotState, std::string_view>, 5> kStates{{
    {SlotState::kEmpty, "empty"},
    {SlotState::kWriting, "writing"},
    {SlotState::kReady, "ready"},
    {SlotState::kGood, "good"},
    {SlotState::kBad, "bad"},
}};

std::string Errno(const std::string& what) {
  return what + ": " + std::system_category().message(errno);
}

std::string VersionText(const State& state, std::string_view slot) {
  const auto& v = state.Info(slot).version;
  return v.empty() ? std::string{"slot "} + std::string{slot} : v;
}

}  // namespace

std::string_view ToString(SlotState state) {
  for (const auto& [s, text] : kStates) {
    if (s == state) return text;
  }
  return "empty";
}

std::optional<SlotState> SlotStateFromString(std::string_view text) {
  for (const auto& [s, t] : kStates) {
    if (t == text) return s;
  }
  return std::nullopt;
}

const SlotInfo& State::Info(std::string_view slot) const {
  static const SlotInfo kNone{};
  const auto it = slots.find(slot);
  return it == slots.end() ? kNone : it->second;
}

SlotInfo& State::Info(std::string_view slot) {
  return slots[std::string{slot}];
}

std::string_view Other(std::string_view slot) {
  return slot == kSlotA ? kSlotB : kSlotA;
}

bool ValidSlot(std::string_view slot) {
  return slot == kSlotA || slot == kSlotB;
}

std::string_view PartitionName(std::string_view slot) {
  return slot == kSlotA ? kPartitionA : kPartitionB;
}

// ---------------------------------------------------------------------------
// JSON
// ---------------------------------------------------------------------------

nlohmann::json ToJson(const State& state) {
  nlohmann::json j;
  j["primary"] = state.primary;
  j["trial"] = state.trial
                   ? nlohmann::json{{"slot", state.trial->slot},
                                    {"tries_left", state.trial->tries_left}}
                   : nlohmann::json(nullptr);
  j["booted"] = state.booted;
  auto slots = nlohmann::json::object();
  for (const auto& [name, info] : state.slots) {
    slots[name] = {{"state", ToString(info.state)}, {"version", info.version}};
  }
  j["slots"] = std::move(slots);
  j["last_event"] = state.last_event;
  return j;
}

std::expected<State, std::string> FromJson(const nlohmann::json& j) {
  if (!j.is_object()) return std::unexpected("the state is not an object");
  const auto text = [&](const char* key) -> std::optional<std::string> {
    const auto it = j.find(key);
    if (it == j.end()) return std::string{};
    if (!it->is_string()) return std::nullopt;
    return it->get<std::string>();
  };
  State s;
  const auto primary = text("primary");
  if (!primary || !ValidSlot(*primary)) {
    return std::unexpected("primary must be \"a\" or \"b\"");
  }
  s.primary = *primary;
  const auto booted = text("booted");
  if (!booted || (!booted->empty() && !ValidSlot(*booted))) {
    return std::unexpected("booted must be \"a\", \"b\" or \"\"");
  }
  s.booted = *booted;
  const auto last = text("last_event");
  if (!last) return std::unexpected("last_event must be a string");
  s.last_event = *last;

  if (const auto it = j.find("trial"); it != j.end() && !it->is_null()) {
    if (!it->is_object()) return std::unexpected("trial must be an object");
    const auto slot = it->find("slot");
    const auto tries = it->find("tries_left");
    if (slot == it->end() || !slot->is_string() ||
        !ValidSlot(slot->get<std::string>())) {
      return std::unexpected("trial.slot must be \"a\" or \"b\"");
    }
    if (tries == it->end() || !tries->is_number_integer() ||
        tries->get<long long>() < 0 || tries->get<long long>() > 1000) {
      return std::unexpected("trial.tries_left must be 0..1000");
    }
    s.trial = Trial{slot->get<std::string>(), tries->get<int>()};
    if (s.trial->slot == s.primary) {
      return std::unexpected("the trial can't be the primary slot");
    }
  }
  if (const auto it = j.find("slots"); it != j.end()) {
    if (!it->is_object()) return std::unexpected("slots must be an object");
    for (const auto& [name, info] : it->items()) {
      if (!ValidSlot(name))
        return std::unexpected("unknown slot '" + name + "'");
      if (!info.is_object()) return std::unexpected("slot entries are objects");
      SlotInfo si;
      const auto st = info.find("state");
      if (st == info.end() || !st->is_string()) {
        return std::unexpected("slot " + name + " has no state");
      }
      const auto parsed = SlotStateFromString(st->get<std::string>());
      if (!parsed) {
        return std::unexpected("slot " + name + ": unknown state '" +
                               st->get<std::string>() + "'");
      }
      si.state = *parsed;
      if (const auto v = info.find("version"); v != info.end()) {
        if (!v->is_string()) return std::unexpected("versions are strings");
        si.version = v->get<std::string>();
      }
      s.slots[name] = std::move(si);
    }
  }
  return s;
}

State Fresh(std::string version) {
  State s;
  s.primary = std::string{kSlotA};
  s.Info(kSlotA) = SlotInfo{SlotState::kGood, std::move(version)};
  s.Info(kSlotB) = SlotInfo{SlotState::kEmpty, {}};
  return s;
}

// ---------------------------------------------------------------------------
// Transitions
// ---------------------------------------------------------------------------

std::string ChooseBoot(State& state) {
  if (state.trial) {
    if (state.trial->tries_left > 0) {
      --state.trial->tries_left;
      state.booted = state.trial->slot;
      return state.booted;
    }
    // Out of tries: the new system never proved itself.
    const auto slot = state.trial->slot;
    state.Info(slot).state = SlotState::kBad;
    state.last_event = "rolled back " + VersionText(state, slot);
    state.trial.reset();
  }
  state.booted = state.primary;
  return state.booted;
}

std::string MountFailed(State& state, std::string_view slot) {
  if (state.trial && state.trial->slot == slot) {
    state.Info(slot).state = SlotState::kBad;
    state.last_event = "rolled back " + VersionText(state, slot) +
                       " (its root file system doesn't mount)";
    state.trial.reset();
    state.booted = state.primary;
    return state.booted;
  }
  return {};
}

std::expected<std::string, std::string> BeginWrite(State& state) {
  if (state.trial) {
    return std::unexpected("slot " + state.trial->slot +
                           " is still on trial; reboot or wait for its commit");
  }
  if (state.booted != state.primary) {
    return std::unexpected("the running system (slot " + state.booted +
                           ") isn't the committed one");
  }
  const std::string slot{Other(state.booted)};
  state.Info(slot) = SlotInfo{SlotState::kWriting, {}};
  return slot;
}

void FinishWrite(State& state, std::string_view slot, std::string version,
                 int max_tries) {
  state.Info(slot) = SlotInfo{SlotState::kReady, std::move(version)};
  state.trial = Trial{std::string{slot}, std::max(1, max_tries)};
  state.last_event = "installed " + VersionText(state, slot);
}

void AbortWrite(State& state, std::string_view slot) {
  state.Info(slot) = SlotInfo{SlotState::kEmpty, {}};
}

bool Commit(State& state) {
  if (!state.trial || state.trial->slot != state.booted) return false;
  state.primary = state.booted;
  state.Info(state.booted).state = SlotState::kGood;
  state.trial.reset();
  state.last_event = "committed " + VersionText(state, state.booted);
  return true;
}

bool SwitchToPrevious(State& state) {
  if (state.trial) return false;
  const std::string other{Other(state.primary)};
  if (state.Info(other).state != SlotState::kGood) return false;
  state.primary = other;
  state.last_event = "switched back to " + VersionText(state, other);
  return true;
}

// ---------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------

std::expected<std::optional<State>, std::string> Load(const std::string& path) {
  std::ifstream in{path};
  if (!in) {
    if (errno == ENOENT) return std::optional<State>{};
    return std::unexpected(Errno(path));
  }
  std::stringstream text;
  text << in.rdbuf();
  const auto j = nlohmann::json::parse(text.str(), nullptr, false);
  if (j.is_discarded()) return std::unexpected(path + ": not JSON");
  auto state = FromJson(j);
  if (!state) return std::unexpected(path + ": " + state.error());
  return std::optional<State>{std::move(*state)};
}

std::expected<void, std::string> Save(const std::string& path,
                                      const State& state) {
  const std::filesystem::path p{path};
  const auto dir = p.parent_path();
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) return std::unexpected(dir.string() + ": " + ec.message());

  const auto tmp = path + ".tmp";
  const auto text = ToJson(state).dump(2) + "\n";
  const int fd =
      ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return std::unexpected(Errno(tmp));
  std::size_t done = 0;
  while (done < text.size()) {
    const auto n = ::write(fd, text.data() + done, text.size() - done);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      const auto e = Errno(tmp);
      ::close(fd);
      return std::unexpected(e);
    }
    done += static_cast<std::size_t>(n);
  }
  if (::fsync(fd) != 0) {
    const auto e = Errno(tmp);
    ::close(fd);
    return std::unexpected(e);
  }
  ::close(fd);
  if (::rename(tmp.c_str(), path.c_str()) != 0)
    return std::unexpected(Errno(path));
  const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd < 0) return std::unexpected(Errno(dir.string()));
  const int rc = ::fsync(dfd);
  ::close(dfd);
  if (rc != 0) return std::unexpected(Errno(dir.string()));
  return {};
}

std::string FindPartition(std::string_view name, const std::string& sys_block,
                          const std::string& dev_dir) {
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator{sys_block, ec}) {
    std::ifstream uevent{entry.path() / "uevent"};
    std::string line;
    while (std::getline(uevent, line)) {
      if (line.starts_with("PARTNAME=") && line.substr(9) == name) {
        return dev_dir + "/" + entry.path().filename().string();
      }
    }
  }
  return {};
}

bool AbEnabled(const std::string& cmdline_path) {
  std::ifstream in{cmdline_path};
  std::string token;
  while (in >> token) {
    if (token == kCmdlineFlag || token == std::string{kCmdlineFlag} + "=1") {
      return true;
    }
  }
  return false;
}

}  // namespace aember::utils::slots
