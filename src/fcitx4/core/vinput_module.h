#pragma once

#include <chrono>
#include <cstdint>
#include <fcitx/fcitx.h>
#include <fcitx/instance.h>
#include <fcitx/keys.h>
#include <memory>
#include <string>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"
#include "common/frontend/palette_session.h"

#include "fcitx4/config/fcitx4_config.h"
#include "fcitx4/dbus/dbus_client.h"

namespace vinput::fcitx4 {

using SteadyClock = std::chrono::steady_clock;

enum class ActiveHotkey : std::uint8_t { None, Trigger, Command };
enum class MenuMode : std::uint8_t { None, Palette, Result };

struct VinputModule {
  FcitxInstance* instance = nullptr;
  VinputConfig config{};
  std::unique_ptr<DbusClient> dbus_client;
  vinput::frontend::PaletteSession palette;
  std::vector<vinput::result::Candidate> result_candidates;
  std::string active_scene;
  int max_preview_width = CoreConfig::Preview::kDefaultMaxWidth;
  vinput::dbus::Status status = vinput::dbus::Status::Idle;
  ActiveHotkey active_hotkey = ActiveHotkey::None;
  FcitxKeySym active_hotkey_sym = FcitxKey_None;
  MenuMode menu_mode = MenuMode::None;
  SteadyClock::time_point press_time{};
  bool hotkey_held = false;
  bool tap_pending_start = false;
  bool command_mode = false;
  bool expecting_result = false;
  bool owns_session = false;
  bool menu_key_pending = false;
  std::uint32_t pending_cancel_idle = 0;
  uint64_t dbus_timeout_id = 0;

  void ResetHotkeyState() noexcept {
    hotkey_held = false;
    tap_pending_start = false;
    active_hotkey = ActiveHotkey::None;
    active_hotkey_sym = FcitxKey_None;
  }
};

bool IsActiveStatus(vinput::dbus::Status status);
void UpdatePreedit(FcitxInstance* instance, const std::string& text);
void CommitText(FcitxInstance* instance, const std::string& text);
void StartNewRecording(VinputModule* mod, ActiveHotkey hotkey);
void StopCurrentRecording(VinputModule* mod);
void CancelActiveSession(VinputModule* mod, bool commit_raw_text, bool force_cancel_daemon);

} // namespace vinput::fcitx4
