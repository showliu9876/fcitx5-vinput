#include "daemon/asr/runtime/backend_factory.h"

#include <fmt/printf.h>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "common/config/core_config_types.h"
#include "common/config/core_config_view.h"
#include "common/i18n.h"
#include "common/notify/notification_bridge.h"

#include "daemon/asr/backends/command_batch_backend.h"
#include "daemon/asr/backends/command_streaming_backend.h"
#include "daemon/asr/runtime/recognition_contract.h"

#include "config.h"
#if VINPUT_ENABLE_LOCAL_ASR || VINPUT_ENABLE_WHISPERCPP
#include "common/registry/registry_i18n.h"

#include "daemon/asr/local_asr_model_loader.h"
#endif
#if VINPUT_ENABLE_LOCAL_ASR
#include "daemon/asr/backends/sherpa_offline_backend.h"
#include "daemon/asr/backends/sherpa_streaming_backend.h"
#endif
#if VINPUT_ENABLE_WHISPERCPP
#include "daemon/asr/backends/whispercpp_offline_backend.h"
#endif

namespace vinput::daemon::asr {

namespace {

bool IsStreamingCommandProvider(const CommandAsrProvider& provider) {
  static constexpr std::string_view kSuffix = ".streaming";
  return provider.id.ends_with(kSuffix);
}

std::unique_ptr<AsrBackend>
CreateLocalBackend(const CoreConfig& config, const LocalAsrProvider& provider, std::string* error,
                   vinput::notify::NotificationSink daemon_notification_sink) {
#if !VINPUT_ENABLE_LOCAL_ASR && !VINPUT_ENABLE_WHISPERCPP
  (void)config;
  (void)provider;
  (void)daemon_notification_sink;
  if (error != nullptr) {
    *error = _("Local ASR support is disabled in this Lite build.");
  }
  return nullptr;
#else
  auto context_result = LoadLocalAsrModelContext(config, provider);
  if (!context_result) {
    if (error != nullptr) {
      *error = std::move(context_result).error();
    }
    return nullptr;
  }

  const std::string backend_id =
      context_result->info.backend.empty() ? "sherpa-offline" : context_result->info.backend;
#if VINPUT_ENABLE_LOCAL_ASR
  if (backend_id == "sherpa-offline") {
    return CreateSherpaOfflineBackend(config, provider, std::move(*context_result), error,
                                      std::move(daemon_notification_sink));
  }

  if (backend_id == "sherpa-streaming") {
    return CreateSherpaStreamingBackend(provider, std::move(*context_result), error,
                                        std::move(daemon_notification_sink));
  }
#else
  (void)daemon_notification_sink;
#endif

#if VINPUT_ENABLE_WHISPERCPP
  if (backend_id == "whispercpp-offline") {
    return CreateWhisperCppOfflineBackend(config, provider, std::move(*context_result), error);
  }
#endif

  if (error != nullptr) {
    *error =
        fmt::sprintf(_("Unsupported local ASR backend '%s' for provider '%s'."), backend_id.c_str(),
                     vinput::registry::LoadCachedTitle(provider.id).c_str());
  }
  return nullptr;
#endif
}

} // namespace

std::unique_ptr<AsrBackend>
CreateBackend(const CoreConfig& config, std::string* error,
              vinput::notify::NotificationBridge* notification_bridge,
              vinput::notify::NotificationSink daemon_notification_sink) {
  const CoreConfigView view(config);
  const AsrProvider* provider = view.ActiveAsrProvider();
  if (provider == nullptr) {
    if (error != nullptr) {
      *error = _("Active ASR provider not found.");
    }
    return nullptr;
  }

  if (const auto* local = std::get_if<LocalAsrProvider>(provider)) {
    return CreateLocalBackend(config, *local, error, std::move(daemon_notification_sink));
  }
  if (const auto* command = std::get_if<CommandAsrProvider>(provider)) {
    if (IsStreamingCommandProvider(*command)) {
      return CreateCommandStreamingBackend(*command, error, notification_bridge);
    }
    return CreateCommandBatchBackend(*command, error, notification_bridge);
  }

  if (error != nullptr) {
    *error = _("Unsupported ASR provider type: ") + std::string(AsrProviderType(*provider));
  }
  return nullptr;
}

bool DescribeActiveBackend(const CoreConfig& config, BackendDescriptor* descriptor,
                           std::string* error) {
  auto backend = CreateBackend(config, error);
  if (!backend) {
    return false;
  }
  if (descriptor != nullptr) {
    *descriptor = backend->Describe();
  }
  if (error != nullptr) {
    error->clear();
  }
  return true;
}

} // namespace vinput::daemon::asr
