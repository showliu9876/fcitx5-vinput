#include "daemon/asr/backends/whispercpp_offline_backend.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <whisper.h>

#include "common/asr/model_manager.h"
#include "common/config/core_config_types.h"
#include "common/utils/debug_log.h"
#include "common/utils/string_utils.h"

#include "config.h"
#include "daemon/asr/asr_config.h"
#include "daemon/asr/local_asr_model_loader.h"
#include "daemon/asr/runtime/recognition_contract.h"

#if VINPUT_ENABLE_LOCAL_ASR
#include "daemon/asr/vad_trimmer.h"
#endif

namespace vinput::daemon::asr {

namespace {

constexpr int kWhisperSampleRate = 16000;

struct WhisperContextDeleter {
  void operator()(whisper_context* ctx) const noexcept {
    if (ctx != nullptr) {
      whisper_free(ctx);
    }
  }
};

struct WhisperStateDeleter {
  void operator()(whisper_state* state) const noexcept {
    if (state != nullptr) {
      whisper_free_state(state);
    }
  }
};

using UniqueWhisperContext = std::unique_ptr<whisper_context, WhisperContextDeleter>;
using UniqueWhisperState = std::unique_ptr<whisper_state, WhisperStateDeleter>;

void WhisperLogCallback(ggml_log_level level, const char* text, void* /*user_data*/) {
  if (text == nullptr) {
    return;
  }
  const std::string_view line = vinput::str::Trim(text);
  if (line.empty()) {
    return;
  }
  if (level == GGML_LOG_LEVEL_ERROR) {
    VLOG_ERROR("whisper.cpp: {}", line);
  } else if (level == GGML_LOG_LEVEL_WARN) {
    VLOG_WARN("whisper.cpp: {}", line);
  } else {
    VLOG_DEBUG("whisper.cpp: {}", line);
  }
}

void InstallWhisperLogHandlerOnce() {
  static std::once_flag once;
  std::call_once(once, []() { whisper_log_set(WhisperLogCallback, nullptr); });
}

bool AbortCallback(void* user_data) {
  if (user_data == nullptr) {
    return false;
  }
  return static_cast<const std::atomic<bool>*>(user_data)->load(std::memory_order_acquire);
}

int ParsePositiveIntParam(const ModelInfo& info, const std::string& key, int fallback) {
  const std::string raw = info.Param(key);
  if (raw.empty()) {
    return fallback;
  }
  try {
    const int parsed = std::stoi(raw);
    return parsed > 0 ? parsed : fallback;
  } catch (...) {
    return fallback;
  }
}

struct WhisperInferenceOptions {
  std::string language = "zh";
  std::string initial_prompt;
  int num_threads = 4;
  int beam_size = 1;
};

struct SharedWhisperContext {
  UniqueWhisperContext ctx;
  WhisperInferenceOptions options;
  std::mutex inference_mutex;
#if VINPUT_ENABLE_LOCAL_ASR
  VadTrimmer vad;
#endif
};

whisper_full_params BuildFullParams(const WhisperInferenceOptions& options,
                                    std::atomic<bool>* interrupted) {
  const auto strategy =
      options.beam_size > 1 ? WHISPER_SAMPLING_BEAM_SEARCH : WHISPER_SAMPLING_GREEDY;
  whisper_full_params params = whisper_full_default_params(strategy);
  params.n_threads = options.num_threads;
  params.translate = false;
  params.no_context = true;
  params.no_timestamps = true;
  params.single_segment = false;
  params.print_special = false;
  params.print_progress = false;
  params.print_realtime = false;
  params.print_timestamps = false;
  params.suppress_blank = true;
  params.suppress_nst = true;
  params.language = options.language.empty() ? "zh" : options.language.c_str();
  if (!options.initial_prompt.empty()) {
    params.initial_prompt = options.initial_prompt.c_str();
  }
  if (options.beam_size > 1) {
    params.beam_search.beam_size = options.beam_size;
  } else {
    params.greedy.best_of = 1;
  }
  params.abort_callback = AbortCallback;
  params.abort_callback_user_data = interrupted;
  return params;
}

std::optional<std::string> RunSingleSegmentInference(SharedWhisperContext& shared,
                                                     std::span<const float> audio,
                                                     std::atomic<bool>* interrupted,
                                                     std::string* error) {
  if (audio.empty()) {
    return std::string{};
  }
  if (interrupted->load(std::memory_order_acquire)) {
    return std::string{};
  }

  const std::scoped_lock lock(shared.inference_mutex);
  UniqueWhisperState state(whisper_init_state(shared.ctx.get()));
  if (!state) {
    if (error != nullptr) {
      *error = "Failed to allocate whisper.cpp inference state.";
    }
    return std::nullopt;
  }

  const whisper_full_params params = BuildFullParams(shared.options, interrupted);
  const int rc = whisper_full_with_state(shared.ctx.get(), state.get(), params, audio.data(),
                                         static_cast<int>(audio.size()));
  if (interrupted->load(std::memory_order_acquire)) {
    return std::string{};
  }
  if (rc != 0) {
    if (error != nullptr) {
      *error = "whisper.cpp inference failed with code " + std::to_string(rc) + ".";
    }
    return std::nullopt;
  }

  std::string combined;
  const int n_segments = whisper_full_n_segments_from_state(state.get());
  for (int i = 0; i < n_segments; ++i) {
    const char* seg_text = whisper_full_get_segment_text_from_state(state.get(), i);
    if (seg_text != nullptr) {
      combined += seg_text;
    }
  }
  return std::string(vinput::str::Trim(combined));
}

std::optional<std::string> ExecuteWhisperInference(SharedWhisperContext& shared,
                                                   const std::vector<float>& samples,
                                                   std::atomic<bool>* interrupted,
                                                   std::string* error) {
#if VINPUT_ENABLE_LOCAL_ASR
  if (shared.vad.Available()) {
    const auto segments = shared.vad.Segment(samples, kWhisperSampleRate);
    if (segments.empty()) {
      return std::string{};
    }
    std::string combined;
    for (const auto& segment : segments) {
      auto piece = RunSingleSegmentInference(shared, segment.samples, interrupted, error);
      if (!piece.has_value()) {
        return std::nullopt;
      }
      if (!piece->empty()) {
        combined += *piece;
      }
    }
    return combined;
  }
#endif
  return RunSingleSegmentInference(shared, samples, interrupted, error);
}

class WhisperCppOfflineSession : public RecognitionSession {
public:
  enum class Phase : std::uint8_t { Active, Finished, Cancelled };

  explicit WhisperCppOfflineSession(std::shared_ptr<SharedWhisperContext> context)
      : context_(std::move(context)) {}

  using RecognitionSession::PushAudio;

  bool PushAudio(std::span<const float> samples, std::string* error) override {
    if (phase_ != Phase::Active) {
      if (error != nullptr) {
        *error = phase_ == Phase::Cancelled ? "Recognition session was cancelled."
                                            : "Recognition session already finished.";
      }
      return false;
    }
    samples_.insert(samples_.end(), samples.begin(), samples.end());
    if (error != nullptr) {
      error->clear();
    }
    return true;
  }

  bool PushAudio(std::span<const int16_t> pcm, std::string* error) override {
    if (phase_ != Phase::Active) {
      if (error != nullptr) {
        *error = phase_ == Phase::Cancelled ? "Recognition session was cancelled."
                                            : "Recognition session already finished.";
      }
      return false;
    }
    samples_.reserve(samples_.size() + pcm.size());
    for (const int16_t sample : pcm) {
      samples_.push_back(static_cast<float>(sample) / 32768.0F);
    }
    if (error != nullptr) {
      error->clear();
    }
    return true;
  }

  bool Finish(std::string* error) override {
    if (phase_ == Phase::Cancelled || interrupted_.load(std::memory_order_acquire)) {
      if (error != nullptr) {
        *error = "Recognition session was cancelled.";
      }
      return false;
    }
    if (phase_ == Phase::Finished) {
      if (error != nullptr) {
        error->clear();
      }
      return true;
    }
    phase_ = Phase::Finished;

    if (samples_.size() < kMinSamplesForRecognition) {
      VLOG_DEBUG("skipping whisper.cpp ASR for short audio: {} samples ({:.1f} ms)",
                 samples_.size(), static_cast<double>(samples_.size()) * 1000.0 / 16000.0);
      events_.push_back({RecognitionEventKind::Completed, {}, {}, {}});
      if (error != nullptr) {
        error->clear();
      }
      return true;
    }

    std::string inference_error;
    auto text = ExecuteWhisperInference(*context_, samples_, &interrupted_, &inference_error);
    if (interrupted_.load(std::memory_order_acquire)) {
      events_.push_back({RecognitionEventKind::Completed, {}, {}, {}});
      if (error != nullptr) {
        error->clear();
      }
      return true;
    }
    if (!text.has_value()) {
      if (error != nullptr) {
        *error = inference_error;
      }
      events_.push_back({RecognitionEventKind::Error, {}, inference_error, {}});
      events_.push_back({RecognitionEventKind::Completed, {}, {}, {}});
      return false;
    }

    if (!text->empty()) {
      events_.push_back({RecognitionEventKind::FinalText, std::move(*text), {}, {}});
    }
    events_.push_back({RecognitionEventKind::Completed, {}, {}, {}});
    if (error != nullptr) {
      error->clear();
    }
    return true;
  }

  void Cancel() override {
    interrupted_.store(true, std::memory_order_release);
    phase_ = Phase::Cancelled;
    samples_.clear();
    events_.clear();
    events_.push_back({RecognitionEventKind::Completed, {}, {}, {}});
  }

  void Interrupt() noexcept override { interrupted_.store(true, std::memory_order_release); }

  std::vector<RecognitionEvent> PollEvents() override {
    auto events = std::move(events_);
    events_.clear();
    return events;
  }

private:
  std::shared_ptr<SharedWhisperContext> context_;
  Phase phase_ = Phase::Active;
  std::atomic<bool> interrupted_{false};
  std::vector<float> samples_;
  std::vector<RecognitionEvent> events_;
};

class WhisperCppOfflineBackend : public AsrBackend {
public:
  WhisperCppOfflineBackend(ModelInfo model_info, AsrConfig asr_config, std::string provider_id)
      : model_info_(std::move(model_info)), asr_config_(std::move(asr_config)),
        provider_id_(std::move(provider_id)) {}

  WhisperCppOfflineBackend(const WhisperCppOfflineBackend&) = delete;
  WhisperCppOfflineBackend& operator=(const WhisperCppOfflineBackend&) = delete;
  WhisperCppOfflineBackend(WhisperCppOfflineBackend&&) = delete;
  WhisperCppOfflineBackend& operator=(WhisperCppOfflineBackend&&) = delete;

  ~WhisperCppOfflineBackend() override = default;

  [[nodiscard]] BackendDescriptor Describe() const override {
    BackendDescriptor descriptor;
    descriptor.provider_id = provider_id_;
    descriptor.provider_type = vinput::asr::kLocalProviderType;
    descriptor.backend_id = "whispercpp-offline";
    descriptor.capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
    descriptor.capabilities.supports_streaming = false;
    descriptor.capabilities.supports_partial_results = false;
    descriptor.capabilities.requires_network = false;
    descriptor.capabilities.supports_hotwords = false;
    return descriptor;
  }

  std::unique_ptr<RecognitionSession> CreateSession(std::string* error) override {
    const std::scoped_lock lock(mutex_);
    if (!InitializeLocked(error) || !context_) {
      return nullptr;
    }
    if (error != nullptr) {
      error->clear();
    }
    return std::make_unique<WhisperCppOfflineSession>(context_);
  }

  bool Warmup(std::string* error) override {
    const std::scoped_lock lock(mutex_);
    if (!InitializeLocked(error) || !context_) {
      return false;
    }
    if (error != nullptr) {
      error->clear();
    }
    return true;
  }

private:
  bool InitializeLocked(std::string* error) {
    if (context_ != nullptr && context_->ctx != nullptr) {
      if (error != nullptr) {
        error->clear();
      }
      return true;
    }

    const std::string model_path = model_info_.File("model");
    if (model_path.empty() || !std::filesystem::exists(model_path)) {
      if (error != nullptr) {
        *error = "whispercpp-offline model file not found: " + model_path;
      }
      return false;
    }

    InstallWhisperLogHandlerOnce();

    whisper_context_params cparams = whisper_context_default_params();
    cparams.use_gpu = model_info_.ParamBool("use_gpu", true);
    cparams.flash_attn = model_info_.ParamBool("flash_attn", true);

    UniqueWhisperContext ctx(
        whisper_init_from_file_with_params_no_state(model_path.c_str(), cparams));
    if (!ctx) {
      if (error != nullptr) {
        *error = "Failed to load whisper.cpp model from '" + model_path + "'.";
      }
      return false;
    }

    auto shared = std::make_shared<SharedWhisperContext>();
    shared->ctx = std::move(ctx);
    const std::string lang = asr_config_.language.empty() ? "zh" : asr_config_.language;
    shared->options.language = lang == "auto" ? "zh" : lang;
    shared->options.initial_prompt = model_info_.Param("initial_prompt");
    shared->options.num_threads =
        ParsePositiveIntParam(model_info_, "num_threads", asr_config_.thread_num);
    shared->options.beam_size = ParsePositiveIntParam(model_info_, "beam_size", 1);

#if VINPUT_ENABLE_LOCAL_ASR
    if (asr_config_.vad_enabled && !asr_config_.vad_model_path.empty()) {
      VadTrimParams vad_params;
      vad_params.threshold = asr_config_.vad_threshold;
      vad_params.min_speech_duration = asr_config_.vad_min_speech_duration;
      vad_params.min_silence_duration = asr_config_.vad_min_silence_duration;
      vad_params.speech_pad_ms = asr_config_.vad_speech_pad_ms;
      std::string vad_error;
      if (!shared->vad.Init(asr_config_.vad_model_path, kWhisperSampleRate, "cpu", vad_params,
                            &vad_error)) {
        VLOG_WARN("{}, continuing without VAD",
                  vad_error.empty() ? "VAD model not available" : vad_error);
      }
    }
#endif

    context_ = std::move(shared);
    if (error != nullptr) {
      error->clear();
    }
    return true;
  }

  ModelInfo model_info_;
  AsrConfig asr_config_;
  std::string provider_id_;
  std::mutex mutex_;
  std::shared_ptr<SharedWhisperContext> context_;
};

} // namespace

std::unique_ptr<AsrBackend> CreateWhisperCppOfflineBackend(const CoreConfig& config,
                                                           const LocalAsrProvider& provider,
                                                           LocalAsrModelContext context,
                                                           std::string* error) {
  context.asr_config.vad_enabled = config.asr.vad.enabled;
  context.asr_config.vad_model_path = VINPUT_VAD_MODEL_PATH;
  context.asr_config.vad_threshold = static_cast<float>(config.asr.vad.threshold);
  context.asr_config.vad_min_speech_duration = static_cast<float>(config.asr.vad.minSpeechDuration);
  context.asr_config.vad_min_silence_duration =
      static_cast<float>(config.asr.vad.minSilenceDuration);
  context.asr_config.vad_speech_pad_ms = config.asr.vad.speechPadMs;

  if (error != nullptr) {
    error->clear();
  }
  return std::make_unique<WhisperCppOfflineBackend>(context.info, std::move(context.asr_config),
                                                    provider.id);
}

} // namespace vinput::daemon::asr
