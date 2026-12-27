#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <glib-object.h>
#include <glib.h>
#include <ibus.h>
#include <memory>
#include <string>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"
#include "common/frontend/palette_session.h"

#include "ibus/config/ibus_config.h"
#include "ibus/dbus/dbus_client.h"

namespace vinput::ibus {

using SteadyClock = std::chrono::steady_clock;

enum class ActiveHotkey : std::uint8_t { None, Trigger, Command };
enum class MenuMode : std::uint8_t { None, Palette, Result };

struct LookupTableDeleter {
  void operator()(IBusLookupTable* table) const noexcept {
    if (table != nullptr) {
      g_object_unref(table);
    }
  }
};

struct EngineState {
  std::unique_ptr<DbusClient> dbus_client;
  IbusConfig config = MakeDefaultIbusConfig();
  std::filesystem::file_time_type config_mtime{};
  bool config_loaded = false;
  std::unique_ptr<IBusLookupTable, LookupTableDeleter> lookup_table;
  vinput::frontend::PaletteSession palette;
  std::vector<vinput::result::Candidate> result_candidates;
  std::string active_scene;
  int max_preview_width = CoreConfig::Preview::kDefaultMaxWidth;
  vinput::dbus::Status status = vinput::dbus::Status::Idle;
  ActiveHotkey active_hotkey = ActiveHotkey::None;
  guint active_hotkey_val = IBUS_KEY_VoidSymbol;
  MenuMode menu_mode = MenuMode::None;
  SteadyClock::time_point press_time{};
  bool focused = false;
  bool hotkey_held = false;
  bool tap_pending_start = false;
  bool command_mode = false;
  bool owns_session = false;
  bool suppressed_result = false;
  bool menu_key_pending = false;
  std::uint32_t pending_cancel_idle = 0;

  void ResetHotkeyState() noexcept {
    hotkey_held = false;
    tap_pending_start = false;
    active_hotkey = ActiveHotkey::None;
    active_hotkey_val = IBUS_KEY_VoidSymbol;
  }
};

bool IsActiveStatus(vinput::dbus::Status status) noexcept;
void UpdatePreedit(IBusEngine* engine, const std::string& text);
void CommitText(IBusEngine* engine, const std::string& text);
void StartNewRecording(IBusEngine* engine, EngineState* state, ActiveHotkey hotkey);
void StopCurrentRecording(IBusEngine* engine, EngineState* state);
void CancelActiveSession(IBusEngine* engine, EngineState* state, bool commit_raw_text,
                         bool force_cancel_daemon);

} // namespace vinput::ibus
