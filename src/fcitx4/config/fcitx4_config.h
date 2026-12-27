#pragma once

#include <fcitx-utils/keysym.h>
#include <vector>

#include "common/config/core_config_types.h"
#include "common/frontend/hotkey.h"
#include "common/frontend/tap_hold.h"

namespace vinput::fcitx4 {

struct VinputConfig {
  vinput::frontend::TriggerMode trigger_mode = vinput::frontend::TriggerMode::Both;
  std::vector<vinput::frontend::ParsedHotkey> trigger_key;
  std::vector<vinput::frontend::ParsedHotkey> command_key;
  std::vector<vinput::frontend::ParsedHotkey> menu_key;
  std::vector<vinput::frontend::ParsedHotkey> page_prev_key;
  std::vector<vinput::frontend::ParsedHotkey> page_next_key;
};

void ApplyHotkeys(VinputConfig* cfg, const CoreConfig::Hotkeys& hotkeys);

bool IsModifierKeySym(FcitxKeySym sym) noexcept;
bool IsPureModifierPress(FcitxKeySym sym, unsigned int state) noexcept;
bool MatchesHotkey(FcitxKeySym sym, unsigned int state,
                   const std::vector<vinput::frontend::ParsedHotkey>& hotkeys,
                   bool is_release) noexcept;

} // namespace vinput::fcitx4
