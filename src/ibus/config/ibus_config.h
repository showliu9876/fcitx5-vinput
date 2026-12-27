#pragma once

#include <filesystem>
#include <glib.h>
#include <ibus.h>
#include <vector>

#include "common/frontend/tap_hold.h"

namespace vinput::ibus {

struct KeySpec {
  guint keyval = IBUS_KEY_VoidSymbol;
  guint modifiers = 0;
};

struct IbusConfig {
  vinput::frontend::TriggerMode trigger_mode = vinput::frontend::TriggerMode::Both;
  std::vector<KeySpec> trigger_keys;
  std::vector<KeySpec> command_keys;
  std::vector<KeySpec> menu_keys;
  std::vector<KeySpec> page_prev_keys;
  std::vector<KeySpec> page_next_keys;
};

std::filesystem::path IbusConfigPath();
IbusConfig MakeDefaultIbusConfig();
void EnsureDefaultIbusConfigFile();
void ReloadIbusConfigIfChanged(IbusConfig* config, std::filesystem::file_time_type* last_mtime,
                               bool* has_loaded);

bool IsModifierKeyval(guint keyval) noexcept;
bool IsPureModifierPress(guint keyval, guint state) noexcept;
bool MatchesHotkey(guint keyval, guint state, const std::vector<KeySpec>& keys,
                   bool is_release) noexcept;

} // namespace vinput::ibus
