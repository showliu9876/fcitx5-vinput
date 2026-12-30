#include "daemon/asr/runtime/recognition_session_manager.h"

#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <glaze/json/json_t.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "common/asr/model_manager.h"
#include "common/asr/selection.h"
#include "common/config/core_config_types.h"
#include "common/config/core_config_view.h"
#include "common/i18n.h"
#include "common/json/json_access.h"
#include "common/notify/notification_bridge.h"
#include "common/utils/debug_log.h"
#include "common/utils/expected.h"
#include "common/utils/time_utils.h"

#include "daemon/asr/runtime/async_recognition_session.h"
#include "daemon/asr/runtime/backend_factory.h"
#include "daemon/asr/runtime/recognition_contract.h"

namespace vinput::daemon::asr {

namespace {

std::unique_ptr<RecognitionSession> WrapChunkedSession(std::unique_ptr<RecognitionSession> session,
                                                       std::shared_ptr<AsrBackend> backend,
                                                       const std::function<void()>& wake_callback) {
  // Continuous captions can emit a single 15 s segment (240000 samples) that is
  // pushed in one burst, so the queue must hold more than the default 10 s.
  auto async_session = std::make_unique<AsyncRecognitionSession>(
      std::move(session), std::size_t{16000} * 16, std::move(backend));
  if (wake_callback) {
    async_session->SetWakeCallback(wake_callback);
  }
  return async_session;
}

bool ShouldDisableAsr(const CoreConfig& config, std::string* reason) {
  const AsrProvider* provider = CoreConfigView(config).ActiveAsrProvider();
  if (provider == nullptr) {
    if (reason != nullptr) {
      *reason = _("No active ASR provider configured.");
    }
    return true;
  }

  return false;
}

std::string BuildRuntimeSignature(const CoreConfig& config, bool detailed = false) {
  glz::json_t j = glz::json_t(glz::json_t::object_t{});
  j["active_provider"] = config.asr.activeProvider;

  const AsrProvider* provider = CoreConfigView(config).ActiveAsrProvider();
  if (provider == nullptr) {
    return vinput::json::ToText(j);
  }

  glz::json_t provider_json = glz::json_t(glz::json_t::object_t{});
  provider_json["id"] = AsrProviderId(*provider);
  provider_json["type"] = std::string(AsrProviderType(*provider));
  provider_json["timeout_ms"] = AsrProviderTimeoutMs(*provider);

  if (const auto* local = std::get_if<LocalAsrProvider>(provider)) {
    provider_json["model"] = local->model;
    provider_json["hotwords_file"] = local->hotwordsFile;
    provider_json["vad_enabled"] = config.asr.vad.enabled;
    if (detailed) {
      provider_json["vad_threshold"] = config.asr.vad.threshold;
      provider_json["vad_min_speech_duration"] = config.asr.vad.minSpeechDuration;
      provider_json["vad_min_silence_duration"] = config.asr.vad.minSilenceDuration;
      provider_json["vad_speech_pad_ms"] = config.asr.vad.speechPadMs;
    }
    provider_json["non_streaming_preview_enabled"] = config.preview.nonStreaming.enabled;
    provider_json["non_streaming_preview_interval_ms"] = config.preview.nonStreaming.intervalMs;
    provider_json["non_streaming_preview_window_secs"] = config.preview.nonStreaming.windowSecs;
  } else if (const auto* command = std::get_if<CommandAsrProvider>(provider)) {
    provider_json["command"] = command->command;
    provider_json["args"] = vinput::json::FromStrings(command->args);
    provider_json["env"] = vinput::json::FromStringMap(command->env);
  }

  j["provider"] = std::move(provider_json);
  return vinput::json::ToText(j);
}

std::string ResolveBackendNotReadyError(std::string_view last_error, bool reload_in_progress) {
  if (!last_error.empty()) {
    return std::string(last_error);
  }
  if (reload_in_progress) {
    return {_("ASR backend is still loading. Please try again in a moment.")};
  }
  return _("ASR backend is not ready.");
}

vinput::Expected<OpenedRecognitionSession, SessionOpenError>
OpenSessionFromBackend(const std::shared_ptr<AsrBackend>& backend,
                       const std::function<void()>& wake_callback) {
  const auto info = backend->Describe();
  std::string error;
  auto session = backend->CreateSession(&error);
  if (!session) {
    return vinput::MakeUnexpected(SessionOpenError{
        .kind = SessionOpenErrorKind::Transient,
        .message = error.empty() ? _("Failed to start recognition session.") : std::move(error),
    });
  }
  if (info.capabilities.audio_delivery_mode == AudioDeliveryMode::Chunked) {
    session = WrapChunkedSession(std::move(session), backend, wake_callback);
  }
  return OpenedRecognitionSession{.session = std::move(session), .descriptor = info};
}

} // namespace

struct RecognitionSessionManager::BackendSlot {
  explicit BackendSlot(std::shared_ptr<AsrBackend> ready_backend)
      : prebound_ptr(ready_backend.get()), backend(std::move(ready_backend)) {}
  explicit BackendSlot(std::function<std::shared_ptr<AsrBackend>(std::string*)> loader)
      : load(std::move(loader)) {}

  bool Prepare(std::string* error_out) {
    std::call_once(once, [this] {
      if (backend) {
        return;
      }
      try {
        backend = load(&error);
      } catch (const std::exception& e) {
        error = e.what();
      } catch (...) {
        error = _("Unknown error during processing.");
      }
    });
    if (error_out != nullptr) {
      *error_out = error;
    }
    return backend != nullptr;
  }

  const AsrBackend* prebound_ptr = nullptr;
  std::once_flag once;
  std::function<std::shared_ptr<AsrBackend>(std::string*)> load;
  std::shared_ptr<AsrBackend> backend;
  std::string error;
};

RecognitionSessionManager::RecognitionSessionManager(
    vinput::notify::NotificationBridge* notification_bridge,
    vinput::notify::NotificationSink daemon_notification_sink)
    : notification_bridge_(notification_bridge),
      daemon_notification_sink_(std::move(daemon_notification_sink)) {}

RecognitionSessionManager::~RecognitionSessionManager() {
  Shutdown();
}

bool RecognitionSessionManager::Initialize(const CoreConfig& settings,
                                           std::string* disabled_reason) {
  std::string disabled_state_reason;
  if (ShouldDisableAsr(settings, &disabled_state_reason)) {
    const std::scoped_lock lock(state_mutex_);
    ApplyDisabledStateLocked();
    if (disabled_reason != nullptr) {
      *disabled_reason = std::move(disabled_state_reason);
    }
    return false;
  }

  PreparedBackend prepared;
  std::string error;
  if (!CreatePreparedBackend(settings, &prepared, &error, notification_bridge_,
                             daemon_notification_sink_)) {
    {
      const std::scoped_lock lock(state_mutex_);
      ResetEffectiveBackendLocked();
      target_backend_signature_.clear();
      last_reload_error_ = error;
    }
    if (disabled_reason != nullptr) {
      *disabled_reason = error;
    }
    return false;
  }

  if (!ActivatePreparedBackend(std::move(prepared), &error)) {
    if (disabled_reason != nullptr) {
      *disabled_reason = error;
    }
    return false;
  }

  EnsureReloadWorkerStarted();
  if (disabled_reason != nullptr) {
    disabled_reason->clear();
  }
  return true;
}

bool RecognitionSessionManager::SynchronizeBackend(const CoreConfig& settings, std::string* error) {
  std::string disabled_reason;
  if (ShouldDisableAsr(settings, &disabled_reason)) {
    const std::scoped_lock lock(state_mutex_);
    ApplyDisabledStateLocked();
    if (error != nullptr) {
      error->clear();
    }
    return true;
  }

  EnsureReloadWorkerStarted();

  const std::string signature = BuildRuntimeSignature(settings);
  const CoreConfigView view(settings);
  {
    const std::scoped_lock lock(state_mutex_);
    if (effective_backend_.has_value() && effective_backend_->backend &&
        effective_backend_->signature == signature && !reload_in_progress_) {
      const AsrProvider* provider = view.ActiveAsrProvider();
      target_provider_id_ = provider != nullptr ? AsrProviderId(*provider) : std::string{};
      target_model_id_ = view.PreferredLocalModel();
      target_backend_signature_ = signature;
      last_reload_error_.clear();
      if (error != nullptr) {
        error->clear();
      }
      return true;
    }

    pending_settings_ = settings;
    const AsrProvider* provider = view.ActiveAsrProvider();
    target_provider_id_ = provider != nullptr ? AsrProviderId(*provider) : std::string{};
    target_model_id_ = view.PreferredLocalModel();
    target_backend_signature_ = signature;
    reload_requested_ = true;
    last_reload_error_.clear();
    VLOG_DEBUG("queue ASR backend reload provider={} model={} signature={}",
               target_provider_id_.empty() ? "(none)" : target_provider_id_,
               target_model_id_.empty() ? "(none)" : target_model_id_, target_backend_signature_);
  }

  reload_cv_.notify_one();
  if (error != nullptr) {
    error->clear();
  }
  return true;
}

vinput::Expected<OpenedRecognitionSession, SessionOpenError>
RecognitionSessionManager::OpenSession(const std::function<void()>& wake_callback) {
  std::shared_ptr<AsrBackend> backend;
  {
    const std::scoped_lock lock(state_mutex_);
    if (!effective_backend_ || !effective_backend_->backend) {
      return vinput::MakeUnexpected(SessionOpenError{
          .kind = SessionOpenErrorKind::Transient,
          .message = ResolveBackendNotReadyError(last_reload_error_, reload_in_progress_),
      });
    }
    backend = effective_backend_->backend;
  }
  return OpenSessionFromBackend(backend, wake_callback);
}

std::shared_ptr<RecognitionSessionManager::BackendSlot>
RecognitionSessionManager::AcquireBackendSlot(const std::string& signature,
                                              const CoreConfig& settings) {
  const std::scoped_lock lock(state_mutex_);
  std::erase_if(shared_backends_, [](const auto& item) { return item.second.expired(); });
  auto& entry = shared_backends_[signature];
  if (effective_backend_ && effective_backend_->backend &&
      effective_backend_->binding_signature == signature) {
    if (auto existing = entry.lock();
        existing && existing->prebound_ptr == effective_backend_->backend.get()) {
      return existing;
    }
    auto slot = std::make_shared<BackendSlot>(effective_backend_->backend);
    entry = slot;
    return slot;
  }
  if (auto existing = entry.lock()) {
    return existing;
  }
  auto load = [settings, bridge = notification_bridge_,
               sink = daemon_notification_sink_](std::string* error) {
    PreparedBackend prepared;
    if (!CreatePreparedBackend(settings, &prepared, error, bridge, sink)) {
      return std::shared_ptr<AsrBackend>{};
    }
    return prepared.backend;
  };
  auto slot = std::make_shared<BackendSlot>(std::move(load));
  entry = slot;
  return slot;
}

void RecognitionSessionManager::ReleaseFailedBackendSlot(
    const std::string& signature, const std::shared_ptr<BackendSlot>& failed_slot) {
  const std::scoped_lock lock(state_mutex_);
  if (const auto it = shared_backends_.find(signature); it != shared_backends_.end()) {
    if (it->second.lock() == failed_slot) {
      shared_backends_.erase(it);
    }
  }
}

vinput::Expected<SessionAsrOverride>
RecognitionSessionManager::SelectSession(CoreConfig settings, const std::string& asr_id,
                                         const ModelManager& models) {
  if (auto applied = vinput::asr::ApplySelection(settings, asr_id, models); !applied) {
    return vinput::UnexpectedError(std::move(applied).error());
  }
  const std::string signature = BuildRuntimeSignature(settings, /*detailed=*/true);
  struct PinnedState {
    std::mutex mutex;
    std::shared_ptr<BackendSlot> slot;
  };
  auto pinned = std::make_shared<PinnedState>();
  CoreConfig backend_settings = settings;
  AsrSessionFactory factory =
      [this, pinned = std::move(pinned), signature,
       backend_settings = std::move(backend_settings)](const std::function<void()>& wake_callback)
      -> vinput::Expected<OpenedRecognitionSession, SessionOpenError> {
    std::shared_ptr<BackendSlot> slot;
    {
      const std::scoped_lock lock(pinned->mutex);
      slot = pinned->slot;
    }
    if (!slot) {
      slot = AcquireBackendSlot(signature, backend_settings);
    }
    std::string error;
    if (!slot->Prepare(&error)) {
      ReleaseFailedBackendSlot(signature, slot);
      return vinput::MakeUnexpected(SessionOpenError{
          .kind = SessionOpenErrorKind::BackendLoadFailed,
          .message = error.empty() ? _("Failed to start recognition session.") : std::move(error),
      });
    }
    {
      const std::scoped_lock lock(pinned->mutex);
      if (!pinned->slot) {
        pinned->slot = slot;
      }
    }
    return OpenSessionFromBackend(slot->backend, wake_callback);
  };
  return SessionAsrOverride{.settings = std::move(settings), .create_session = std::move(factory)};
}

std::size_t RecognitionSessionManager::ActiveSharedBackendCount() const {
  const std::scoped_lock lock(state_mutex_);
  std::size_t count = 0;
  for (const auto& [signature, weak_slot] : shared_backends_) {
    (void)signature;
    if (!weak_slot.expired()) {
      ++count;
    }
  }
  return count;
}

RecognitionSessionManager::ReloadSnapshot RecognitionSessionManager::GetReloadSnapshot() const {
  const std::scoped_lock lock(state_mutex_);
  return ReloadSnapshot{
      .target_provider_id = target_provider_id_,
      .target_model_id = target_model_id_,
      .effective_provider_id =
          effective_backend_.has_value() ? effective_backend_->provider_id : std::string{},
      .effective_model_id =
          effective_backend_.has_value() ? effective_backend_->model_id : std::string{},
      .target_signature = target_backend_signature_,
      .effective_signature =
          effective_backend_.has_value() ? effective_backend_->signature : std::string{},
      .last_error = last_reload_error_,
      .reload_in_progress = reload_in_progress_,
      .has_effective_backend =
          effective_backend_.has_value() && effective_backend_->backend != nullptr,
  };
}

void RecognitionSessionManager::SetReloadResultCallback(
    std::function<void(bool success, const std::string& message)> callback) {
  const std::scoped_lock lock(state_mutex_);
  reload_result_callback_ = std::move(callback);
}

void RecognitionSessionManager::Shutdown() {
  {
    const std::scoped_lock lock(state_mutex_);
    reload_worker_running_ = false;
    reload_requested_ = false;
  }
  reload_cv_.notify_all();
  if (reload_worker_.joinable()) {
    reload_worker_.join();
  }

  const std::scoped_lock lock(state_mutex_);
  ResetEffectiveBackendLocked();
  shared_backends_.clear();
  target_provider_id_.clear();
  target_model_id_.clear();
  target_backend_signature_.clear();
  last_reload_error_.clear();
}

bool RecognitionSessionManager::CreatePreparedBackend(
    const CoreConfig& settings, PreparedBackend* prepared, std::string* error,
    vinput::notify::NotificationBridge* notification_bridge,
    vinput::notify::NotificationSink daemon_notification_sink) {
  if (prepared == nullptr) {
    if (error != nullptr) {
      *error = _("Prepared backend output is not available.");
    }
    return false;
  }

  const auto prepare_started_at = std::chrono::steady_clock::now();
  std::string create_error;
  auto backend =
      std::shared_ptr<AsrBackend>(CreateBackend(settings, &create_error, notification_bridge,
                                                std::move(daemon_notification_sink))
                                      .release());
  if (!backend) {
    if (error != nullptr) {
      *error = std::move(create_error);
    }
    return false;
  }

  const BackendDescriptor descriptor = backend->Describe();
  VLOG_DEBUG("ASR provider={} type={} backend={}", descriptor.provider_id, descriptor.provider_type,
             descriptor.backend_id);

  // Force backend preparation during startup so recording does not become the
  // hidden fallback path for expensive model load. Warmup() performs
  // session-independent preparation (local model/VAD load); the external
  // streaming backend intentionally keeps it a no-op and starts its subprocess
  // inside CreateSession(), overlapping the microphone wake window (Issue #709).
  std::string warmup_error;
  if (!backend->Warmup(&warmup_error)) {
    if (error != nullptr) {
      *error = std::move(warmup_error);
    }
    return false;
  }
  const auto prepare_elapsed_ms = vinput::time::MillisecondsSince(prepare_started_at);
  VLOG_DEBUG("ASR backend prepared and warmed up in {} ms", prepare_elapsed_ms);

  prepared->backend = std::move(backend);
  prepared->provider_id = descriptor.provider_id;
  prepared->model_id = CoreConfigView(settings).PreferredLocalModel();
  prepared->signature = BuildRuntimeSignature(settings);
  prepared->binding_signature = BuildRuntimeSignature(settings, /*detailed=*/true);
  if (error != nullptr) {
    error->clear();
  }
  return true;
}

void RecognitionSessionManager::ApplyPreparedBackendLocked(PreparedBackend prepared,
                                                           bool sync_targets) {
  if (sync_targets) {
    target_provider_id_ = prepared.provider_id;
    target_model_id_ = prepared.model_id;
    target_backend_signature_ = prepared.signature;
  }
  effective_backend_ = std::move(prepared);
  last_reload_error_.clear();
}

bool RecognitionSessionManager::ActivatePreparedBackend(PreparedBackend prepared,
                                                        std::string* error) {
  if (!prepared.backend) {
    if (error != nullptr) {
      *error = _("Prepared backend is empty.");
    }
    return false;
  }

  {
    const std::scoped_lock lock(state_mutex_);
    ApplyPreparedBackendLocked(std::move(prepared), /*sync_targets=*/true);
  }

  if (error != nullptr) {
    error->clear();
  }
  return true;
}

bool RecognitionSessionManager::CreatePreparedBackendForReload(
    const CoreConfig& settings, const std::string& signature, PreparedBackend* prepared,
    std::string* error, vinput::notify::NotificationBridge* notification_bridge,
    vinput::notify::NotificationSink daemon_notification_sink) {
  if (!CreatePreparedBackend(settings, prepared, error, notification_bridge,
                             std::move(daemon_notification_sink))) {
    return false;
  }
  prepared->signature = signature;
  return true;
}

void RecognitionSessionManager::EnsureReloadWorkerStarted() {
  const std::scoped_lock lock(state_mutex_);
  if (reload_worker_running_) {
    return;
  }
  reload_worker_running_ = true;
  reload_worker_ = std::thread([this]() { ReloadWorkerMain(); });
}

void RecognitionSessionManager::ReloadWorkerMain() {
  while (true) {
    CoreConfig settings;
    std::string signature;
    vinput::notify::NotificationBridge* bridge = nullptr;
    vinput::notify::NotificationSink daemon_sink;
    {
      std::unique_lock<std::mutex> lock(state_mutex_);
      reload_cv_.wait(lock, [&]() { return reload_requested_ || !reload_worker_running_; });
      if (!reload_worker_running_) {
        break;
      }

      settings = pending_settings_;
      signature = target_backend_signature_;
      bridge = notification_bridge_;
      daemon_sink = daemon_notification_sink_;
      reload_requested_ = false;
      reload_in_progress_ = true;
    }

    PreparedBackend prepared;
    std::string error;
    const auto reload_started_at = std::chrono::steady_clock::now();
    VLOG_DEBUG("ASR backend reload worker started");
    const bool ok = CreatePreparedBackendForReload(settings, signature, &prepared, &error, bridge,
                                                   std::move(daemon_sink));
    const auto reload_elapsed_ms = vinput::time::MillisecondsSince(reload_started_at);

    if (ok) {
      {
        const std::scoped_lock lock(state_mutex_);
        ApplyPreparedBackendLocked(std::move(prepared), /*sync_targets=*/false);
        reload_in_progress_ = false;
      }
      VLOG_DEBUG("ASR backend reload applied asynchronously in {} ms", reload_elapsed_ms);
      NotifyReloadResult(true, {});
      continue;
    }

    {
      const std::scoped_lock lock(state_mutex_);
      last_reload_error_ = error;
      reload_in_progress_ = false;
    }
    VLOG_ERROR("async ASR backend reload failed after {} ms: {}", reload_elapsed_ms, error);
    NotifyReloadResult(false, error);
  }
}

void RecognitionSessionManager::ResetEffectiveBackendLocked() {
  effective_backend_.reset();
}

void RecognitionSessionManager::ApplyDisabledStateLocked() {
  pending_settings_ = {};
  target_provider_id_.clear();
  target_model_id_.clear();
  target_backend_signature_.clear();
  last_reload_error_.clear();
  reload_requested_ = false;
  reload_in_progress_ = false;
  ResetEffectiveBackendLocked();
}

void RecognitionSessionManager::NotifyReloadResult(bool success, const std::string& message) {
  std::function<void(bool, const std::string&)> callback;
  {
    const std::scoped_lock lock(state_mutex_);
    callback = reload_result_callback_;
  }
  if (callback) {
    callback(success, message);
  }
}

} // namespace vinput::daemon::asr
