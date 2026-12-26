#include "cli/control/recording_actions.h"

#include <fmt/printf.h>
#include <glaze/json/json_t.hpp>
#include <string>

#include "common/i18n.h"

#include "cli/runtime/dbus_client.h"
#include "cli/utils/cli_context.h"
#include "cli/utils/cli_helpers.h"
#include "cli/utils/formatter.h"

namespace {

bool EnsureDaemon(vinput::cli::DbusClient& dbus, Formatter& fmt, const CliContext& ctx) {
  std::string err;
  if (!dbus.IsDaemonRunning(&err)) {
    std::string msg = err.empty() ? _("Daemon is not running.") : err;
    if (ctx.json_output) {
      fmt.PrintJson({{"ok", false}, {"error", msg}});
    } else {
      fmt.PrintError(msg);
    }
    return false;
  }
  return true;
}

int ReportStart(Formatter& fmt, const CliContext& ctx) {
  if (ctx.json_output) {
    fmt.PrintJson({{"ok", true}, {"action", "start"}});
  } else {
    fmt.PrintInfo(_("Recording started."));
  }
  return 0;
}

int ReportStop(const std::string& resolved, Formatter& fmt, const CliContext& ctx) {
  if (ctx.json_output) {
    glz::json_t j = {{"ok", true}, {"action", "stop"}};
    if (!resolved.empty()) {
      j["scene"] = resolved;
    }
    fmt.PrintJson(j);
  } else if (resolved.empty()) {
    fmt.PrintInfo(_("Recording stopped."));
  } else {
    fmt.PrintInfo(::fmt::sprintf(_("Recording stopped (scene: %s)."), resolved.c_str()));
  }
  return 0;
}

int ReportRecordingError(Formatter& fmt, const CliContext& ctx, const std::string& msg) {
  if (ctx.json_output) {
    fmt.PrintJson({{"ok", false}, {"error", msg}});
  } else {
    fmt.PrintError(msg);
  }
  return 1;
}

} // namespace

int RunRecordingControlStart(Formatter& fmt, const CliContext& ctx) {
  vinput::cli::DbusClient dbus;
  if (!EnsureDaemon(dbus, fmt, ctx)) {
    return 1;
  }

  std::string err;
  if (!dbus.StartRecording(&err)) {
    return ReportRecordingError(fmt, ctx, err);
  }
  return ReportStart(fmt, ctx);
}

int RunRecordingControlStop(const std::string& scene_id, Formatter& fmt, const CliContext& ctx) {
  vinput::cli::DbusClient dbus;
  if (!EnsureDaemon(dbus, fmt, ctx)) {
    return 1;
  }

  const std::string resolved = ResolveSceneId(scene_id);
  std::string err;
  if (!dbus.StopRecording(resolved, &err)) {
    return ReportRecordingError(fmt, ctx, err);
  }
  return ReportStop(resolved, fmt, ctx);
}

int RunRecordingControlToggle(const std::string& scene_id, Formatter& fmt, const CliContext& ctx) {
  vinput::cli::DbusClient dbus;
  if (!EnsureDaemon(dbus, fmt, ctx)) {
    return 1;
  }

  const std::string resolved = ResolveSceneId(scene_id);
  std::string action;
  std::string err;
  if (!dbus.ToggleRecording(resolved, action, &err)) {
    return ReportRecordingError(fmt, ctx, err);
  }
  return action == "start" ? ReportStart(fmt, ctx) : ReportStop(resolved, fmt, ctx);
}
