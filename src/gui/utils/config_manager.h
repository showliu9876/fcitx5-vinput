#pragma once

#include <QMutex>
#include <QObject>
#include <string>

#include "common/config/core_config_types.h"

namespace vinput::gui {

// UI-independent reactive owner of the GUI's in-memory CoreConfig snapshot.
// Reads return a copy of the cached state (loaded once on first access).
// Writes persist to disk, update the cached state, and emit only the section
// signals whose data actually changed (outside the mutex to avoid deadlocks).
class ConfigManager : public QObject {
  Q_OBJECT
public:
  static ConfigManager& Get();

  ConfigManager(const ConfigManager&) = delete;
  ConfigManager& operator=(const ConfigManager&) = delete;
  ConfigManager(ConfigManager&&) = delete;
  ConfigManager& operator=(ConfigManager&&) = delete;

  ~ConfigManager() override = default;

  CoreConfig Load();
  void ReloadFromDisk();
  // Reads directly from disk for optimistic-concurrency checks before saving dialogs.
  bool TryLoad(CoreConfig* config, std::string* error = nullptr);
  bool Save(const CoreConfig& config);

signals:
  void audioChanged();
  void previewChanged();
  void hotkeysChanged();
  void vadChanged();
  void hotwordsChanged();
  void asrChanged();
  void llmChanged();
  void scenesChanged();
  void clientsChanged();
  void configChanged();

private:
  ConfigManager() = default;

  struct SectionDiff {
    bool audio = false;
    bool preview = false;
    bool hotkeys = false;
    bool vad = false;
    bool hotwords = false;
    bool asr = false;
    bool llm = false;
    bool scenes = false;
    bool clients = false;

    [[nodiscard]] bool any() const noexcept {
      return audio || preview || hotkeys || vad || hotwords || asr || llm || scenes || clients;
    }
  };

  [[nodiscard]] static SectionDiff computeDiff(const CoreConfig& prev, const CoreConfig& next);
  void emitDiff(const SectionDiff& diff);

  QMutex mutex_;
  CoreConfig state_{};
  bool loaded_{false};
};

} // namespace vinput::gui
