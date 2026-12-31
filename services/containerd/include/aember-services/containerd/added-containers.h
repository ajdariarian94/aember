/**
 * @file added-containers.h
 * @brief The containers added to this device while it ran (control.h "add"),
 *        next to the board's own list.
 *
 *   /var/lib/aember/containers.json   {"containers": [{"name": "web"}]}
 *
 * /etc/aember/containers.json is part of the system image: a system update
 * replaces it. This list is on the data partition and stays. Only names: an
 * added container has no dependencies, and the board alone decides about
 * unsigned packages and bridges. The order of the steps against a power
 * loss: spec/tla/AddedContainers.tla.
 */
#pragma once

#include <expected>
#include <string>
#include <vector>

namespace aember::containerd {

/// The names in @p path; none if there is no such file. A file that can't
/// be read as a list is an error.
std::expected<std::vector<std::string>, std::string> LoadAddedContainers(
    const std::string& path);

/// Replace the list: written next to it, synced, renamed.
std::expected<void, std::string> SaveAddedContainers(
    const std::string& path, const std::vector<std::string>& names);

}  // namespace aember::containerd
