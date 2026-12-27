#pragma once

#include <fcitx-config/fcitx-config.h>
#include <fcitx-config/hotkey.h>

#include "common/frontend/tap_hold.h"

namespace vinput::fcitx4 {

struct VinputConfig {
  FcitxGenericConfig gconfig{};
  int trigger_mode = static_cast<int>(vinput::frontend::TriggerMode::Both);
  FcitxHotkey trigger_key[2]{};
  FcitxHotkey command_key[2]{};
  FcitxHotkey menu_key[2]{};
  FcitxHotkey page_prev_key[2]{};
  FcitxHotkey page_next_key[2]{};

  VinputConfig() = default;
  ~VinputConfig();
  VinputConfig(const VinputConfig&) = delete;
  VinputConfig& operator=(const VinputConfig&) = delete;
  VinputConfig(VinputConfig&&) = delete;
  VinputConfig& operator=(VinputConfig&&) = delete;

  vinput::frontend::TriggerMode Mode() const noexcept;
};

void InitDefaultConfig(VinputConfig* cfg);
bool LoadConfig(VinputConfig* cfg);
void SaveConfig(VinputConfig* cfg);
void FreeConfig(VinputConfig* cfg);

bool IsModifierKeySym(FcitxKeySym sym) noexcept;
bool IsPureModifierPress(FcitxKeySym sym, unsigned int state) noexcept;
bool MatchesHotkey(FcitxKeySym sym, unsigned int state, const FcitxHotkey hotkeys[2],
                   bool is_release) noexcept;

} // namespace vinput::fcitx4
