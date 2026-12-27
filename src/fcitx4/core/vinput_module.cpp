#include "fcitx4/core/vinput_module.h"

#include <algorithm>
#include <cstdlib>
#include <fcitx/frontend.h>
#include <fcitx/hook.h>
#include <fcitx/module.h>
#include <fcitx/ui.h>
#include <poll.h>
#include <sys/select.h>

#include "common/config/core_config.h"
#include "common/frontend/preedit_format.h"
#include "common/i18n.h"

#include "fcitx4/input/key_filter.h"
#include "fcitx4/menu/menu_view.h"

namespace vinput::fcitx4 {

namespace {

using vinput::dbus::Status;
using vinput::frontend::ComposeLivePreedit;
using vinput::frontend::StatusPreeditText;

const char* Utf8OffsetToPointer(const char* text, unsigned int char_offset) {
  const char* p = text;
  unsigned int count = 0;
  while (*p != '\0' && count < char_offset) {
    ++p;
    while ((*p != '\0') && ((static_cast<unsigned char>(*p) & 0xC0U) == 0x80U)) {
      ++p;
    }
    ++count;
  }
  return p;
}

std::string ExtractSelectedText(FcitxInstance* instance) {
  FcitxInputContext* ic = FcitxInstanceGetCurrentIC(instance);
  if (!ic) {
    return {};
  }
  char* raw_str = nullptr;
  unsigned int cursor = 0;
  unsigned int anchor = 0;
  if (!FcitxInstanceGetSurroundingText(instance, ic, &raw_str, &cursor, &anchor)) {
    return {};
  }
  std::unique_ptr<char, decltype(&std::free)> owned(raw_str, &std::free);
  if (!owned || cursor == anchor) {
    return {};
  }
  const unsigned int start_char = std::min(cursor, anchor);
  const unsigned int end_char = std::max(cursor, anchor);
  const char* start_ptr = Utf8OffsetToPointer(owned.get(), start_char);
  const char* end_ptr = Utf8OffsetToPointer(owned.get(), end_char);
  if (end_ptr <= start_ptr) {
    return {};
  }
  return std::string(start_ptr, static_cast<std::size_t>(end_ptr - start_ptr));
}

void HandleStatusChanged(VinputModule* mod, Status status) {
  if (!mod) {
    return;
  }
  if (status == Status::Idle && mod->pending_cancel_idle > 0) {
    --mod->pending_cancel_idle;
    if (mod->owns_session || mod->hotkey_held) {
      return;
    }
  }
  if (IsActiveStatus(status)) {
    mod->pending_cancel_idle = 0;
  }
  mod->status = status;
  if (!IsActiveStatus(status)) {
    if (!mod->tap_pending_start) {
      mod->ResetHotkeyState();
    }
    mod->command_mode = false;
    mod->owns_session = false;
  }
  if (mod->menu_mode == MenuMode::None && (mod->owns_session || !IsActiveStatus(status))) {
    UpdatePreedit(mod->instance, StatusPreeditText(status, mod->command_mode));
  }
}

void ReloadPreviewSettings(VinputModule* mod) {
  if (!mod) {
    return;
  }
  const CoreConfig core = LoadCoreConfig();
  mod->active_scene = core.scenes.activeScene;
  mod->max_preview_width = core.preview.maxWidth;
}

void ReloadCoreSettings(VinputModule* mod) {
  if (!mod) {
    return;
  }
  ReloadPreviewSettings(mod);
  ApplyHotkeys(&mod->config, LoadCoreConfig().hotkeys);
}

void HandleRecognitionPartial(VinputModule* mod, const std::string& text) {
  if (!mod || mod->menu_mode != MenuMode::None || !mod->owns_session ||
      !IsActiveStatus(mod->status) || text.empty()) {
    return;
  }
  UpdatePreedit(mod->instance, ComposeLivePreedit(text, {}, mod->max_preview_width));
}

void HandleRecognitionResult(VinputModule* mod, const std::string& payload) {
  if (!mod) {
    return;
  }
  const bool should_commit = mod->expecting_result;
  mod->ResetHotkeyState();
  mod->command_mode = false;
  mod->expecting_result = false;
  mod->owns_session = false;
  mod->status = Status::Idle;
  if (!should_commit) {
    return;
  }
  const auto parsed = vinput::result::Parse(payload);
  if (parsed.candidates.size() > 1) {
    OpenResultMenu(mod, parsed);
    return;
  }
  CommitText(mod->instance, parsed.commitText);
}

void HandleDaemonError(VinputModule* mod, const std::string& message) {
  if (!mod) {
    return;
  }
  mod->ResetHotkeyState();
  mod->command_mode = false;
  mod->expecting_result = false;
  mod->owns_session = false;
  mod->pending_cancel_idle = 0;
  mod->status = Status::Error;
  if (mod->menu_mode == MenuMode::None) {
    UpdatePreedit(mod->instance,
                  message.empty() ? _("Voice input daemon is unavailable.") : message);
  }
}

void OnResetOrUnfocus(void* arg) {
  CancelActiveSession(static_cast<VinputModule*>(arg), false, false);
}

void OnFocusIn(void* arg) {
  auto* mod = static_cast<VinputModule*>(arg);
  if (!mod) {
    return;
  }
  ReloadCoreSettings(mod);
  if (mod->dbus_client) {
    mod->dbus_client->QueryStatus();
  }
}

void ClearDbusTimeout(VinputModule* mod) {
  if (mod && mod->dbus_timeout_id != 0) {
    FcitxInstanceRemoveTimeoutById(mod->instance, mod->dbus_timeout_id);
    mod->dbus_timeout_id = 0;
  }
}

void OnDbusTimeout(void* arg) {
  auto* mod = static_cast<VinputModule*>(arg);
  if (!mod) {
    return;
  }
  mod->dbus_timeout_id = 0;
  if (mod->dbus_client) {
    mod->dbus_client->ProcessEvents();
  }
}

void RefreshDbusTimeout(VinputModule* mod) {
  ClearDbusTimeout(mod);
  if (!mod || !mod->dbus_client) {
    return;
  }
  const auto timeout_ms = mod->dbus_client->GetTimeoutMs();
  if (timeout_ms.has_value()) {
    mod->dbus_timeout_id = FcitxInstanceAddTimeout(mod->instance, *timeout_ms, OnDbusTimeout, mod);
  }
}

void VinputSetFD(void* arg) {
  auto* mod = static_cast<VinputModule*>(arg);
  if (!mod || !mod->dbus_client) {
    return;
  }
  RefreshDbusTimeout(mod);
  const int fd = mod->dbus_client->GetFd();
  if (fd < 0 || fd >= FD_SETSIZE) {
    return;
  }
  const int events = mod->dbus_client->GetEvents();
  if ((events & POLLIN) != 0) {
    FD_SET(fd, FcitxInstanceGetReadFDSet(mod->instance));
  }
  if ((events & POLLOUT) != 0) {
    FD_SET(fd, FcitxInstanceGetWriteFDSet(mod->instance));
  }
  if (FcitxInstanceGetMaxFD(mod->instance) < fd) {
    FcitxInstanceSetMaxFD(mod->instance, fd);
  }
}

void VinputProcessEvent(void* arg) {
  auto* mod = static_cast<VinputModule*>(arg);
  if (mod && mod->dbus_client) {
    mod->dbus_client->ProcessEvents();
    RefreshDbusTimeout(mod);
  }
}

void VinputReloadConfig(void* arg) {
  auto* mod = static_cast<VinputModule*>(arg);
  if (mod) {
    ReloadCoreSettings(mod);
  }
}

void* VinputCreate(FcitxInstance* instance) {
  vinput::i18n::Init();
  auto* mod = new VinputModule();
  mod->instance = instance;
  ReloadCoreSettings(mod);

  DaemonCallbacks callbacks;
  callbacks.on_status_changed = [mod](Status status) { HandleStatusChanged(mod, status); };
  callbacks.on_recognition_partial = [mod](const std::string& text) {
    HandleRecognitionPartial(mod, text);
  };
  callbacks.on_recognition_result = [mod](const std::string& payload) {
    HandleRecognitionResult(mod, payload);
  };
  callbacks.on_client_statuses = [mod](const std::vector<vinput::dbus::ClientStatus>& statuses) {
    HandleClientStatuses(mod, statuses);
  };
  callbacks.on_error = [mod](const std::string& message) { HandleDaemonError(mod, message); };

  mod->dbus_client = std::make_unique<DbusClient>(std::move(callbacks));
  mod->dbus_client->Connect();

  FcitxKeyFilterHook press_hook{OnPreInputFilter, mod};
  FcitxInstanceRegisterPreInputFilter(instance, press_hook);

  FcitxKeyFilterHook release_hook{OnPreReleaseInputFilter, mod};
  FcitxInstanceRegisterPreReleaseInputFilter(instance, release_hook);

  FcitxIMEventHook reset_hook{OnResetOrUnfocus, mod};
  FcitxInstanceRegisterResetInputHook(instance, reset_hook);
  FcitxInstanceRegisterInputUnFocusHook(instance, reset_hook);

  FcitxIMEventHook focus_hook{OnFocusIn, mod};
  FcitxInstanceRegisterInputFocusHook(instance, focus_hook);

  return mod;
}

void VinputDestroy(void* arg) {
  auto* mod = static_cast<VinputModule*>(arg);
  ClearDbusTimeout(mod);
  delete mod;
}

} // namespace

bool IsActiveStatus(Status status) {
  return status != Status::Idle && status != Status::Error;
}

void UpdatePreedit(FcitxInstance* instance, const std::string& text) {
  FcitxInputState* input = FcitxInstanceGetInputState(instance);
  if (!input) {
    return;
  }
  FcitxInstanceCleanInputWindowUp(instance);
  FcitxInputContext* ic = FcitxInstanceGetCurrentIC(instance);
  if (!text.empty()) {
    FcitxMessages* preedit = (ic && FcitxInstanceICSupportPreedit(instance, ic))
                                 ? FcitxInputStateGetClientPreedit(input)
                                 : FcitxInputStateGetAuxUp(input);
    const char* raw = text.c_str();
    FcitxMessagesAddMessageVStringAtLast(preedit, MSG_TIPS, 1, &raw);
  }
  if (ic) {
    FcitxInstanceUpdatePreedit(instance, ic);
  }
  FcitxUIUpdateInputWindow(instance);
}

void CommitText(FcitxInstance* instance, const std::string& text) {
  FcitxInstanceCleanInputWindow(instance);
  FcitxInputContext* ic = FcitxInstanceGetCurrentIC(instance);
  if (ic) {
    FcitxInstanceUpdatePreedit(instance, ic);
    if (!text.empty()) {
      FcitxInstanceCommitString(instance, ic, text.c_str());
    }
  }
  FcitxUIUpdateInputWindow(instance);
}

void StartNewRecording(VinputModule* mod, ActiveHotkey hotkey) {
  mod->command_mode = (hotkey == ActiveHotkey::Command);
  mod->expecting_result = true;
  mod->owns_session = true;
  mod->status = Status::Starting;
  ReloadPreviewSettings(mod);
  UpdatePreedit(mod->instance, StatusPreeditText(Status::Starting, mod->command_mode));
  if (mod->command_mode) {
    mod->dbus_client->StartCommandRecording(ExtractSelectedText(mod->instance));
  } else {
    mod->dbus_client->StartRecording();
  }
}

void StopCurrentRecording(VinputModule* mod) {
  if (!mod || !mod->dbus_client) {
    return;
  }
  mod->status = Status::Stopping;
  UpdatePreedit(mod->instance, StatusPreeditText(Status::Stopping, mod->command_mode));
  mod->dbus_client->StopRecording(mod->active_scene);
}

void CancelActiveSession(VinputModule* mod, bool commit_raw_text, bool force_cancel_daemon) {
  if (!mod) {
    return;
  }
  mod->menu_key_pending = false;
  mod->tap_pending_start = false;
  CloseMenu(mod);
  const bool owns_active = mod->owns_session || mod->hotkey_held;
  if (!commit_raw_text) {
    mod->expecting_result = false;
    UpdatePreedit(mod->instance, {});
  }
  if ((owns_active || force_cancel_daemon) && (IsActiveStatus(mod->status) || mod->hotkey_held)) {
    mod->ResetHotkeyState();
    mod->command_mode = false;
    mod->owns_session = commit_raw_text;
    mod->expecting_result = commit_raw_text;
    mod->status = Status::Idle;
    if (mod->dbus_client) {
      ++mod->pending_cancel_idle;
      mod->dbus_client->CancelOperation(commit_raw_text);
    }
  }
}

} // namespace vinput::fcitx4

extern "C" {
FCITX_DEFINE_PLUGIN(fcitx_vinput, module, FcitxModule) = {
    vinput::fcitx4::VinputCreate,       vinput::fcitx4::VinputSetFD,
    vinput::fcitx4::VinputProcessEvent, vinput::fcitx4::VinputDestroy,
    vinput::fcitx4::VinputReloadConfig,
};
}
