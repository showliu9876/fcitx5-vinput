#include "common/asr/selection.h"

#include <filesystem>
#include <string>
#include <variant>

#include "common/asr/model_manager.h"
#include "common/config/core_config.h"
#include "common/config/core_config_types.h"
#include "common/config/core_config_view.h"
#include "common/i18n.h"
#include "common/utils/expected.h"

#include "config.h"

namespace vinput::asr {

Expected<void> ApplySelection(CoreConfig& config, const std::string& id,
                              const ModelManager& models) {
  const CoreConfigView view(config);
  const auto* provider = view.AsrProvider(id);
  if (!ModelManager::IsModelNamespace(id)) {
    if (provider == nullptr || !std::holds_alternative<CommandAsrProvider>(*provider)) {
      return UnexpectedError(_("Select a configured ASR command provider or an installed model."));
    }
    config.asr.activeProvider = id;
    return {};
  }

  if (provider != nullptr && std::holds_alternative<CommandAsrProvider>(*provider)) {
    return UnexpectedError(_("ASR command provider ID conflicts with the model namespace."));
  }
#if VINPUT_ASR_HAVE_LOCAL_BACKEND
  const auto* local = view.PreferredLocalAsrProvider();
  if (local == nullptr) {
    return UnexpectedError(_("No local ASR provider configured."));
  }
  if (id.find('\0') != std::string::npos) {
    return UnexpectedError(_("Invalid ASR model ID."));
  }
  try {
    if (auto valid = models.Validate(id); !valid) {
      return valid;
    }
  } catch (const std::filesystem::filesystem_error& e) {
    return UnexpectedError(e.what());
  }
  std::string error;
  if (!SetPreferredLocalModel(&config, id, &error)) {
    return UnexpectedError(error);
  }
  config.asr.activeProvider = AsrProviderId(*local);
  return {};
#else
  (void)models;
  return UnexpectedError(_("Local ASR support is disabled in this Lite build."));
#endif
}

} // namespace vinput::asr
