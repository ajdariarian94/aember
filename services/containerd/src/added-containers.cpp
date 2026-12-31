/**
 * @file added-containers.cpp
 * @brief The containers added while the device ran (added-containers.h).
 */
#include <aember-libs/utils/package/install.h>
#include <aember-services/containerd/added-containers.h>
#include <aember-services/containerd/container-parser.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <system_error>

#include <fcntl.h>
#include <unistd.h>

namespace aember::containerd {

std::expected<std::vector<std::string>, std::string> LoadAddedContainers(
    const std::string& path) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) return std::vector<std::string>{};
  const auto list = LoadBoardContainers(path);
  if (!list) return std::unexpected(list.error());
  std::vector<std::string> names;
  std::ranges::transform(
      list->containers, std::back_inserter(names), &StartGraph::Node::name);
  return names;
}

std::expected<void, std::string> SaveAddedContainers(
    const std::string& path, const std::vector<std::string>& names) {
  auto list = nlohmann::json::array();
  std::ranges::transform(
      names, std::back_inserter(list), [](const std::string& name) {
        return nlohmann::json{{"name", name}};
      });
  const auto text = nlohmann::json{{"containers", list}}.dump(2) + "\n";

  const auto tmp = path + ".tmp";
  const auto error = [&] {
    return std::unexpected(tmp + ": " + std::system_category().message(errno));
  };
  const int fd =
      ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return error();
  std::size_t done = 0;
  while (done < text.size()) {
    const auto n = ::write(fd, text.data() + done, text.size() - done);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      const auto e = error();
      ::close(fd);
      return e;
    }
    done += static_cast<std::size_t>(n);
  }
  if (::fsync(fd) != 0) {
    const auto e = error();
    ::close(fd);
    return e;
  }
  ::close(fd);
  if (std::rename(tmp.c_str(), path.c_str()) != 0) return error();
  return utils::package::SyncDirectory(
      std::filesystem::path{path}.parent_path().string());
}

}  // namespace aember::containerd
