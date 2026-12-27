#include "fcitx4/input/key_filter.h"

#include "common/frontend/tap_hold.h"

#include "fcitx4/config/fcitx4_config.h"
#include "fcitx4/core/vinput_module.h"
#include "fcitx4/menu/menu_view.h"

namespace vinput::fcitx4 {

namespace {

using vinput::dbus::Status;
using vinput::frontend::EvaluateTapHoldTiming;
using vinput::frontend::TapHoldAction;
using vinput::frontend::TriggerMode;

boolean HandleVoiceKeyPress(VinputModule* mod, ActiveHotkey hotkey, FcitxKeySym sym,
                            unsigned int state, INPUT_RETURN_VALUE* ret_val) {
  if (!mod || !mod->dbus_client) {
    return false;
  }
  if (mod->hotkey_held) {
    *ret_val = IRV_DO_NOTHING;
    return true;
  }
  if (mod->status == Status::Starting || mod->status == Status::Recording) {
    if (mod->active_hotkey == hotkey) {
      StopCurrentRecording(mod);
    }
    *ret_val = IRV_DO_NOTHING;
    return true;
  }
  if (!IsActiveStatus(mod->status)) {
    mod->hotkey_held = true;
    mod->active_hotkey = hotkey;
    mod->active_hotkey_sym = sym;
    mod->press_time = SteadyClock::now();
    if (mod->config.trigger_mode == TriggerMode::Tap) {
      mod->tap_pending_start = true;
      if (IsPureModifierPress(sym, state)) {
        return false;
      }
      *ret_val = IRV_DO_NOTHING;
      return true;
    }
    StartNewRecording(mod, hotkey);
  }
  *ret_val = IRV_DO_NOTHING;
  return true;
}

boolean HandleVoiceKeyRelease(VinputModule* mod, ActiveHotkey hotkey, INPUT_RETURN_VALUE* ret_val) {
  if (!mod || !mod->hotkey_held || mod->active_hotkey != hotkey) {
    return false;
  }
  mod->hotkey_held = false;
  mod->active_hotkey_sym = FcitxKey_None;
  const bool start_on_tap = mod->tap_pending_start;
  mod->tap_pending_start = false;

  const auto action =
      EvaluateTapHoldTiming(mod->config.trigger_mode, SteadyClock::now() - mod->press_time);
  if (action == TapHoldAction::TapToggle && start_on_tap && !IsActiveStatus(mod->status)) {
    StartNewRecording(mod, hotkey);
  } else if (action == TapHoldAction::HoldStop &&
             (mod->status == Status::Starting || mod->status == Status::Recording)) {
    StopCurrentRecording(mod);
  }
  *ret_val = IRV_DO_NOTHING;
  return true;
}

boolean HandleMenuTriggerPress(VinputModule* mod, FcitxKeySym sym, unsigned int state,
                               INPUT_RETURN_VALUE* ret_val) {
  if (IsPureModifierPress(sym, state)) {
    mod->menu_key_pending = !IsActiveStatus(mod->status);
    return false;
  }
  if (!IsActiveStatus(mod->status)) {
    OpenPaletteMenu(mod);
    *ret_val = IRV_DO_NOTHING;
    return true;
  }
  return false;
}

boolean HandleSessionInterruptKey(VinputModule* mod, FcitxKeySym sym, INPUT_RETURN_VALUE* ret_val) {
  if (mod->tap_pending_start) {
    mod->ResetHotkeyState();
    return false;
  }
  if (sym == FcitxKey_Escape && (mod->owns_session || mod->hotkey_held)) {
    CancelActiveSession(mod, false, true);
    *ret_val = IRV_DO_NOTHING;
    return true;
  }
  if (mod->hotkey_held) {
    CancelActiveSession(mod, false, true);
    return false;
  }
  if ((sym == FcitxKey_Return || sym == FcitxKey_KP_Enter) && mod->owns_session &&
      !mod->command_mode && mod->status == Status::Postprocessing) {
    CancelActiveSession(mod, true, true);
    *ret_val = IRV_DO_NOTHING;
    return true;
  }
  return false;
}

} // namespace

boolean OnPreInputFilter(void* arg, FcitxKeySym sym, unsigned int state,
                         INPUT_RETURN_VALUE* ret_val) {
  auto* mod = static_cast<VinputModule*>(arg);
  if (!mod) {
    return false;
  }
  if (mod->menu_mode != MenuMode::None) {
    return HandleMenuKey(mod, sym, state, ret_val);
  }
  if (MatchesHotkey(sym, state, mod->config.menu_key, false)) {
    return HandleMenuTriggerPress(mod, sym, state, ret_val);
  }
  mod->menu_key_pending = false;

  if (MatchesHotkey(sym, state, mod->config.trigger_key, false)) {
    return HandleVoiceKeyPress(mod, ActiveHotkey::Trigger, sym, state, ret_val);
  }
  if (MatchesHotkey(sym, state, mod->config.command_key, false)) {
    return HandleVoiceKeyPress(mod, ActiveHotkey::Command, sym, state, ret_val);
  }
  return HandleSessionInterruptKey(mod, sym, ret_val);
}

boolean OnPreReleaseInputFilter(void* arg, FcitxKeySym sym, unsigned int state,
                                INPUT_RETURN_VALUE* ret_val) {
  auto* mod = static_cast<VinputModule*>(arg);
  if (!mod) {
    return false;
  }
  if (mod->menu_mode != MenuMode::None) {
    if (mod->menu_key_pending && MatchesHotkey(sym, state, mod->config.menu_key, true)) {
      CloseMenu(mod);
      *ret_val = IRV_DO_NOTHING;
      return true;
    }
    return false;
  }
  if (MatchesHotkey(sym, state, mod->config.menu_key, true)) {
    if (mod->menu_key_pending && !IsActiveStatus(mod->status)) {
      mod->menu_key_pending = false;
      OpenPaletteMenu(mod);
      *ret_val = IRV_DO_NOTHING;
      return true;
    }
    mod->menu_key_pending = false;
    return false;
  }
  if (mod->hotkey_held && mod->active_hotkey_sym != FcitxKey_None &&
      sym == mod->active_hotkey_sym) {
    return HandleVoiceKeyRelease(mod, mod->active_hotkey, ret_val);
  }
  if (MatchesHotkey(sym, state, mod->config.trigger_key, true)) {
    return HandleVoiceKeyRelease(mod, ActiveHotkey::Trigger, ret_val);
  }
  if (MatchesHotkey(sym, state, mod->config.command_key, true)) {
    return HandleVoiceKeyRelease(mod, ActiveHotkey::Command, ret_val);
  }
  return false;
}

} // namespace vinput::fcitx4
