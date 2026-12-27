#include "ibus/core/vinput_engine.h"

#include <algorithm>
#include <cstddef>
#include <glib-object.h>
#include <glib.h>
#include <ibus.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/config/core_config.h"
#include "common/dbus/dbus_interface.h"
#include "common/frontend/preedit_format.h"
#include "common/i18n.h"

#include "ibus/config/ibus_config.h"
#include "ibus/core/engine_state.h"
#include "ibus/dbus/dbus_client.h"
#include "ibus/input/key_handler.h"
#include "ibus/menu/menu_view.h"

namespace vinput::ibus {

namespace {

using vinput::dbus::Status;
using vinput::frontend::ComposeLivePreedit;
using vinput::frontend::StatusPreeditText;

std::string ExtractSelectedText(IBusEngine* engine) {
  IBusText* text = nullptr;
  guint cursor_pos = 0;
  guint anchor_pos = 0;
  ibus_engine_get_surrounding_text(engine, &text, &cursor_pos, &anchor_pos);
  if (text == nullptr || cursor_pos == anchor_pos) {
    return {};
  }
  const gchar* raw = ibus_text_get_text(text);
  if (raw == nullptr) {
    return {};
  }
  const guint start_char = std::min(cursor_pos, anchor_pos);
  const guint end_char = std::max(cursor_pos, anchor_pos);
  const gchar* start_ptr = g_utf8_offset_to_pointer(raw, static_cast<glong>(start_char));
  const gchar* end_ptr = g_utf8_offset_to_pointer(raw, static_cast<glong>(end_char));
  if (start_ptr == nullptr || end_ptr == nullptr || end_ptr <= start_ptr) {
    return {};
  }
  return std::string(start_ptr, static_cast<std::size_t>(end_ptr - start_ptr));
}

} // namespace

bool IsActiveStatus(Status status) noexcept {
  return status != Status::Idle && status != Status::Error;
}

void UpdatePreedit(IBusEngine* engine, const std::string& text) {
  if (text.empty()) {
    ibus_engine_hide_preedit_text(engine);
    return;
  }
  IBusText* ibus_text = ibus_text_new_from_string(text.c_str());
  const guint len = static_cast<guint>(g_utf8_strlen(text.c_str(), -1));
  ibus_engine_update_preedit_text(engine, ibus_text, len, TRUE);
}

void CommitText(IBusEngine* engine, const std::string& text) {
  ibus_engine_hide_preedit_text(engine);
  if (text.empty()) {
    return;
  }
  IBusText* ibus_text = ibus_text_new_from_string(text.c_str());
  ibus_engine_commit_text(engine, ibus_text);
}

void StartNewRecording(IBusEngine* engine, EngineState* state, ActiveHotkey hotkey) {
  if (state == nullptr || !state->dbus_client) {
    return;
  }
  state->command_mode = (hotkey == ActiveHotkey::Command);
  state->owns_session = true;
  state->suppressed_result = false;
  state->status = Status::Starting;
  UpdatePreedit(engine, StatusPreeditText(Status::Starting, state->command_mode));
  if (state->command_mode) {
    state->dbus_client->StartCommandRecording(ExtractSelectedText(engine));
  } else {
    state->dbus_client->StartRecording();
  }
}

void StopCurrentRecording(IBusEngine* engine, EngineState* state) {
  if (state == nullptr || !state->dbus_client) {
    return;
  }
  state->status = Status::Stopping;
  UpdatePreedit(engine, StatusPreeditText(Status::Stopping, state->command_mode));
  state->dbus_client->StopRecording(state->active_scene);
}

void CancelActiveSession(IBusEngine* engine, EngineState* state, bool commit_raw_text,
                         bool force_cancel_daemon) {
  if (state == nullptr) {
    return;
  }
  state->menu_key_pending = false;
  CloseMenu(engine, state);
  const bool active_locally = IsActiveStatus(state->status) || state->hotkey_held;
  const bool should_cancel_daemon = active_locally && (state->owns_session || force_cancel_daemon);
  if (should_cancel_daemon) {
    const bool daemon_active = IsActiveStatus(state->status);
    state->ResetHotkeyState();
    state->command_mode = false;
    state->owns_session = false;
    state->suppressed_result = !commit_raw_text;
    state->status = Status::Idle;
    if (daemon_active) {
      ++state->pending_cancel_idle;
    }
    if (state->dbus_client) {
      state->dbus_client->CancelOperation(commit_raw_text);
    }
  } else if (state->hotkey_held) {
    state->ResetHotkeyState();
    state->command_mode = false;
  }
  if (!commit_raw_text && (should_cancel_daemon || state->owns_session)) {
    ibus_engine_hide_preedit_text(engine);
  }
}

} // namespace vinput::ibus

struct _IBusVinputEngine {
  IBusEngine parent;
  vinput::ibus::EngineState* state;
};

struct _IBusVinputEngineClass {
  IBusEngineClass parent_class;
};

G_DEFINE_TYPE(IBusVinputEngine, ibus_vinput_engine, IBUS_TYPE_ENGINE)

namespace {

using vinput::dbus::Status;
using vinput::frontend::ComposeLivePreedit;
using vinput::frontend::StatusPreeditText;
using vinput::ibus::ActivateMenuCandidate;
using vinput::ibus::CancelActiveSession;
using vinput::ibus::CloseMenu;
using vinput::ibus::CommitText;
using vinput::ibus::EngineState;
using vinput::ibus::HandleClientStatuses;
using vinput::ibus::IsActiveStatus;
using vinput::ibus::MenuMode;
using vinput::ibus::OpenResultMenu;
using vinput::ibus::ProcessEngineKeyEvent;
using vinput::ibus::ReloadIbusConfigIfChanged;
using vinput::ibus::UpdatePreedit;

void HandleStatusChanged(IBusVinputEngine* self, Status status) {
  auto* state = self->state;
  if (state == nullptr) {
    return;
  }
  if (status == Status::Idle && state->pending_cancel_idle > 0) {
    --state->pending_cancel_idle;
    if (state->hotkey_held || state->owns_session) {
      return;
    }
  }
  if (IsActiveStatus(status)) {
    state->pending_cancel_idle = 0;
  }
  state->suppressed_result = false;
  state->status = status;
  if (!state->focused) {
    if (!IsActiveStatus(status)) {
      state->owns_session = false;
      state->command_mode = false;
    }
    return;
  }
  if (!IsActiveStatus(status)) {
    if (!state->tap_pending_start) {
      state->ResetHotkeyState();
    }
    state->command_mode = false;
    state->owns_session = false;
  }
  if (state->menu_mode == MenuMode::None) {
    UpdatePreedit(IBUS_ENGINE(self), StatusPreeditText(status, state->command_mode));
  }
}

void ReloadCoreSettings(EngineState* state) {
  if (state == nullptr) {
    return;
  }
  const CoreConfig core = LoadCoreConfig();
  state->active_scene = core.scenes.activeScene;
  state->max_preview_width = core.preview.maxWidth;
}

void HandleRecognitionPartial(IBusVinputEngine* self, const std::string& text) {
  auto* state = self->state;
  if (state == nullptr || !state->focused || state->menu_mode != MenuMode::None) {
    return;
  }
  if (text.empty()) {
    if (!IsActiveStatus(state->status)) {
      ibus_engine_hide_preedit_text(IBUS_ENGINE(self));
    }
    return;
  }
  UpdatePreedit(IBUS_ENGINE(self), ComposeLivePreedit(text, {}, state->max_preview_width));
}

void HandleRecognitionResult(IBusVinputEngine* self, const std::string& payload) {
  auto* state = self->state;
  if (state == nullptr) {
    return;
  }
  const bool should_deliver = state->focused && !state->suppressed_result;
  state->ResetHotkeyState();
  state->command_mode = false;
  state->owns_session = false;
  state->suppressed_result = false;
  state->status = Status::Idle;
  if (!should_deliver) {
    return;
  }
  const auto parsed = vinput::result::Parse(payload);
  if (parsed.candidates.size() > 1) {
    OpenResultMenu(IBUS_ENGINE(self), state, parsed);
    return;
  }
  CloseMenu(IBUS_ENGINE(self), state);
  CommitText(IBUS_ENGINE(self), parsed.commitText);
}

void HandleDaemonError(IBusVinputEngine* self, const std::string& message) {
  auto* state = self->state;
  if (state == nullptr) {
    return;
  }
  state->ResetHotkeyState();
  state->command_mode = false;
  state->owns_session = false;
  state->pending_cancel_idle = 0;
  state->status = Status::Error;
  if (state->focused && state->menu_mode == MenuMode::None) {
    UpdatePreedit(IBUS_ENGINE(self),
                  message.empty() ? _("Voice input daemon is unavailable.") : message);
  }
}

void OnCandidateClicked(IBusEngine* engine, guint index, guint /*button*/, guint /*state*/) {
  auto* self = IBUS_VINPUT_ENGINE(engine);
  ActivateMenuCandidate(engine, self->state, index);
}

gboolean OnProcessKeyEvent(IBusEngine* engine, guint keyval, guint /*keycode*/, guint modifiers) {
  auto* self = IBUS_VINPUT_ENGINE(engine);
  return ProcessEngineKeyEvent(engine, self->state, keyval, modifiers);
}

void OnEnable(IBusEngine* engine) {
  IBusText* text = nullptr;
  guint cursor_pos = 0;
  guint anchor_pos = 0;
  ibus_engine_get_surrounding_text(engine, &text, &cursor_pos, &anchor_pos);
  IBUS_ENGINE_CLASS(ibus_vinput_engine_parent_class)->enable(engine);
}

void OnFocusIn(IBusEngine* engine) {
  auto* self = IBUS_VINPUT_ENGINE(engine);
  if (self->state != nullptr) {
    self->state->focused = true;
    ReloadIbusConfigIfChanged(&self->state->config, &self->state->config_mtime,
                              &self->state->config_loaded);
    ReloadCoreSettings(self->state);
    if (self->state->dbus_client) {
      self->state->dbus_client->QueryStatus();
    }
  }
  IBUS_ENGINE_CLASS(ibus_vinput_engine_parent_class)->focus_in(engine);
}

void OnFocusOut(IBusEngine* engine) {
  auto* self = IBUS_VINPUT_ENGINE(engine);
  if (self->state != nullptr) {
    self->state->focused = false;
    CancelActiveSession(engine, self->state, false, false);
  }
  IBUS_ENGINE_CLASS(ibus_vinput_engine_parent_class)->focus_out(engine);
}

void OnReset(IBusEngine* engine) {
  auto* self = IBUS_VINPUT_ENGINE(engine);
  CancelActiveSession(engine, self->state, false, false);
  IBUS_ENGINE_CLASS(ibus_vinput_engine_parent_class)->reset(engine);
}

void OnDisable(IBusEngine* engine) {
  auto* self = IBUS_VINPUT_ENGINE(engine);
  if (self->state != nullptr) {
    self->state->focused = false;
    CancelActiveSession(engine, self->state, false, false);
  }
  IBUS_ENGINE_CLASS(ibus_vinput_engine_parent_class)->disable(engine);
}

void OnDestroy(IBusObject* object) {
  auto* self = IBUS_VINPUT_ENGINE(object);
  if (self->state != nullptr) {
    delete self->state;
    self->state = nullptr;
  }
  IBUS_OBJECT_CLASS(ibus_vinput_engine_parent_class)->destroy(object);
}

} // namespace

static void ibus_vinput_engine_class_init(IBusVinputEngineClass* klass) {
  IBusObjectClass* ibus_object_class = IBUS_OBJECT_CLASS(klass);
  ibus_object_class->destroy = OnDestroy;

  IBusEngineClass* engine_class = IBUS_ENGINE_CLASS(klass);
  engine_class->process_key_event = OnProcessKeyEvent;
  engine_class->candidate_clicked = OnCandidateClicked;
  engine_class->enable = OnEnable;
  engine_class->focus_in = OnFocusIn;
  engine_class->focus_out = OnFocusOut;
  engine_class->reset = OnReset;
  engine_class->disable = OnDisable;
}

static void ibus_vinput_engine_init(IBusVinputEngine* self) {
  self->state = new EngineState();
  vinput::ibus::EnsureDefaultIbusConfigFile();
  ReloadIbusConfigIfChanged(&self->state->config, &self->state->config_mtime,
                            &self->state->config_loaded);
  ReloadCoreSettings(self->state);

  vinput::ibus::DaemonCallbacks callbacks;
  callbacks.on_status_changed = [self](Status status) { HandleStatusChanged(self, status); };
  callbacks.on_recognition_partial = [self](const std::string& text) {
    HandleRecognitionPartial(self, text);
  };
  callbacks.on_recognition_result = [self](const std::string& payload) {
    HandleRecognitionResult(self, payload);
  };
  callbacks.on_error = [self](const std::string& message) { HandleDaemonError(self, message); };
  callbacks.on_client_statuses = [self](const std::vector<vinput::dbus::ClientStatus>& statuses) {
    HandleClientStatuses(IBUS_ENGINE(self), self->state, statuses);
  };

  self->state->dbus_client = std::make_unique<vinput::ibus::DbusClient>(std::move(callbacks));
  self->state->dbus_client->Connect();
}
