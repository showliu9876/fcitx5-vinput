#include "gui/utils/config_manager.h"

#include <QMutexLocker>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "common/config/core_config.h"
#include "common/config/core_config_types.h"
#include "common/json/json_access.h"
#include "common/scene/postprocess_scene.h"
#include "common/utils/path_utils.h"

namespace vinput::gui {

namespace {

bool SameDouble(double lhs, double rhs) noexcept {
  return std::abs(lhs - rhs) <= 1e-9;
}

bool SameAudio(const CoreConfig& a, const CoreConfig& b) noexcept {
  return a.global.captureDevice == b.global.captureDevice &&
         a.global.duckOutputWhileRecording == b.global.duckOutputWhileRecording &&
         SameDouble(a.global.duckOutputVolume, b.global.duckOutputVolume) &&
         a.asr.normalizeAudio == b.asr.normalizeAudio &&
         SameDouble(a.asr.inputGain, b.asr.inputGain);
}

bool SameVad(const CoreConfig& a, const CoreConfig& b) noexcept {
  return a.asr.vad.enabled == b.asr.vad.enabled &&
         SameDouble(a.asr.vad.threshold, b.asr.vad.threshold) &&
         SameDouble(a.asr.vad.minSpeechDuration, b.asr.vad.minSpeechDuration) &&
         SameDouble(a.asr.vad.minSilenceDuration, b.asr.vad.minSilenceDuration) &&
         a.asr.vad.speechPadMs == b.asr.vad.speechPadMs;
}

std::vector<std::string> ExtractHotwordsFiles(const CoreConfig& cfg) {
  std::vector<std::string> files;
  for (const auto& prov : cfg.asr.providers) {
    if (const auto* local = std::get_if<LocalAsrProvider>(&prov)) {
      files.push_back(local->hotwordsFile);
    }
  }
  return files;
}

bool SameHotwords(const CoreConfig& a, const CoreConfig& b) {
  return ExtractHotwordsFiles(a) == ExtractHotwordsFiles(b);
}

bool SameAsrProvider(const AsrProvider& a, const AsrProvider& b) {
  if (a.index() != b.index()) {
    return false;
  }
  if (const auto* la = std::get_if<LocalAsrProvider>(&a)) {
    const auto* lb = std::get_if<LocalAsrProvider>(&b);
    return la->id == lb->id && la->timeoutMs == lb->timeoutMs && la->model == lb->model &&
           la->hotwordsFile == lb->hotwordsFile;
  }
  const auto* ca = std::get_if<CommandAsrProvider>(&a);
  const auto* cb = std::get_if<CommandAsrProvider>(&b);
  return ca->id == cb->id && ca->timeoutMs == cb->timeoutMs && ca->command == cb->command &&
         ca->args == cb->args && ca->env == cb->env;
}

bool SameAsr(const CoreConfig& a, const CoreConfig& b) {
  return a.asr.activeProvider == b.asr.activeProvider &&
         std::ranges::equal(a.asr.providers, b.asr.providers, SameAsrProvider);
}

bool SameLlmProvider(const LlmProvider& a, const LlmProvider& b) {
  return a.id == b.id && a.base_url == b.base_url && a.api_key == b.api_key &&
         a.json_object == b.json_object &&
         vinput::json::ToText(a.extra_body) == vinput::json::ToText(b.extra_body);
}

bool SameLlmAdapter(const LlmAdapter& a, const LlmAdapter& b) {
  return a.id == b.id && a.command == b.command && a.args == b.args && a.env == b.env;
}

bool SameLlm(const CoreConfig& a, const CoreConfig& b) {
  return std::ranges::equal(a.llm.providers, b.llm.providers, SameLlmProvider) &&
         std::ranges::equal(a.llm.adapters, b.llm.adapters, SameLlmAdapter);
}

bool SameSceneDef(const vinput::scene::Definition& a, const vinput::scene::Definition& b) {
  return a.id == b.id && a.label == b.label && a.prompt == b.prompt &&
         a.provider_id == b.provider_id && a.model == b.model &&
         a.llm_max_candidates == b.llm_max_candidates && a.timeout_ms == b.timeout_ms &&
         a.context_lines == b.context_lines && a.raw_cand == b.raw_cand &&
         a.raw_prev == b.raw_prev && a.builtin == b.builtin;
}

bool SameScenes(const CoreConfig& a, const CoreConfig& b) {
  return a.scenes.activeScene == b.scenes.activeScene &&
         std::ranges::equal(a.scenes.definitions, b.scenes.definitions, SameSceneDef);
}

bool SameClientSpec(const ClientSpec& a, const ClientSpec& b) {
  return a.id == b.id && a.command == b.command && a.args == b.args && a.env == b.env &&
         a.autoStart == b.autoStart;
}

bool SameClients(const CoreConfig& a, const CoreConfig& b) {
  return std::ranges::equal(a.triggers, b.triggers, SameClientSpec) &&
         std::ranges::equal(a.receivers, b.receivers, SameClientSpec);
}

} // namespace

ConfigManager& ConfigManager::Get() {
  static ConfigManager instance;
  return instance;
}

ConfigManager::SectionDiff ConfigManager::computeDiff(const CoreConfig& prev,
                                                      const CoreConfig& next) {
  return SectionDiff{
      .audio = !SameAudio(prev, next),
      .preview = prev.preview != next.preview,
      .hotkeys = prev.hotkeys != next.hotkeys,
      .vad = !SameVad(prev, next),
      .hotwords = !SameHotwords(prev, next),
      .asr = !SameAsr(prev, next),
      .llm = !SameLlm(prev, next),
      .scenes = !SameScenes(prev, next),
      .clients = !SameClients(prev, next),
  };
}

void ConfigManager::emitDiff(const SectionDiff& diff) {
  if (diff.audio) {
    emit audioChanged();
  }
  if (diff.preview) {
    emit previewChanged();
  }
  if (diff.hotkeys) {
    emit hotkeysChanged();
  }
  if (diff.vad) {
    emit vadChanged();
  }
  if (diff.hotwords) {
    emit hotwordsChanged();
  }
  if (diff.asr) {
    emit asrChanged();
  }
  if (diff.llm) {
    emit llmChanged();
  }
  if (diff.scenes) {
    emit scenesChanged();
  }
  if (diff.clients) {
    emit clientsChanged();
  }
  if (diff.any()) {
    emit configChanged();
  }
}

CoreConfig ConfigManager::Load() {
  const QMutexLocker locker(&mutex_);
  // Pure read backed by LoadCoreConfig()'s (mtime, size) stat cache.
  // Never emit UI refresh signals here so Save flows cannot clobber drafts.
  CoreConfig current = LoadCoreConfig();
  if (!loaded_) {
    state_ = current;
    loaded_ = true;
  }
  return current;
}

void ConfigManager::ReloadFromDisk() {
  SectionDiff diff;
  {
    const QMutexLocker locker(&mutex_);
    CoreConfig next = LoadCoreConfig();
    if (loaded_) {
      diff = computeDiff(state_, next);
    }
    state_ = std::move(next);
    loaded_ = true;
  }
  emitDiff(diff);
}

bool ConfigManager::TryLoad(CoreConfig* config, std::string* error) {
  const QMutexLocker locker(&mutex_);
  if (config == nullptr) {
    if (error != nullptr) {
      *error = "null config pointer";
    }
    return false;
  }

  const auto path = vinput::path::CoreConfigPath();
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    if (error != nullptr) {
      *error = ec ? ("failed to inspect config file: " + ec.message()) : "config file not found";
    }
    return false;
  }

  std::ifstream file(path);
  if (!file.is_open()) {
    if (error != nullptr) {
      *error = "failed to open config file";
    }
    return false;
  }

  const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  if (!CoreConfigFromJson(text, config, error)) {
    return false;
  }
  NormalizeCoreConfig(config);
  return true;
}

bool ConfigManager::Save(const CoreConfig& config) {
  SectionDiff diff;
  {
    const QMutexLocker locker(&mutex_);
    const CoreConfig prev = LoadCoreConfig();
    if (!SaveCoreConfig(config)) {
      return false;
    }
    // Reuse the normalized snapshot cached by SaveCoreConfigImpl().
    CoreConfig saved = LoadCoreConfig();
    diff = computeDiff(prev, saved);
    state_ = std::move(saved);
    loaded_ = true;
  }
  emitDiff(diff);
  return true;
}

} // namespace vinput::gui
