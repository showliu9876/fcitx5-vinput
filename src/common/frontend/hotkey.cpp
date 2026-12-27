#include "common/frontend/hotkey.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

namespace vinput::frontend {

namespace {

std::string_view TrimAscii(std::string_view text) noexcept {
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
    text.remove_prefix(1);
  }
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
    text.remove_suffix(1);
  }
  return text;
}

std::string ToLowerAscii(std::string_view text) {
  std::string out(text);
  std::ranges::transform(out, out.begin(),
                         [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return out;
}

std::uint8_t ParseModifierBit(std::string_view token) {
  const std::string lower = ToLowerAscii(TrimAscii(token));
  if (lower == "ctrl" || lower == "control") {
    return HotkeyModifier::kControl;
  }
  if (lower == "alt") {
    return HotkeyModifier::kAlt;
  }
  if (lower == "shift") {
    return HotkeyModifier::kShift;
  }
  if (lower == "super" || lower == "meta") {
    return HotkeyModifier::kSuper;
  }
  return HotkeyModifier::kNone;
}

std::string_view FriendlyKeysymName(std::string_view xkb_name) noexcept {
  if (xkb_name == "Prior") {
    return "Page_Up";
  }
  if (xkb_name == "Next") {
    return "Page_Down";
  }
  if (xkb_name == "KP_Prior") {
    return "KP_Page_Up";
  }
  if (xkb_name == "KP_Next") {
    return "KP_Page_Down";
  }
  return xkb_name;
}

std::uint8_t ModifierBitForKeysym(std::uint32_t keysym) noexcept {
  switch (keysym) {
  case XKB_KEY_Shift_L:
  case XKB_KEY_Shift_R:
    return HotkeyModifier::kShift;
  case XKB_KEY_Control_L:
  case XKB_KEY_Control_R:
    return HotkeyModifier::kControl;
  case XKB_KEY_Alt_L:
  case XKB_KEY_Alt_R:
  case XKB_KEY_Meta_L:
  case XKB_KEY_Meta_R:
    return HotkeyModifier::kAlt;
  case XKB_KEY_Super_L:
  case XKB_KEY_Super_R:
    return HotkeyModifier::kSuper;
  default:
    return HotkeyModifier::kNone;
  }
}

} // namespace

bool IsModifierKeysym(std::uint32_t keysym) noexcept {
  switch (keysym) {
  case XKB_KEY_Shift_L:
  case XKB_KEY_Shift_R:
  case XKB_KEY_Control_L:
  case XKB_KEY_Control_R:
  case XKB_KEY_Alt_L:
  case XKB_KEY_Alt_R:
  case XKB_KEY_Meta_L:
  case XKB_KEY_Meta_R:
  case XKB_KEY_Super_L:
  case XKB_KEY_Super_R:
  case XKB_KEY_Hyper_L:
  case XKB_KEY_Hyper_R:
    return true;
  default:
    return false;
  }
}

std::optional<ParsedHotkey> ParseHotkey(std::string_view spec) {
  const std::string_view trimmed = TrimAscii(spec);
  if (trimmed.empty()) {
    return std::nullopt;
  }

  std::uint8_t modifiers = HotkeyModifier::kNone;
  std::size_t start = 0;
  std::string_view key_part;
  while (start <= trimmed.size()) {
    const std::size_t plus = trimmed.find('+', start);
    if (plus == std::string_view::npos) {
      key_part = TrimAscii(trimmed.substr(start));
      break;
    }
    const std::uint8_t bit = ParseModifierBit(trimmed.substr(start, plus - start));
    if (bit == HotkeyModifier::kNone) {
      return std::nullopt;
    }
    modifiers |= bit;
    start = plus + 1;
  }

  if (key_part.empty()) {
    return std::nullopt;
  }
  const std::string key_name(key_part);
  const xkb_keysym_t sym = xkb_keysym_from_name(key_name.c_str(), XKB_KEYSYM_NO_FLAGS);
  if (sym == XKB_KEY_NoSymbol) {
    return std::nullopt;
  }

  return ParsedHotkey{
      .keysym = static_cast<std::uint32_t>(sym),
      .modifiers = modifiers,
  };
}

std::string FormatHotkey(std::uint32_t keysym, std::uint8_t modifiers) {
  char name_buf[64] = {};
  if (keysym == XKB_KEY_NoSymbol ||
      xkb_keysym_get_name(static_cast<xkb_keysym_t>(keysym), name_buf, sizeof(name_buf)) <= 0) {
    return {};
  }

  const auto effective_mods = static_cast<std::uint8_t>(modifiers & ~ModifierBitForKeysym(keysym));
  std::string out;
  if ((effective_mods & HotkeyModifier::kControl) != 0) {
    out += "Control+";
  }
  if ((effective_mods & HotkeyModifier::kAlt) != 0) {
    out += "Alt+";
  }
  if ((effective_mods & HotkeyModifier::kShift) != 0) {
    out += "Shift+";
  }
  if ((effective_mods & HotkeyModifier::kSuper) != 0) {
    out += "Super+";
  }
  out.append(FriendlyKeysymName(name_buf));
  return out;
}

std::vector<ParsedHotkey> ParseHotkeyList(const std::vector<std::string>& specs) {
  std::vector<ParsedHotkey> result;
  result.reserve(specs.size());
  for (const auto& spec : specs) {
    if (const auto parsed = ParseHotkey(spec)) {
      result.push_back(*parsed);
    }
  }
  return result;
}

std::optional<std::string> NormalizeHotkeySpec(std::string_view spec) {
  const auto parsed = ParseHotkey(spec);
  if (!parsed.has_value()) {
    return std::nullopt;
  }
  std::string formatted = FormatHotkey(parsed->keysym, parsed->modifiers);
  if (formatted.empty()) {
    return std::nullopt;
  }
  return formatted;
}

} // namespace vinput::frontend
