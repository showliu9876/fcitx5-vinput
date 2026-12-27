#include "fcitx4/config/fcitx4_config.h"

#include <cerrno>
#include <cstdio>
#include <fcitx-config/xdg.h>
#include <memory>

namespace vinput::fcitx4 {

namespace {

using vinput::frontend::TriggerMode;

constexpr const char* kConfigDescFile = "fcitx-vinput.desc";
constexpr const char* kConfigUserFile = "fcitx-vinput.config";
constexpr unsigned int kRelevantModMask = FcitxKeyState_Ctrl_Alt_Shift | FcitxKeyState_Super;

struct FileCloser {
  void operator()(std::FILE* fp) const noexcept {
    if (fp) {
      std::fclose(fp);
    }
  }
};

struct ConfigDescDeleter {
  void operator()(FcitxConfigFileDesc* desc) const noexcept {
    if (desc) {
      FcitxConfigFreeConfigFileDesc(desc);
    }
  }
};

using FilePtr = std::unique_ptr<std::FILE, FileCloser>;
using ConfigDescPtr = std::unique_ptr<FcitxConfigFileDesc, ConfigDescDeleter>;

FcitxConfigFileDesc* GetConfigDesc() {
  static ConfigDescPtr desc;
  if (!desc) {
    FilePtr fp(FcitxXDGGetFileWithPrefix("configdesc", kConfigDescFile, "r", nullptr));
    if (!fp) {
      return nullptr;
    }
    desc.reset(FcitxConfigParseConfigFileDescFp(fp.get()));
  }
  return desc.get();
}

void BindConfigValues(VinputConfig* cfg, FcitxConfigFile* cfile) {
  if (cfg->gconfig.configFile) {
    FcitxConfigFreeConfigFile(cfg->gconfig.configFile);
  }
  cfg->gconfig.configFile = cfile;
  FcitxConfigBindValue(cfile, "Vinput", "TriggerMode", &cfg->trigger_mode, nullptr, nullptr);
  FcitxConfigBindValue(cfile, "Vinput", "TriggerKey", cfg->trigger_key, nullptr, nullptr);
  FcitxConfigBindValue(cfile, "Vinput", "CommandKey", cfg->command_key, nullptr, nullptr);
  FcitxConfigBindValue(cfile, "Vinput", "MenuKey", cfg->menu_key, nullptr, nullptr);
  FcitxConfigBindValue(cfile, "Vinput", "PagePrevKey", cfg->page_prev_key, nullptr, nullptr);
  FcitxConfigBindValue(cfile, "Vinput", "PageNextKey", cfg->page_next_key, nullptr, nullptr);
}

void FreeHotkeyArray(FcitxHotkey hotkeys[2]) {
  FcitxHotkeyFree(hotkeys);
  hotkeys[0] = {};
  hotkeys[1] = {};
}

bool MatchesSingleHotkey(FcitxKeySym sym, unsigned int state, const FcitxHotkey& hk,
                         bool is_release) noexcept {
  if (hk.sym == 0 || sym != hk.sym) {
    return false;
  }
  unsigned int clean_state = state & kRelevantModMask;
  if (is_release && IsModifierKeySym(sym)) {
    clean_state &= ~FcitxHotkeyModifierToState(sym);
  }
  return clean_state == (hk.state & kRelevantModMask);
}

} // namespace

VinputConfig::~VinputConfig() {
  FreeConfig(this);
}

TriggerMode VinputConfig::Mode() const noexcept {
  if (trigger_mode == static_cast<int>(TriggerMode::Tap)) {
    return TriggerMode::Tap;
  }
  if (trigger_mode == static_cast<int>(TriggerMode::Hold)) {
    return TriggerMode::Hold;
  }
  return TriggerMode::Both;
}

void InitDefaultConfig(VinputConfig* cfg) {
  if (!cfg) {
    return;
  }
  FreeConfig(cfg);
  cfg->trigger_mode = static_cast<int>(TriggerMode::Both);
  FcitxHotkeySetKey("RALT", cfg->trigger_key);
  FcitxHotkeySetKey("RCTRL", cfg->command_key);
  FcitxHotkeySetKey("RSHIFT", cfg->menu_key);
  FcitxHotkeySetKey("PGUP KPPGUP", cfg->page_prev_key);
  FcitxHotkeySetKey("PGDN KPPGDOWN", cfg->page_next_key);
}

bool LoadConfig(VinputConfig* cfg) {
  if (!cfg) {
    return false;
  }
  InitDefaultConfig(cfg);
  FcitxConfigFileDesc* desc = GetConfigDesc();
  if (!desc) {
    return false;
  }

  FilePtr fp(FcitxXDGGetFileUserWithPrefix("conf", kConfigUserFile, "r", nullptr));
  const bool missing = (!fp && errno == ENOENT);
  FcitxConfigFile* cfile = FcitxConfigParseConfigFileFp(fp.get(), desc);
  if (!cfile) {
    return false;
  }
  BindConfigValues(cfg, cfile);
  FcitxConfigBindSync(&cfg->gconfig);
  if (missing) {
    SaveConfig(cfg);
  }
  return true;
}

void SaveConfig(VinputConfig* cfg) {
  if (!cfg || !cfg->gconfig.configFile) {
    return;
  }
  FcitxConfigFileDesc* desc = GetConfigDesc();
  if (!desc) {
    return;
  }
  FilePtr fp(FcitxXDGGetFileUserWithPrefix("conf", kConfigUserFile, "w", nullptr));
  if (!fp) {
    return;
  }
  FcitxConfigSaveConfigFileFp(fp.get(), &cfg->gconfig, desc);
}

void FreeConfig(VinputConfig* cfg) {
  if (!cfg) {
    return;
  }
  if (cfg->gconfig.configFile) {
    FcitxConfigFreeConfigFile(cfg->gconfig.configFile);
    cfg->gconfig.configFile = nullptr;
  }
  FreeHotkeyArray(cfg->trigger_key);
  FreeHotkeyArray(cfg->command_key);
  FreeHotkeyArray(cfg->menu_key);
  FreeHotkeyArray(cfg->page_prev_key);
  FreeHotkeyArray(cfg->page_next_key);
}

bool IsModifierKeySym(FcitxKeySym sym) noexcept {
  return sym == FcitxKey_Control_L || sym == FcitxKey_Control_R || sym == FcitxKey_Alt_L ||
         sym == FcitxKey_Alt_R || sym == FcitxKey_Shift_L || sym == FcitxKey_Shift_R ||
         sym == FcitxKey_Super_L || sym == FcitxKey_Super_R || sym == FcitxKey_Meta_L ||
         sym == FcitxKey_Meta_R;
}

bool IsPureModifierPress(FcitxKeySym sym, unsigned int state) noexcept {
  return IsModifierKeySym(sym) && (state & kRelevantModMask) == 0;
}

bool MatchesHotkey(FcitxKeySym sym, unsigned int state, const FcitxHotkey hotkeys[2],
                   bool is_release) noexcept {
  if (!hotkeys) {
    return false;
  }
  return MatchesSingleHotkey(sym, state, hotkeys[0], is_release) ||
         MatchesSingleHotkey(sym, state, hotkeys[1], is_release);
}

} // namespace vinput::fcitx4
