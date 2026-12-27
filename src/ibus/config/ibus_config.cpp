#include "ibus/config/ibus_config.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <glib.h>
#include <ibus.h>
#include <ios>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "common/frontend/tap_hold.h"
#include "common/utils/path_utils.h"

namespace vinput::ibus {

namespace {

using vinput::frontend::TriggerMode;

constexpr const char* kConfigGroup = "Vinput";
constexpr guint kRelevantModMask =
    IBUS_CONTROL_MASK | IBUS_MOD1_MASK | IBUS_SHIFT_MASK | IBUS_SUPER_MASK;

constexpr const char* kDefaultConfigText =
    "# Vinput IBus configuration (Fcitx-style INI format)\n"
    "# TriggerMode: Tap | Hold | Both\n"
    "# Keys: space-separated X11/IBus key names (optional modifiers: Ctrl+, Alt+, Shift+, Super+)\n"
    "[Vinput]\n"
    "TriggerMode=Both\n"
    "TriggerKey=Alt_R\n"
    "CommandKey=Control_R\n"
    "MenuKey=Shift_R\n"
    "PagePrevKey=Page_Up KP_Page_Up\n"
    "PageNextKey=Page_Down KP_Page_Down\n";

std::string UpperAscii(std::string_view text) {
  std::string out(text);
  std::ranges::transform(out, out.begin(),
                         [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
  return out;
}

std::string_view TrimAscii(std::string_view text) {
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
    text.remove_prefix(1);
  }
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
    text.remove_suffix(1);
  }
  return text;
}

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

guint NormalizeModState(guint state) noexcept {
  guint normalized = state & kRelevantModMask;
  if ((state & IBUS_MOD4_MASK) != 0) {
    normalized |= IBUS_SUPER_MASK;
  }
  return normalized;
}

guint ParseModifierToken(std::string_view token) noexcept {
  static constexpr std::array<std::pair<std::string_view, guint>, 7> kModTable = {{
      {"CTRL", IBUS_CONTROL_MASK},
      {"CONTROL", IBUS_CONTROL_MASK},
      {"ALT", IBUS_MOD1_MASK},
      {"MOD1", IBUS_MOD1_MASK},
      {"SHIFT", IBUS_SHIFT_MASK},
      {"SUPER", IBUS_SUPER_MASK},
      {"META", IBUS_SUPER_MASK},
  }};
  const std::string upper = UpperAscii(token);
  for (const auto& [name, mask] : kModTable) {
    if (upper == name) {
      return mask;
    }
  }
  return 0;
}

std::string NormalizeKeyAlias(std::string_view token) {
  static constexpr std::array<std::pair<std::string_view, std::string_view>, 10> kAliasTable = {{
      {"RALT", "Alt_R"},
      {"LALT", "Alt_L"},
      {"RCTRL", "Control_R"},
      {"LCTRL", "Control_L"},
      {"RSHIFT", "Shift_R"},
      {"LSHIFT", "Shift_L"},
      {"PGUP", "Page_Up"},
      {"PGDN", "Page_Down"},
      {"KPPGUP", "KP_Page_Up"},
      {"KPPGDOWN", "KP_Page_Down"},
  }};
  const std::string upper = UpperAscii(token);
  for (const auto& [alias, canonical] : kAliasTable) {
    if (upper == alias) {
      return std::string(canonical);
    }
  }
  return std::string(token);
}

KeySpec ParseSingleKeySpec(std::string_view token) {
  KeySpec spec;
  std::size_t start = 0;
  std::string_view key_part;
  while (start <= token.size()) {
    const std::size_t plus = token.find('+', start);
    const std::string_view part =
        (plus == std::string_view::npos) ? token.substr(start) : token.substr(start, plus - start);
    if (plus == std::string_view::npos) {
      key_part = part;
      break;
    }
    spec.modifiers |= ParseModifierToken(part);
    start = plus + 1;
  }
  if (key_part.empty()) {
    return spec;
  }
  const std::string normalized = NormalizeKeyAlias(key_part);
  spec.keyval = ibus_keyval_from_name(normalized.c_str());
  return spec;
}

std::vector<KeySpec> ParseKeyList(std::string_view value) {
  std::vector<KeySpec> result;
  std::istringstream iss{std::string(value)};
  std::string token;
  while (iss >> token) {
    const KeySpec spec = ParseSingleKeySpec(token);
    if (spec.keyval != IBUS_KEY_VoidSymbol && spec.keyval != 0) {
      result.push_back(spec);
    }
  }
  return result;
}

TriggerMode ParseTriggerMode(std::string_view value) {
  const std::string upper = UpperAscii(TrimAscii(value));
  if (upper == "TAP") {
    return TriggerMode::Tap;
  }
  if (upper == "HOLD") {
    return TriggerMode::Hold;
  }
  return TriggerMode::Both;
}

void ApplyIniEntry(IbusConfig* config, std::string_view key, std::string_view value) {
  if (key == "TriggerMode") {
    config->trigger_mode = ParseTriggerMode(value);
    return;
  }
  if (key == "TriggerKey") {
    config->trigger_keys = ParseKeyList(value);
    return;
  }
  if (key == "CommandKey") {
    config->command_keys = ParseKeyList(value);
    return;
  }
  if (key == "MenuKey") {
    config->menu_keys = ParseKeyList(value);
    return;
  }
  if (key == "PagePrevKey") {
    config->page_prev_keys = ParseKeyList(value);
    return;
  }
  if (key == "PageNextKey") {
    config->page_next_keys = ParseKeyList(value);
  }
}

IbusConfig ParseIbusConfigFile(const std::filesystem::path& path) {
  IbusConfig config = MakeDefaultIbusConfig();
  std::ifstream input(path);
  if (!input.is_open()) {
    return config;
  }

  bool in_section = false;
  std::string line;
  while (std::getline(input, line)) {
    const std::string_view trimmed = TrimAscii(line);
    if (trimmed.empty() || trimmed.front() == '#' || trimmed.front() == ';') {
      continue;
    }
    if (trimmed.front() == '[' && trimmed.back() == ']') {
      const std::string_view section = TrimAscii(trimmed.substr(1, trimmed.size() - 2));
      in_section = (section == kConfigGroup);
      continue;
    }
    if (!in_section) {
      continue;
    }
    const std::size_t eq = trimmed.find('=');
    if (eq == std::string_view::npos) {
      continue;
    }
    const std::string_view key = TrimAscii(trimmed.substr(0, eq));
    const std::string_view val = TrimAscii(trimmed.substr(eq + 1));
    ApplyIniEntry(&config, key, val);
  }
  return config;
}

bool MatchesSingleKey(guint keyval, guint state, const KeySpec& spec, bool is_release) noexcept {
  if (spec.keyval == IBUS_KEY_VoidSymbol || spec.keyval == 0 || keyval != spec.keyval) {
    return false;
  }
  guint clean_state = NormalizeModState(state);
  if (is_release && IsModifierKeyval(keyval)) {
    clean_state &= ~ModifierMaskForKeyval(keyval);
  }
  return clean_state == NormalizeModState(spec.modifiers);
}

} // namespace

std::filesystem::path IbusConfigPath() {
  return vinput::path::VinputConfigDir() / "ibus.conf";
}

IbusConfig MakeDefaultIbusConfig() {
  IbusConfig config;
  config.trigger_mode = TriggerMode::Both;
  config.trigger_keys = {KeySpec{.keyval = IBUS_KEY_Alt_R, .modifiers = 0}};
  config.command_keys = {KeySpec{.keyval = IBUS_KEY_Control_R, .modifiers = 0}};
  config.menu_keys = {KeySpec{.keyval = IBUS_KEY_Shift_R, .modifiers = 0}};
  config.page_prev_keys = {
      KeySpec{.keyval = IBUS_KEY_Page_Up, .modifiers = 0},
      KeySpec{.keyval = IBUS_KEY_KP_Page_Up, .modifiers = 0},
  };
  config.page_next_keys = {
      KeySpec{.keyval = IBUS_KEY_Page_Down, .modifiers = 0},
      KeySpec{.keyval = IBUS_KEY_KP_Page_Down, .modifiers = 0},
  };
  return config;
}

void EnsureDefaultIbusConfigFile() {
  const std::filesystem::path path = IbusConfigPath();
  std::error_code ec;
  if (std::filesystem::exists(path, ec)) {
    return;
  }
  std::filesystem::create_directories(path.parent_path(), ec);
  if (ec) {
    return;
  }
  std::ofstream out(path, std::ios::out | std::ios::trunc);
  if (out.is_open()) {
    out << kDefaultConfigText;
  }
}

void ReloadIbusConfigIfChanged(IbusConfig* config, std::filesystem::file_time_type* last_mtime,
                               bool* has_loaded) {
  if (config == nullptr || last_mtime == nullptr || has_loaded == nullptr) {
    return;
  }
  const std::filesystem::path path = IbusConfigPath();
  std::error_code ec;
  const auto mtime = std::filesystem::last_write_time(path, ec);
  if (ec) {
    if (!*has_loaded) {
      *config = MakeDefaultIbusConfig();
      *has_loaded = true;
    }
    return;
  }
  if (*has_loaded && mtime == *last_mtime) {
    return;
  }
  *config = ParseIbusConfigFile(path);
  *last_mtime = mtime;
  *has_loaded = true;
}

bool IsModifierKeyval(guint keyval) noexcept {
  return ModifierMaskForKeyval(keyval) != 0;
}

bool IsPureModifierPress(guint keyval, guint state) noexcept {
  return IsModifierKeyval(keyval) && NormalizeModState(state) == 0;
}

bool MatchesHotkey(guint keyval, guint state, const std::vector<KeySpec>& keys,
                   bool is_release) noexcept {
  return std::ranges::any_of(
      keys, [&](const KeySpec& spec) { return MatchesSingleKey(keyval, state, spec, is_release); });
}

} // namespace vinput::ibus
