#include "fcitx4/config/fcitx4_config.h"

#include <algorithm>
#include <cstdint>
#include <fcitx-config/hotkey.h>
#include <vector>

#include "common/frontend/hotkey.h"
#include "common/frontend/tap_hold.h"

namespace vinput::fcitx4 {

namespace {

namespace HotkeyModifier = vinput::frontend::HotkeyModifier;
using vinput::frontend::ParsedHotkey;

constexpr unsigned int kRelevantModMask = FcitxKeyState_Ctrl_Alt_Shift | FcitxKeyState_Super;

std::uint8_t ToHotkeyModifiers(unsigned int state) noexcept {
  std::uint8_t mods = HotkeyModifier::kNone;
  if ((state & FcitxKeyState_Ctrl) != 0) {
    mods |= HotkeyModifier::kControl;
  }
  if ((state & FcitxKeyState_Alt) != 0) {
    mods |= HotkeyModifier::kAlt;
  }
  if ((state & FcitxKeyState_Shift) != 0) {
    mods |= HotkeyModifier::kShift;
  }
  if ((state & FcitxKeyState_Super) != 0) {
    mods |= HotkeyModifier::kSuper;
  }
  return mods;
}

unsigned int ToFcitxState(std::uint8_t mods) noexcept {
  unsigned int state = 0;
  if ((mods & HotkeyModifier::kControl) != 0) {
    state |= FcitxKeyState_Ctrl;
  }
  if ((mods & HotkeyModifier::kAlt) != 0) {
    state |= FcitxKeyState_Alt;
  }
  if ((mods & HotkeyModifier::kShift) != 0) {
    state |= FcitxKeyState_Shift;
  }
  if ((mods & HotkeyModifier::kSuper) != 0) {
    state |= FcitxKeyState_Super;
  }
  return state;
}

std::vector<ParsedHotkey> NormalizeForFcitx4(std::vector<ParsedHotkey> keys) {
  for (auto& hk : keys) {
    FcitxKeySym norm_sym = FcitxKey_None;
    unsigned int norm_state = 0;
    FcitxHotkeyGetKey(static_cast<FcitxKeySym>(hk.keysym), ToFcitxState(hk.modifiers), &norm_sym,
                      &norm_state);
    hk.keysym = static_cast<std::uint32_t>(norm_sym);
    hk.modifiers = ToHotkeyModifiers(norm_state);
  }
  return keys;
}

bool MatchesSingleHotkey(FcitxKeySym sym, unsigned int state, const ParsedHotkey& hk,
                         bool is_release) noexcept {
  if (hk.keysym == 0 || static_cast<std::uint32_t>(sym) != hk.keysym) {
    return false;
  }
  unsigned int clean_state = state & kRelevantModMask;
  if (is_release && IsModifierKeySym(sym)) {
    clean_state &= ~FcitxHotkeyModifierToState(sym);
  }
  return ToHotkeyModifiers(clean_state) == hk.modifiers;
}

} // namespace

void ApplyHotkeys(VinputConfig* cfg, const CoreConfig::Hotkeys& hotkeys) {
  if (cfg == nullptr) {
    return;
  }
  cfg->trigger_mode = vinput::frontend::ParseTriggerMode(hotkeys.triggerMode);
  cfg->trigger_key = NormalizeForFcitx4(vinput::frontend::ParseHotkeyList(hotkeys.triggerKeys));
  cfg->command_key = NormalizeForFcitx4(vinput::frontend::ParseHotkeyList(hotkeys.commandKeys));
  cfg->menu_key = NormalizeForFcitx4(vinput::frontend::ParseHotkeyList(hotkeys.menuKeys));
  cfg->page_prev_key = NormalizeForFcitx4(vinput::frontend::ParseHotkeyList(hotkeys.pagePrevKeys));
  cfg->page_next_key = NormalizeForFcitx4(vinput::frontend::ParseHotkeyList(hotkeys.pageNextKeys));
}

bool IsModifierKeySym(FcitxKeySym sym) noexcept {
  return vinput::frontend::IsModifierKeysym(static_cast<std::uint32_t>(sym));
}

bool IsPureModifierPress(FcitxKeySym sym, unsigned int state) noexcept {
  return IsModifierKeySym(sym) && (state & kRelevantModMask) == 0;
}

bool MatchesHotkey(FcitxKeySym sym, unsigned int state, const std::vector<ParsedHotkey>& hotkeys,
                   bool is_release) noexcept {
  return std::ranges::any_of(hotkeys, [&](const ParsedHotkey& hk) {
    return MatchesSingleHotkey(sym, state, hk, is_release);
  });
}

} // namespace vinput::fcitx4
