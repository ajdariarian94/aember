/**
 * @file slots.h
 * @author Arian Ajdari
 * @brief A/B system slots (doc/system-updates.md): which root file system
 *        the initramfs boots, trial boots of a new system and rollback.
 * @version 0.1
 * @date 2026-12-08
 *
 * @copyright Copyright (c) 2026, Aember, All rights reserved.
 *
 * A device with A/B slots has three GPT partitions, found by their names
 * (not by a file system label, which a half-written slot doesn't have):
 *
 *   aember-a, aember-b   one root file system each (the "slots")
 *   aember-data          everything that outlives a system update,
 *                        mounted at /var/lib; it holds the state below
 *
 * The state is one small JSON file, replaced atomically (written to a temp
 * file, synced, renamed, directory synced), so a power loss at any moment
 * leaves either the old or the new state:
 *
 *   primary   the slot that last proved itself (committed); booted unless a
 *             trial is pending
 *   trial     a freshly written slot and how many boots it may still try
 *   booted    the slot the initramfs chose this time
 *   slots     per slot: state (empty, writing, ready, good, bad) and the
 *             system version it holds
 *
 * Who changes what:
 *   initramfs   ChooseBoot() every boot, before mounting the slot
 *   aember-updated  BeginWrite() / FinishWrite() for an update, Commit()
 *               once the trial boot is healthy, SwitchToPrevious() on
 *               request
 */
#pragma once

#include <nlohmann/json.hpp>

#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace aember::utils::slots {

inline constexpr std::string_view kSlotA = "a";
inline constexpr std::string_view kSlotB = "b";
/// GPT partition names.
inline constexpr std::string_view kPartitionA = "aember-a";
inline constexpr std::string_view kPartitionB = "aember-b";
inline constexpr std::string_view kPartitionData = "aember-data";
/// Kernel command line flag: this device boots from A/B slots.
inline constexpr std::string_view kCmdlineFlag = "aember.ab";
/// The state, relative to the data partition (and so at /var/lib/<this> on
/// the running system).
inline constexpr std::string_view kStateFile = "aember-slots/slots.json";
inline constexpr int kDefaultMaxTries = 3;

enum class SlotState { kEmpty, kWriting, kReady, kGood, kBad };
std::string_view ToString(SlotState state);
std::optional<SlotState> SlotStateFromString(std::string_view text);

struct SlotInfo {
  SlotState state{SlotState::kEmpty};
  std::string version;  ///< "" when unknown
};

struct Trial {
  std::string slot;
  int tries_left{0};
};

struct State {
  std::string primary{kSlotA};
  std::optional<Trial> trial;
  std::string booted;
  std::map<std::string, SlotInfo, std::less<>> slots;
  /// What happened last, for status and the fleet: "", "installed <v>",
  /// "committed <v>", "rolled back <v>", ...
  std::string last_event;

  [[nodiscard]] const SlotInfo& Info(std::string_view slot) const;
  SlotInfo& Info(std::string_view slot);
};

/// "b" for "a" and "a" for "b".
std::string_view Other(std::string_view slot);
bool ValidSlot(std::string_view slot);
/// The GPT partition name of a slot.
std::string_view PartitionName(std::string_view slot);

nlohmann::json ToJson(const State& state);
/// Strict: unknown slots or states, a trial of the primary slot or a
/// negative count are errors (the initramfs then falls back to Fresh()).
std::expected<State, std::string> FromJson(const nlohmann::json& json);

/// A device as packed: slot a holds @p version and is good, b is empty.
State Fresh(std::string version = {});

// ---------------------------------------------------------------------------
// Transitions (pure: they only change @p state)
// ---------------------------------------------------------------------------

/// Every boot, in the initramfs: the slot to boot. A trial with tries left
/// uses one; a trial without tries left is given up (its slot becomes bad,
/// the primary boots). Sets booted.
std::string ChooseBoot(State& state);

/// The chosen slot couldn't even be mounted: if it was the trial, give the
/// trial up now and boot the primary (returned); "" if the primary itself
/// failed (nothing left to try).
std::string MountFailed(State& state, std::string_view slot);

/// The update writer starts on the slot that isn't booted. Refused while a
/// trial is pending or when the booted slot isn't the primary (the device
/// runs on a system that hasn't proved itself).
std::expected<std::string, std::string> BeginWrite(State& state);

/// The slot holds @p version now, verified: it becomes the trial with
/// @p max_tries boots.
void FinishWrite(State& state, std::string_view slot, std::string version,
                 int max_tries);

/// Writing failed: the slot is empty again (its content is garbage).
void AbortWrite(State& state, std::string_view slot);

/// The booted trial is healthy: it becomes the primary. False when there is
/// nothing to commit (booted isn't the trial).
bool Commit(State& state);

/// Boot the previous system next time: the other slot, if it is good
/// (committed before). False if there is none.
bool SwitchToPrevious(State& state);

// ---------------------------------------------------------------------------
// Files and partitions
// ---------------------------------------------------------------------------

/// Reads the state; nullopt if the file doesn't exist; an error if it
/// exists but isn't a valid state.
std::expected<std::optional<State>, std::string> Load(const std::string& path);

/// Replaces the state atomically (temp file, fsync, rename, fsync of the
/// directory, created if missing).
std::expected<void, std::string> Save(const std::string& path,
                                      const State& state);

/// The block device (e.g. "/dev/vda2") of the partition named @p name (GPT
/// PARTNAME, from /sys/class/block/<dev>/uevent); "" if none.
std::string FindPartition(std::string_view name,
                          const std::string& sys_block = "/sys/class/block",
                          const std::string& dev_dir = "/dev");

/// Whether the kernel command line in @p path has the A/B flag.
bool AbEnabled(const std::string& cmdline_path = "/proc/cmdline");

}  // namespace aember::utils::slots
