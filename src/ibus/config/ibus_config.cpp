#include "ibus/config/ibus_config.h"

#include <algorithm>
#include <cstdint>
#include <glib.h>
#include <ibus.h>
#include <vector>

#include "common/frontend/hotkey.h"
#include "common/frontend/tap_hold.h"

namespace vinput::ibus {

namespace {

namespace HotkeyModifier = vinput::frontend::HotkeyModifier;
using vinput::frontend::ParsedHotkey;

constexpr guint kRelevantModMask =
    IBUS_CONTROL_MASK | IBUS_MOD1_MASK | IBUS_SHIFT_MASK | IBUS_SUPER_MASK;

guint ModifierMaskForKeyval(guint keyval) noexcept {
  switch (keyval) {
  case IBUS_KEY_Control_L:
  case IBUS_KEY_Control_R:
    return IBUS_CONTROL_MASK;
  case IBUS_KEY_Alt_L:
  case IBUS_KEY_Alt_R:
  case IBUS_KEY_Meta_L:
  case IBUS_KEY_Meta_R:
    return IBUS_MOD1_MASK;
  case IBUS_KEY_Shift_L:
  case IBUS_KEY_Shift_R:
    return IBUS_SHIFT_MASK;
  case IBUS_KEY_Super_L:
  case IBUS_KEY_Super_R:
    return IBUS_SUPER_MASK;
  default:
    return 0;
  }
}

std::uint8_t ToHotkeyModifiers(guint state) noexcept {
  std::uint8_t mods = HotkeyModifier::kNone;
  if ((state & IBUS_CONTROL_MASK) != 0) {
    mods |= HotkeyModifier::kControl;
  }
  if ((state & IBUS_MOD1_MASK) != 0) {
    mods |= HotkeyModifier::kAlt;
  }
  if ((state & IBUS_SHIFT_MASK) != 0) {
    mods |= HotkeyModifier::kShift;
  }
  if ((state & (IBUS_SUPER_MASK | IBUS_MOD4_MASK)) != 0) {
    mods |= HotkeyModifier::kSuper;
  }
  return mods;
}

bool MatchesSingleKey(guint keyval, guint state, const ParsedHotkey& spec,
                      bool is_release) noexcept {
  if (spec.keysym == 0 || keyval != spec.keysym) {
    return false;
  }
  guint clean_state = state;
  if (is_release && IsModifierKeyval(keyval)) {
    clean_state &= ~ModifierMaskForKeyval(keyval);
  }
  return ToHotkeyModifiers(clean_state) == spec.modifiers;
}

} // namespace

void ApplyHotkeys(IbusConfig* config, const CoreConfig::Hotkeys& hotkeys) {
  if (config == nullptr) {
    return;
  }
  config->trigger_mode = vinput::frontend::ParseTriggerMode(hotkeys.triggerMode);
  config->trigger_keys = vinput::frontend::ParseHotkeyList(hotkeys.triggerKeys);
  config->command_keys = vinput::frontend::ParseHotkeyList(hotkeys.commandKeys);
  config->menu_keys = vinput::frontend::ParseHotkeyList(hotkeys.menuKeys);
  config->page_prev_keys = vinput::frontend::ParseHotkeyList(hotkeys.pagePrevKeys);
  config->page_next_keys = vinput::frontend::ParseHotkeyList(hotkeys.pageNextKeys);
}

bool IsModifierKeyval(guint keyval) noexcept {
  return vinput::frontend::IsModifierKeysym(keyval);
}

bool IsPureModifierPress(guint keyval, guint state) noexcept {
  return IsModifierKeyval(keyval) && (state & (kRelevantModMask | IBUS_MOD4_MASK)) == 0;
}

bool MatchesHotkey(guint keyval, guint state, const std::vector<ParsedHotkey>& keys,
                   bool is_release) noexcept {
  return std::ranges::any_of(keys, [&](const ParsedHotkey& spec) {
    return MatchesSingleKey(keyval, state, spec, is_release);
  });
}

} // namespace vinput::ibus
