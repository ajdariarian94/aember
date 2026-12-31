/**
 * @file control.cpp
 * @brief containerd's control socket (see control.h).
 */
#include <aember-libs/utils/ipc/control-socket.h>
#include <aember-libs/utils/logging/logging.h>
#include <aember-libs/utils/package/package.h>
#include <aember-services/containerd/control.h>

#include <algorithm>
#include <iterator>
#include <string>

namespace aember::containerd {

namespace {

nlohmann::json Error(std::string message) {
  return {{"ok", false}, {"error", std::move(message)}};
}

}  // namespace

nlohmann::json HandleControlRequest(const nlohmann::json& request,
                                    ControlTarget& target) {
  if (!request.is_object() || !request.contains("op") ||
      !request["op"].is_string()) {
    return Error("want {\"op\": ...}");
  }
  const auto op = request["op"].get<std::string>();
  if (op == "list") {
    const auto entries = target.List();
    auto list = nlohmann::json::array();
    std::ranges::transform(
        entries, std::back_inserter(list), [](const auto& e) {
          return nlohmann::json{
              {"name", e.name}, {"state", e.state}, {"added", e.added}};
        });
    return {{"ok", true}, {"containers", std::move(list)}};
  }
  if (op == "reboot" || op == "poweroff") {
    const auto done = target.Shutdown(op == "poweroff");
    if (!done) return Error(op + " failed: " + done.error());
    return {{"ok", true}};
  }
  if (op != "stop" && op != "start" && op != "restart" && op != "install" &&
      op != "rollback" && op != "add" && op != "remove" && op != "disable" &&
      op != "enable") {
    return Error("unknown op '" + op + "'");
  }
  if (!request.contains("name") || !request["name"].is_string()) {
    return Error(op + " needs a \"name\"");
  }
  const auto name = request["name"].get<std::string>();
  if (op == "add" || op == "remove") {
    if (!utils::package::ValidName(name)) {
      return Error("'" + name + "' is not a valid name");
    }
    if (op == "add" && target.Has(name)) {
      return Error("there is a container '" + name + "' already");
    }
    const auto done = op == "add" ? target.Add(name) : target.Remove(name);
    if (!done) return Error(op + " of '" + name + "' failed: " + done.error());
    return {{"ok", true}};
  }
  if (!target.Has(name)) return Error("no container '" + name + "'");
  if (op == "install" || op == "rollback") {
    const auto done =
        op == "install" ? target.Install(name) : target.Rollback(name);
    if (!done) return Error(op + " of '" + name + "' failed: " + done.error());
    return {{"ok", true}};
  }
  if (op == "disable" || op == "enable") {
    const auto done = target.SetDisabled(name, op == "disable");
    if (!done) return Error(op + " of '" + name + "' failed: " + done.error());
    return {{"ok", true}};
  }
  if (op != "stop" && target.Disabled(name)) {
    return Error("'" + name + "' is disabled: enable it first");
  }
  bool ok = true;
  if (op == "stop" || op == "restart") ok = target.Stop(name);
  if (ok && (op == "start" || op == "restart")) ok = target.Start(name);
  if (!ok) return Error(op + " of '" + name + "' failed");
  return {{"ok", true}};
}

std::string AnswerControlRequest(std::string_view request,
                                 ControlTarget& target) {
  static aember::utils::logging::Logger log{"containerd-control"};
  const auto parsed = nlohmann::json::parse(request, nullptr, false);
  const auto answer = parsed.is_discarded()
                          ? Error("request is not JSON")
                          : HandleControlRequest(parsed, target);
  // Strings from JSON text are valid UTF-8; replace anyway: an answer is
  // never worth an exception.
  const auto text = [](const nlohmann::json& j) {
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  };
  log.info("control: {} -> {}",
           parsed.is_discarded() ? "?" : text(parsed),
           answer.value("ok", false) ? "ok" : answer.value("error", "?"));
  return text(answer);
}

int OpenControlSocket(const std::string& path) {
  return aember::utils::ipc::OpenControlSocket(path);
}

bool ServeControlConnection(int listen_fd, ControlTarget& target) {
  return aember::utils::ipc::ServeControlConnection(
      listen_fd, [&](std::string_view request) {
        return AnswerControlRequest(request, target);
      });
}

}  // namespace aember::containerd
