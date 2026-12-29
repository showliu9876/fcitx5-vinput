#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/client/client_command.h"
#include "common/client/client_event.h"
#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"
#include "common/notify/notification_bridge.h"

#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/audio/audio_input_source.h"
#include "daemon/runtime/continuous_caption_gate.h"
#include "daemon/runtime/recognition_pipeline.h"

namespace vinput::daemon::runtime {

struct ContinuousCaptionDependencies {
  using ConfigLoader = std::function<CoreConfig()>;
  using AsrSessionFactory = std::function<std::unique_ptr<vinput::daemon::asr::RecognitionSession>(
      const CoreConfig& settings, vinput::daemon::asr::BackendDescriptor* descriptor,
      std::string* error, const std::function<void()>& wake_callback)>;
  using PostprocessRunner = std::function<RecognitionPipelineResult(
      const PostprocessRequest& request, const CoreConfig& settings,
      const std::function<void()>& on_enter_postprocessing, const std::atomic<bool>* cancel_flag)>;

  std::unique_ptr<vinput::daemon::audio::AudioInputSource> capture;
  ConfigLoader load_config;
  AsrSessionFactory create_asr_session;
  PostprocessRunner run_postprocess;
  std::string vad_model_path;
  std::function<void(const vinput::result::Payload&, const vinput::client::AudioTimeRange&)>
      on_result;
  std::function<void(vinput::dbus::Status)> on_status;
  std::function<void(const vinput::notify::Notification&)> on_notification;
  std::function<void()> wake_owner;
};

// Owns one continuous headless caption pipeline:
//   AudioInputSource -> CaptureClock -> ContinuousCaptionGate
//   -> bounded waiting queue -> sequential recognition worker -> outbox.
// All public control methods and Poll() run on the owner event-loop thread.
// RequestCancel() is non-blocking so exited clients never stall the daemon loop.
class ContinuousCaptionRunner {
public:
  explicit ContinuousCaptionRunner(ContinuousCaptionDependencies deps);
  ~ContinuousCaptionRunner();

  ContinuousCaptionRunner(const ContinuousCaptionRunner&) = delete;
  ContinuousCaptionRunner& operator=(const ContinuousCaptionRunner&) = delete;
  ContinuousCaptionRunner(ContinuousCaptionRunner&&) = delete;
  ContinuousCaptionRunner& operator=(ContinuousCaptionRunner&&) = delete;

  bool Start(const vinput::client::StartCommand& command, bool start_paused);
  void SetPaused(bool paused);
  void RequestStop(std::string scene);
  void RequestCancel();
  void Poll();
  void Shutdown();

  [[nodiscard]] bool HasFinished() const noexcept { return done_.load(std::memory_order_acquire); }
  [[nodiscard]] bool IsCapturing() const noexcept { return capturing_; }
  [[nodiscard]] bool IsStopped() const noexcept { return stopped_ || failed_; }
  [[nodiscard]] std::string GetStatus() const;

private:
  struct CaptureClock {
    int64_t epoch_ms = 0;
    bool first_applied = false;

    void Begin(int64_t wall_ms) noexcept;
    void ApplyFirstBuffer(int64_t first_ns) noexcept;
    [[nodiscard]] int64_t Ms(int64_t sample) const noexcept;
  };

  struct Utterance {
    int64_t start_ms = 0;
    int64_t end_ms = 0;
    std::vector<int16_t> pcm;
    bool token_timing_valid = true;
  };

  struct ResultEvent {
    vinput::result::Payload payload{};
    vinput::client::AudioTimeRange audio{};
  };
  struct StatusEvent {
    vinput::dbus::Status status = vinput::dbus::Status::Idle;
  };
  struct NotificationEvent {
    vinput::notify::Notification notification{};
  };
  using OutboxEvent = std::variant<ResultEvent, StatusEvent, NotificationEvent>;

  bool BeginCapture();
  void StopCaptureAndFlush();
  void DrainCapture(bool stopping);
  void EnqueueSegments(std::vector<ContinuousCaptionGate::Segment> segments);
  void CloseQueue();
  void PostOutbox(OutboxEvent event);
  void DrainOutbox();
  void Fail(const std::string& reason);

  void WorkerMain();
  std::optional<Utterance> PopNextUtterance();
  void ClearInFlight();
  bool RecognizeUtterance(const std::shared_ptr<vinput::daemon::asr::RecognitionSession>& session,
                          const vinput::daemon::asr::BackendDescriptor& descriptor,
                          std::vector<int16_t>& pcm,
                          vinput::daemon::asr::RecognitionEvent& final_event,
                          std::string& recognition_error);
  void ProcessUtterance(Utterance utt);
  void CommitFinalText(vinput::daemon::asr::RecognitionEvent final_event,
                       const vinput::client::AudioTimeRange& range);
  void PostError(const std::string& message);
  void EmitNotifications(const std::vector<std::string>& errors);

  ContinuousCaptionDependencies deps_;
  vinput::client::StartCommand command_;
  CoreConfig settings_;
  std::optional<ContinuousCaptionGate> segmenter_;
  CaptureClock clock_;
  int64_t offered_samples_ = 0;
  int64_t token_timing_valid_from_ = 0;
  bool dropped_during_drain_ = false;
  std::shared_ptr<std::atomic<bool>> capture_failed_ = std::make_shared<std::atomic<bool>>(false);
  bool paused_ = true;
  bool capturing_ = false;
  bool stopped_ = false;
  bool failed_ = false;
  std::optional<std::string> stop_scene_;

  std::mutex queue_mutex_;
  std::condition_variable queue_cv_;
  std::deque<Utterance> queue_;
  std::size_t queued_samples_ = 0;
  bool queue_closed_ = false;

  std::mutex inflight_mutex_;
  std::shared_ptr<vinput::daemon::asr::RecognitionSession> in_flight_session_;
  std::shared_ptr<std::atomic<bool>> in_flight_cancel_flag_;

  std::mutex outbox_mutex_;
  std::deque<OutboxEvent> outbox_;

  std::atomic<bool> stopping_{false};
  std::atomic<bool> active_work_{false};
  std::atomic<bool> done_{false};
  std::thread worker_;
};

} // namespace vinput::daemon::runtime
