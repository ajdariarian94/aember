/**
 * @file control-socket.h
 * @author Arian Ajdari
 * @brief A service's control socket: a SOCK_SEQPACKET Unix socket, one JSON
 *        request per connection and one JSON answer (aember-containerd's
 *        and aember-updated's, and the clients that talk to them).
 * @version 0.1
 * @date 2026-12-08
 *
 * @copyright Copyright (c) 2026, Aember, All rights reserved.
 */
#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <expected>
#include <functional>
#include <string>
#include <string_view>

namespace aember::utils::ipc {

/// Largest request or answer.
inline constexpr std::size_t kControlMessageMax = std::size_t{64} * 1024;

/// Listening socket at @p path (its directory is created 0700, a stale
/// socket replaced); -errno on failure.
int OpenControlSocket(const std::string& path);

/// Accept one connection on @p listen_fd, read its request, send
/// @p answer(request). A client that says nothing within 2 s gets "no
/// request". Returns false if nothing could be accepted.
bool ServeControlConnection(
    int listen_fd, const std::function<std::string(std::string_view)>& answer);

/// Client side: send @p request to the socket at @p path, wait up to
/// @p timeout for the answer.
std::expected<nlohmann::json, std::string> ControlRequest(
    const std::string& path, const nlohmann::json& request,
    std::chrono::milliseconds timeout = std::chrono::seconds{10});

}  // namespace aember::utils::ipc
