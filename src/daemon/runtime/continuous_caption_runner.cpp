#include "daemon/runtime/continuous_caption_runner.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "common/client/client_command.h"
#include "common/client/client_event.h"
#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"
#include "common/i18n.h"
#include "common/utils/debug_log.h"
#include "common/utils/expected.h"
#include "common/utils/scope_guard.h"
#include "common/utils/time_utils.h"

#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/audio/audio_utils.h"
#include "daemon/notify/desktop_notification_sender.h"
#include "daemon/runtime/continuous_caption_gate.h"
#include "daemon/runtime/recognition_finalization.h"
#include "daemon/runtime/recognition_pipeline.h"

#include "config.h"

namespace vinput::daemon::runtime {

namespace {

constexpr int64_t kSamplesPerMs = 16;
constexpr std::size_t kMaxQueuedSamples = std::size_t{30} * 16000;

} // namespace

void ContinuousCaptionRunner::CaptureClock::Begin(int64_t wall_ms) noexcept {
  epoch_ms = wall_ms;
  first_applied = false;
}

void ContinuousCaptionRunner::CaptureClock::ApplyFirstBuffer(int64_t first_ns) noexcept {
  if (first_applied || first_ns <= 0) {
    return;
  }
  const int64_t delay_ms = (vinput::time::SteadyNowNs() - first_ns) / 1'000'000;
  epoch_ms = vinput::time::CurrentUnixTimestampMs() - delay_ms;
  first_applied = true;
}

int64_t ContinuousCaptionRunner::CaptureClock::Ms(int64_t sample) const noexcept {
  return epoch_ms + (sample / kSamplesPerMs);
}

ContinuousCaptionRunner::ContinuousCaptionRunner(ContinuousCaptionDependencies deps)
    : deps_(std::move(deps)) {}

ContinuousCaptionRunner::~ContinuousCaptionRunner() {
  Shutdown();
}

bool ContinuousCaptionRunner::Start(const vinput::client::StartCommand& command,
                                    bool start_paused) {
  command_ = command;
  settings_ = deps_.load_config ? deps_.load_config() : CoreConfig{};
  if (command_.capture_device.empty()) {
    command_.capture_device = settings_.global.captureDevice;
  }
  segmenter_.emplace(static_cast<float>(settings_.asr.inputGain));
  const auto fail_start = [this](bool cancel_capture) {
    failed_ = true;
    if (cancel_capture) {
      RequestCancel();
    }
    done_.store(true, std::memory_order_release);
    if (deps_.event_sink != nullptr) {
      deps_.event_sink->OnStatusChanged(vinput::dbus::Status::Error, /*ime=*/false);
    }
    return false;
  };
#if VINPUT_ENABLE_LOCAL_ASR
  if (!deps_.vad_model_path.empty() && !segmenter_->LoadSilero(deps_.vad_model_path)) {
    VLOG_ERROR("failed to initialize continuous VAD from {}", deps_.vad_model_path);
    return fail_start(false);
  }
#endif

  paused_ = start_paused;
  if (!paused_ && !BeginCapture()) {
    return fail_start(false);
  }

  try {
    worker_ = std::thread([this] { WorkerMain(); });
  } catch (const std::exception& e) {
    VLOG_ERROR("failed to start continuous caption worker: {}", e.what());
    return fail_start(true);
  }
  return true;
}

void ContinuousCaptionRunner::SetPaused(bool paused) {
  if (stopped_ || failed_ || paused == paused_) {
    return;
  }
  paused_ = paused;
  if (paused_) {
    StopCaptureAndFlush();
    return;
  }
  if (!BeginCapture()) {
    Fail("failed to resume continuous audio capture");
  }
}

void ContinuousCaptionRunner::RequestStop(std::string scene) {
  if (stopped_ || failed_) {
    return;
  }
  stopped_ = true;
  {
    const std::scoped_lock lock(queue_mutex_);
    stop_scene_ = std::move(scene);
  }
  if (capturing_) {
    StopCaptureAndFlush();
  }
  CloseQueue();
}

void ContinuousCaptionRunner::RequestCancel() {
  if (stopping_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  stopped_ = true;
  if (capturing_ && deps_.capture != nullptr) {
    deps_.capture->Abort();
  }
  capturing_ = false;

  {
    const std::scoped_lock lock(queue_mutex_);
    queue_.clear();
    queued_samples_ = 0;
    queue_closed_ = true;
  }
  queue_cv_.notify_all();

  std::shared_ptr<vinput::daemon::asr::RecognitionSession> session;
  {
    const std::scoped_lock lock(inflight_mutex_);
    session = in_flight_session_;
  }
  if (session) {
    session->Interrupt();
  }
}

void ContinuousCaptionRunner::FinishIfWorkerDone() {
  const bool cancelled = stopping_.load(std::memory_order_acquire);
  if (!IsStopped()) {
    failed_ = true;
    RequestCancel();
  } else if (terminal_error_.has_value()) {
    failed_ = true;
  }
  if (!terminal_error_.has_value()) {
    return;
  }
  std::string message = std::move(*terminal_error_);
  terminal_error_.reset();
  if (!cancelled && deps_.event_sink != nullptr) {
    deps_.event_sink->OnNotification(
        vinput::daemon::notify::MakeDaemonErrorNotification(std::move(message)));
    deps_.event_sink->OnStatusChanged(vinput::dbus::Status::Error, /*ime=*/false);
  }
}

void ContinuousCaptionRunner::Poll() {
  const bool finished = HasFinished();
  if (!finished && capture_failed_->load(std::memory_order_acquire) && !failed_ && !stopped_) {
    Fail("continuous audio capture failed");
  }
  if (capturing_ && !finished) {
    DrainCapture(/*stopping=*/false);
  }
  DrainOutbox();
  if (finished) {
    FinishIfWorkerDone();
  }
}

void ContinuousCaptionRunner::Shutdown() {
  RequestCancel();
  if (worker_.joinable()) {
    worker_.join();
  }
  std::deque<OutboxEvent> discarded;
  {
    const std::scoped_lock lock(outbox_mutex_);
    discarded.swap(outbox_);
  }
}

std::string ContinuousCaptionRunner::GetStatus() const {
  if (failed_) {
    return vinput::dbus::kStatusError;
  }
  if (active_work_.load(std::memory_order_acquire)) {
    return vinput::dbus::kStatusInferring;
  }
  return vinput::dbus::kStatusIdle;
}

bool ContinuousCaptionRunner::BeginCapture() {
  if (deps_.capture == nullptr) {
    return false;
  }
  clock_.Begin(vinput::time::CurrentUnixTimestampMs());
  offered_samples_ = 0;
  token_timing_valid_from_ = 0;
  dropped_during_drain_ = false;
  capture_failed_->store(false, std::memory_order_release);
  if (segmenter_) {
    segmenter_->Reset();
  }

  std::string error;
  const auto failed_flag = capture_failed_;
  const auto wake = deps_.wake_owner;
  const auto on_error = [failed_flag, wake](std::string_view message) {
    VLOG_ERROR("continuous capture failed: {}", message);
    failed_flag->store(true, std::memory_order_release);
    if (wake) {
      wake();
    }
  };
  if (!deps_.capture->Begin(command_.capture_device, nullptr, on_error, &error)) {
    VLOG_ERROR("continuous capture failed: {}", error);
    return false;
  }
  capturing_ = true;
  return true;
}

void ContinuousCaptionRunner::StopCaptureAndFlush() {
  if (!capturing_) {
    return;
  }
  DrainCapture(/*stopping=*/true);
  if (capture_failed_->load(std::memory_order_acquire)) {
    Fail("continuous audio capture failed");
    return;
  }
  if (segmenter_.has_value()) {
    auto& segmenter = *segmenter_;
    EnqueueSegments(segmenter.Flush());
    segmenter.Reset();
  }
  capturing_ = false;
}

void ContinuousCaptionRunner::DrainCapture(bool stopping) {
  if (deps_.capture == nullptr || !segmenter_) {
    return;
  }
  const auto dropped_before = deps_.capture->DroppedSamples();
  std::vector<int16_t> chunk;
  if (stopping) {
    // Disconnect before draining so no new audio can arrive between two reads.
    chunk = deps_.capture->StopAndDrain();
  } else {
    deps_.capture->DrainAvailable([&chunk](std::span<const int16_t> pcm) {
      chunk.insert(chunk.end(), pcm.begin(), pcm.end());
    });
  }
  if (capture_failed_->load(std::memory_order_acquire)) {
    return;
  }

  const std::size_t dropped = deps_.capture->TakeDroppedSamples();
  if (const auto first_ns = deps_.capture->FirstBufferTimestampNs(); first_ns.has_value()) {
    clock_.ApplyFirstBuffer(*first_ns);
  }

  const auto start = offered_samples_;
  offered_samples_ += static_cast<int64_t>(chunk.size());
  if (dropped > 0) {
    VLOG_WARN("continuous capture dropped {} samples; advancing timeline cursor", dropped);
    offered_samples_ += static_cast<int64_t>(dropped);
  }
  // The counter gives no gap position. An overflow racing the read can also
  // affect audio still buffered for the next drain.
  if (dropped > 0 || dropped_during_drain_) {
    token_timing_valid_from_ = offered_samples_;
  }
  dropped_during_drain_ = dropped > dropped_before;
  if (!chunk.empty()) {
    EnqueueSegments(segmenter_->Feed(chunk, start));
  }
}

void ContinuousCaptionRunner::EnqueueSegments(
    std::vector<ContinuousCaptionGate::Segment> segments) {
  if (segments.empty()) {
    return;
  }
  {
    const std::scoped_lock lock(queue_mutex_);
    if (queue_closed_) {
      return;
    }
    for (auto& seg : segments) {
      if (seg.pcm.empty()) {
        continue;
      }
      Utterance utt{
          .start_ms = clock_.Ms(seg.start_sample),
          .end_ms = clock_.Ms(seg.end_sample),
          .pcm = std::move(seg.pcm),
          .token_timing_valid = seg.start_sample >= token_timing_valid_from_,
      };
      queued_samples_ += utt.pcm.size();
      queue_.push_back(std::move(utt));
    }
    // Active utterance lives inside the worker, never in queue_, so front() is always waiting.
    while (queued_samples_ > kMaxQueuedSamples && !queue_.empty()) {
      const auto& victim = queue_.front();
      VLOG_WARN("continuous recognition backlog exceeded 30s; dropping [{}, {}]", victim.start_ms,
                victim.end_ms);
      queued_samples_ -= victim.pcm.size();
      queue_.pop_front();
    }
  }
  queue_cv_.notify_one();
}

void ContinuousCaptionRunner::CloseQueue() {
  {
    const std::scoped_lock lock(queue_mutex_);
    queue_closed_ = true;
  }
  queue_cv_.notify_all();
}

void ContinuousCaptionRunner::PostOutbox(OutboxEvent event) {
  {
    const std::scoped_lock lock(outbox_mutex_);
    outbox_.push_back(std::move(event));
  }
  if (deps_.wake_owner) {
    deps_.wake_owner();
  }
}

void ContinuousCaptionRunner::DrainOutbox() {
  std::deque<OutboxEvent> local;
  {
    const std::scoped_lock lock(outbox_mutex_);
    if (outbox_.empty()) {
      return;
    }
    local.swap(outbox_);
  }
  if (deps_.event_sink == nullptr) {
    return;
  }
  for (const auto& event : local) {
    if (const auto* res = std::get_if<ResultEvent>(&event)) {
      deps_.event_sink->OnRecognitionResult(res->payload, /*ime=*/false, res->audio);
    } else if (const auto* status = std::get_if<StatusEvent>(&event)) {
      deps_.event_sink->OnStatusChanged(status->status, /*ime=*/false);
    } else if (const auto* note = std::get_if<NotificationEvent>(&event)) {
      deps_.event_sink->OnNotification(note->notification);
    }
  }
}

void ContinuousCaptionRunner::Fail(const std::string& reason) {
  if (failed_) {
    return;
  }
  failed_ = true;
  VLOG_ERROR("{}", reason);
  RequestCancel();
  PostOutbox(StatusEvent{.status = vinput::dbus::Status::Error});
}

void ContinuousCaptionRunner::WorkerMain() {
  const auto finish = vinput::MakeScopeExit([this] {
    deps_.create_asr_session = nullptr;
    done_.store(true, std::memory_order_release);
    if (deps_.wake_owner) {
      deps_.wake_owner();
    }
  });
  while (auto utt = PopNextUtterance()) {
    if (stopping_.load(std::memory_order_acquire)) {
      break;
    }
    if (!RunUtterance(std::move(*utt))) {
      break;
    }
  }
}

bool ContinuousCaptionRunner::RunUtterance(Utterance utt) {
  active_work_.store(true, std::memory_order_release);
  const auto clear_active =
      vinput::MakeScopeExit([this] { active_work_.store(false, std::memory_order_release); });
  try {
    return ProcessUtterance(std::move(utt));
  } catch (const std::exception& e) {
    if (!stopping_.load(std::memory_order_acquire)) {
      PostError(e.what());
    }
  } catch (...) {
    if (!stopping_.load(std::memory_order_acquire)) {
      PostError({});
    }
  }
  return true;
}

std::optional<ContinuousCaptionRunner::Utterance> ContinuousCaptionRunner::PopNextUtterance() {
  std::unique_lock<std::mutex> lock(queue_mutex_);
  queue_cv_.wait(lock, [this] { return !queue_.empty() || queue_closed_; });
  if (queue_.empty()) {
    return std::nullopt;
  }
  auto utt = std::move(queue_.front());
  queue_.pop_front();
  queued_samples_ -= utt.pcm.size();
  return utt;
}

void ContinuousCaptionRunner::EmitNotifications(const std::vector<std::string>& errors) {
  for (const auto& error : errors) {
    if (!error.empty()) {
      VLOG_ERROR("continuous processing error: {}", error);
      PostOutbox(NotificationEvent{.notification =
                                       vinput::daemon::notify::MakeDaemonErrorNotification(error)});
    }
  }
}

void ContinuousCaptionRunner::PostError(std::string message) {
  if (message.empty()) {
    message = _("Failed to finish recognition session.");
  }
  PostOutbox(NotificationEvent{
      .notification = vinput::daemon::notify::MakeDaemonErrorNotification(std::move(message))});
  PostOutbox(StatusEvent{.status = vinput::dbus::Status::Error});
}

vinput::Expected<FinalTranscript>
ContinuousCaptionRunner::RecognizeUtterance(const std::shared_ptr<asr::RecognitionSession>& session,
                                            asr::AudioDeliveryMode mode, std::vector<int16_t> pcm) {
  bool cancelled = false;
  {
    const std::scoped_lock lock(inflight_mutex_);
    cancelled = stopping_.load(std::memory_order_acquire);
    if (!cancelled) {
      in_flight_session_ = session;
    }
  }
  if (cancelled) {
    session->Interrupt();
    return FinalTranscript{};
  }
  const auto clear = vinput::MakeScopeExit([this] {
    const std::scoped_lock lock(inflight_mutex_);
    in_flight_session_.reset();
  });
  return FinishRecognition(*session, std::move(pcm), mode, settings_.asr.normalizeAudio);
}

bool ContinuousCaptionRunner::HandleSessionOpenError(
    const vinput::daemon::asr::SessionOpenError& err) {
  const std::string message =
      err.message.empty() ? _("Failed to start recognition session.") : err.message;
  if (err.kind == vinput::daemon::asr::SessionOpenErrorKind::BackendLoadFailed) {
    if (!stopping_.load(std::memory_order_acquire)) {
      terminal_error_ = message;
    }
    return false;
  }
  PostError(message);
  return true;
}

bool ContinuousCaptionRunner::ProcessUtterance(Utterance utt) {
  if (stopping_.load(std::memory_order_acquire)) {
    return true;
  }
  const auto range = vinput::client::AudioTimeRange{.start_ms = utt.start_ms, .end_ms = utt.end_ms};
  // Pad confirmed short utterances for backends enforcing a minimum input size
  // while preserving the real unpadded AudioTimeRange on the committed event.
  if (utt.pcm.size() < vinput::daemon::asr::kMinSamplesForRecognition) {
    utt.pcm.resize(vinput::daemon::asr::kMinSamplesForRecognition, 0);
  }
  vinput::audio::ApplyGainI16(utt.pcm, static_cast<float>(settings_.asr.inputGain));

  if (!deps_.create_asr_session) {
    PostError(_("Failed to start recognition session."));
    return true;
  }
  auto opened = deps_.create_asr_session({});
  if (!opened) {
    return HandleSessionOpenError(opened.error());
  }
  if (stopping_.load(std::memory_order_acquire)) {
    opened->session->Cancel();
    return true;
  }

  std::shared_ptr<vinput::daemon::asr::RecognitionSession> session = std::move(opened->session);
  auto result = RecognizeUtterance(session, opened->descriptor.capabilities.audio_delivery_mode,
                                   std::move(utt.pcm));
  session.reset();

  if (stopping_.load(std::memory_order_acquire)) {
    return true;
  }
  if (!result) {
    PostError(std::move(result.error()));
    return true;
  }
  if (result->text.empty()) {
    return true;
  }
  if (!utt.token_timing_valid) {
    result->tokens.clear();
  }
  CommitFinalText(std::move(*result), range);
  return true;
}

void ContinuousCaptionRunner::CommitFinalText(FinalTranscript transcript,
                                              const vinput::client::AudioTimeRange& range) {
  std::string scene_id;
  {
    const std::scoped_lock lock(queue_mutex_);
    scene_id = stop_scene_.value_or(std::string{});
  }

  RecognitionPipelineResult result;
  if (deps_.run_postprocess) {
    const PostprocessRequest req{
        .text = std::move(transcript.text),
        .scene_id = std::move(scene_id),
        .is_command = (command_.mode == "command"),
        .selected_text = command_.selected_text,
    };
    result = deps_.run_postprocess(req, settings_, nullptr, &stopping_);
  } else {
    result.payload.commitText = std::move(transcript.text);
  }
  if (stopping_.load(std::memory_order_acquire)) {
    return;
  }
  if (command_.mode != "command") {
    result.payload.raw_tokens = std::move(transcript.tokens);
  }
  EmitNotifications(result.errors);
  if (!result.payload.commitText.empty()) {
    PostOutbox(ResultEvent{.payload = std::move(result.payload), .audio = range});
  }
}

} // namespace vinput::daemon::runtime
