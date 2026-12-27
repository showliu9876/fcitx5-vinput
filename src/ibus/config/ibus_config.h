#pragma once

#include <glib.h>
#include <ibus.h>
#include <vector>

#include "common/config/core_config_types.h"
#include "common/frontend/hotkey.h"
#include "common/frontend/tap_hold.h"

namespace vinput::ibus {

struct IbusConfig {
  vinput::frontend::TriggerMode trigger_mode = vinput::frontend::TriggerMode::Both;
  std::vector<vinput::frontend::ParsedHotkey> trigger_keys;
  std::vector<vinput::frontend::ParsedHotkey> command_keys;
  std::vector<vinput::frontend::ParsedHotkey> menu_keys;
  std::vector<vinput::frontend::ParsedHotkey> page_prev_keys;
  std::vector<vinput::frontend::ParsedHotkey> page_next_keys;
};

void ApplyHotkeys(IbusConfig* config, const CoreConfig::Hotkeys& hotkeys);

bool IsModifierKeyval(guint keyval) noexcept;
bool IsPureModifierPress(guint keyval, guint state) noexcept;
bool MatchesHotkey(guint keyval, guint state,
                   const std::vector<vinput::frontend::ParsedHotkey>& keys,
                   bool is_release) noexcept;

} // namespace vinput::ibus
