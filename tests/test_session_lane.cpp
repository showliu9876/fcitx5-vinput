#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/client/client_command.h"
#include "common/client/client_event.h"
#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"
#include "common/notify/notification_bridge.h"
#include "common/utils/time_utils.h"

#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/audio/audio_input_source.h"
#include "daemon/audio/mock_audio_input_source.h"
#include "daemon/audio/output_ducker.h"
#include "daemon/runtime/continuous_caption_runner.h"
#include "daemon/runtime/lane_event_sink.h"
#include "daemon/runtime/recognition_pipeline.h"
#include "daemon/runtime/session_lane.h"

namespace {

void AssertTrue(bool condition, const char* message, const char* file, int line) {
  if (!condition) {
    std::fprintf(stderr, "Assertion failed: %s at %s:%d\n", message, file, line);
    std::abort();
  }
}

#define TEST_ASSERT(cond) AssertTrue((cond), #cond, __FILE__, __LINE__)

using vinput::daemon::asr::AudioDeliveryMode;
using vinput::daemon::asr::BackendDescriptor;
using vinput::daemon::asr::RecognitionEvent;
using vinput::daemon::asr::RecognitionEventKind;
using vinput::daemon::asr::RecognitionSession;
using vinput::daemon::audio::FakeVolumeAdapter;
using vinput::daemon::audio::MockAudioInputSource;
using vinput::daemon::audio::OutputDucker;
using vinput::daemon::runtime::LaneEventSink;
using vinput::daemon::runtime::LanePhase;
using vinput::daemon::runtime::PostprocessRequest;
using vinput::daemon::runtime::RecognitionPipelineResult;
using vinput::daemon::runtime::SessionLane;
using vinput::daemon::runtime::SessionLaneDependencies;

class RecordingSink final : public LaneEventSink {
public:
  void OnStatusChanged(vinput::dbus::Status status, bool ime) override {
    const std::scoped_lock lock(mutex_);
    statuses_.emplace_back(status, ime);
  }

  void OnPartialText(std::string_view text, bool ime) override {
    const std::scoped_lock lock(mutex_);
    partials_.emplace_back(std::string(text), ime);
  }

  void OnRecognitionResult(const vinput::result::Payload& payload, bool ime,
                           std::optional<vinput::client::AudioTimeRange> audio) override {
    const std::scoped_lock lock(mutex_);
    last_audio_ = audio;
    results_.emplace_back(payload, ime);
  }

  [[nodiscard]] std::optional<vinput::client::AudioTimeRange> LastAudio() const {
    const std::scoped_lock lock(mutex_);
    return last_audio_;
  }

  void OnNotification(const vinput::notify::Notification& notification) override {
    const std::scoped_lock lock(mutex_);
    notifications_.push_back(notification);
  }

  [[nodiscard]] std::vector<std::pair<vinput::dbus::Status, bool>> Statuses() const {
    const std::scoped_lock lock(mutex_);
    return statuses_;
  }

  [[nodiscard]] std::vector<std::pair<std::string, bool>> Partials() const {
    const std::scoped_lock lock(mutex_);
    return partials_;
  }

  [[nodiscard]] std::vector<std::pair<vinput::result::Payload, bool>> Results() const {
    const std::scoped_lock lock(mutex_);
    return results_;
  }

  [[nodiscard]] std::vector<vinput::notify::Notification> Notifications() const {
    const std::scoped_lock lock(mutex_);
    return notifications_;
  }

  [[nodiscard]] bool HasStatus(vinput::dbus::Status target) const {
    const std::scoped_lock lock(mutex_);
    return std::ranges::any_of(statuses_,
                               [target](const auto& entry) { return entry.first == target; });
  }

private:
  mutable std::mutex mutex_;
  std::vector<std::pair<vinput::dbus::Status, bool>> statuses_;
  std::vector<std::pair<std::string, bool>> partials_;
  std::vector<std::pair<vinput::result::Payload, bool>> results_;
  std::optional<vinput::client::AudioTimeRange> last_audio_;
  std::vector<vinput::notify::Notification> notifications_;
};

class ScriptedSession final : public RecognitionSession {
public:
  struct FinishScript {
    std::optional<std::string> push_error = std::nullopt;
    bool throw_on_finish = false;
    bool ok = true;
    std::string error;
    std::vector<RecognitionEvent> events{{RecognitionEventKind::FinalText, "ok", {}, {}}};
  };

  struct SharedState {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<int16_t> received_pcm;
    bool cancelled = false;
    bool interrupted = false;
    bool finished = false;
    bool block_finish_until_interrupt = false;
    bool block_finish_until_released = false;
    bool finish_released = false;
    bool finish_entered = false;
    bool mid_session_final_emitted = false;
    std::string mid_session_final_text;
    FinishScript finish;
    std::function<PreviewJob(std::span<const int16_t>)> make_preview;
  };

  explicit ScriptedSession(std::shared_ptr<SharedState> state) : state_(std::move(state)) {}

  PreviewJob MakePreview(std::span<const int16_t> pcm) override {
    if (!state_->make_preview) {
      return {};
    }
    return state_->make_preview(pcm);
  }

  bool PushAudio(std::span<const int16_t> pcm, std::string* error) override {
    const std::scoped_lock lock(state_->mutex);
    if (state_->cancelled) {
      if (error != nullptr) {
        *error = "cancelled";
      }
      return false;
    }
    if (state_->finish.push_error.has_value()) {
      if (error != nullptr) {
        *error = *state_->finish.push_error;
      }
      return false;
    }
    state_->received_pcm.insert(state_->received_pcm.end(), pcm.begin(), pcm.end());
    if (!state_->mid_session_final_emitted && !state_->mid_session_final_text.empty()) {
      state_->mid_session_final_emitted = true;
      const auto& text = state_->mid_session_final_text;
      events_.push_back({RecognitionEventKind::FinalText, text, {}, {{text, 20}}});
    }
    return true;
  }

  bool Finish(std::string* error) override {
    std::unique_lock<std::mutex> lock(state_->mutex);
    if (state_->block_finish_until_released) {
      state_->finish_entered = true;
      state_->cv.notify_all();
      state_->cv.wait(lock, [this] { return state_->finish_released; });
    }
    if (state_->block_finish_until_interrupt) {
      state_->finish_entered = true;
      state_->cv.notify_all();
      state_->cv.wait(lock, [this] { return state_->interrupted || state_->cancelled; });
      if (error != nullptr) {
        *error = "interrupted";
      }
      return false;
    }
    if (state_->cancelled) {
      if (error != nullptr) {
        *error = "cancelled";
      }
      return false;
    }
    state_->finished = true;
    if (state_->finish.throw_on_finish) {
      throw std::runtime_error("");
    }
    if (error != nullptr) {
      *error = state_->finish.error;
    }
    const auto& events = state_->finish.events;
    events_.insert(events_.end(), events.begin(), events.end());
    events_.push_back({RecognitionEventKind::Completed, {}, {}, {}});
    return state_->finish.ok;
  }

  void Cancel() override {
    {
      const std::scoped_lock lock(state_->mutex);
      state_->cancelled = true;
    }
    state_->cv.notify_all();
  }

  void Interrupt() noexcept override {
    {
      const std::scoped_lock lock(state_->mutex);
      state_->interrupted = true;
    }
    state_->cv.notify_all();
  }

  std::vector<RecognitionEvent> PollEvents() override {
    auto out = std::move(events_);
    events_.clear();
    return out;
  }

private:
  std::shared_ptr<SharedState> state_;
  std::vector<RecognitionEvent> events_;
};

CoreConfig MakeTestConfig(bool duck = false) {
  CoreConfig cfg;
  cfg.asr.inputGain = 1.0;
  cfg.asr.normalizeAudio = false;
  cfg.global.duckOutputWhileRecording = duck;
  cfg.global.duckOutputVolume = 0.2;
  return cfg;
}

void PumpUntilIdle(SessionLane& lane, int max_iters = 100) {
  for (int i = 0; i < max_iters && !lane.IsIdle(); ++i) {
    lane.ProcessPendingEvents();
    if (!lane.IsIdle()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
}

void TestReadinessGatingAndSampleOrdering() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  auto session_state = std::make_shared<ScriptedSession::SharedState>();

  std::mutex gate_mutex;
  std::condition_variable gate_cv;
  bool allow_asr_ready = false;

  SessionLaneDependencies deps{
      .audio_source = &source,
      .event_sink = &sink,
      .output_ducker = nullptr,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session =
          [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
              const std::function<void()>&) {
            std::unique_lock<std::mutex> lock(gate_mutex);
            gate_cv.wait(lock, [&] { return allow_asr_ready; });
            desc->provider_id = "mock";
            desc->backend_id = "mock-chunked";
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Chunked;
            return std::make_unique<ScriptedSession>(session_state);
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
      .warn_on_clipped_head = false,
  };

  SessionLane lane(std::move(deps));
  TEST_ASSERT(lane.Start(true, false).ok);
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Starting);
  TEST_ASSERT(lane.GetStatus() == vinput::dbus::kStatusStarting);

  const auto before_audio = vinput::time::CurrentUnixTimestampMs();
  // Push 801 tagged samples while ASR session creation is still blocked.
  std::vector<int16_t> startup(801);
  for (std::size_t i = 0; i < startup.size(); ++i) {
    startup[i] = static_cast<int16_t>(i + 1);
  }
  source.PushSamples(startup);
  lane.ProcessPendingEvents();

  // Must remain Starting (never Recording) until ASR is also ready.
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Starting);
  TEST_ASSERT(!sink.HasStatus(vinput::dbus::Status::Recording));

  // Unblock ASR session creation.
  {
    const std::scoped_lock lock(gate_mutex);
    allow_asr_ready = true;
  }
  gate_cv.notify_all();

  for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
    lane.ProcessPendingEvents();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);
  TEST_ASSERT(sink.HasStatus(vinput::dbus::Status::Recording));

  // Push 799 + 800 + 6000 = 7599 more samples (total 8400 >= 8000), crossing 799/800/801
  // boundaries.
  std::vector<int16_t> live1(799);
  for (std::size_t i = 0; i < live1.size(); ++i) {
    live1[i] = static_cast<int16_t>(802 + i);
  }
  source.PushSamples(live1);
  lane.ProcessPendingEvents();

  std::vector<int16_t> live2(6800);
  for (std::size_t i = 0; i < live2.size(); ++i) {
    live2[i] = static_cast<int16_t>(1601 + i);
  }
  source.PushSamples(live2);
  lane.ProcessPendingEvents();

  // Push a tail chunk without draining first so DrainTailOnStop() delivers it at Stop().
  std::vector<int16_t> tail(250);
  for (std::size_t i = 0; i < tail.size(); ++i) {
    tail[i] = static_cast<int16_t>(8401 + i);
  }
  source.PushSamples(tail);

  TEST_ASSERT(lane.Stop(true, "").ok);
  TEST_ASSERT(!source.IsRecording());
  PumpUntilIdle(lane);
  TEST_ASSERT(lane.IsIdle());

  const std::scoped_lock lock(session_state->mutex);
  TEST_ASSERT(session_state->finished);
  const auto audio = sink.LastAudio();
  TEST_ASSERT(audio && audio->start_ms >= before_audio - 1);
  TEST_ASSERT(audio && audio->end_ms - audio->start_ms == 8650 / 16);
  TEST_ASSERT(session_state->received_pcm.size() == 8650);
  for (std::size_t i = 0; i < 8650; ++i) {
    TEST_ASSERT(session_state->received_pcm[i] == static_cast<int16_t>(i + 1));
  }
  TEST_ASSERT(sink.Results().size() == 1);
  TEST_ASSERT(sink.Results()[0].first.commitText == "ok");
}

void TestFastReleaseBeforeFirstBuffer() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  auto session_state = std::make_shared<ScriptedSession::SharedState>();

  SessionLaneDependencies deps{
      .audio_source = &source,
      .event_sink = &sink,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session =
          [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
              const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            return std::make_unique<ScriptedSession>(session_state);
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
      .warn_on_clipped_head = false,
  };

  SessionLane lane(std::move(deps));
  TEST_ASSERT(lane.Start(true, false).ok);
  TEST_ASSERT(lane.Stop(true, "").ok);
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Stopping);

  // Deliver 8500 silent samples after Stop was already requested.
  const std::vector<int16_t> pcm(8500, 0);
  source.PushSamples(pcm);
  PumpUntilIdle(lane);

  TEST_ASSERT(lane.IsIdle());
  TEST_ASSERT(!sink.HasStatus(vinput::dbus::Status::Recording));
  TEST_ASSERT(sink.HasStatus(vinput::dbus::Status::Stopping));
  TEST_ASSERT(sink.HasStatus(vinput::dbus::Status::Inferring));
  TEST_ASSERT(sink.Results().size() == 1);
  const auto audio = sink.LastAudio();
  TEST_ASSERT(audio && audio->end_ms - audio->start_ms == 8500 / 16);
}

void TestReadinessTimeoutFallback() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  auto session_state = std::make_shared<ScriptedSession::SharedState>();

  SessionLaneDependencies deps{
      .audio_source = &source,
      .event_sink = &sink,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session =
          [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
              const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            return std::make_unique<ScriptedSession>(session_state);
          },
      .run_postprocess = nullptr,
      .warn_on_clipped_head = true,
      .first_buffer_ready_timeout = std::chrono::milliseconds(25),
  };

  SessionLane lane(std::move(deps));
  TEST_ASSERT(lane.Start(true, false).ok);
  // Boundedly wait for both the readiness timeout and the ASR-ready event instead of
  // assuming worker scheduling completes within a fixed sleep.
  for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
    lane.ProcessPendingEvents();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);
  TEST_ASSERT(sink.HasStatus(vinput::dbus::Status::Recording));

  // Even when the first chunk arrives after timeout transitioned to Recording,
  // speech-level energy on that first chunk should be logged without noisy notification.
  const std::vector<int16_t> first_speech(160, 2000);
  source.PushSamples(first_speech);
  lane.ProcessPendingEvents();
  TEST_ASSERT(sink.Notifications().empty());

  TEST_ASSERT(lane.Cancel(true, false).ok);
  TEST_ASSERT(!source.IsRecording());
  TEST_ASSERT(lane.IsIdle());
}

void TestStopUsesFirstBufferTimestampAfterReadinessTimeout() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  auto session_state = std::make_shared<ScriptedSession::SharedState>();

  SessionLaneDependencies deps{
      .audio_source = &source,
      .event_sink = &sink,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session =
          [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
              const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            return std::make_unique<ScriptedSession>(session_state);
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
      .warn_on_clipped_head = false,
      .first_buffer_ready_timeout = std::chrono::milliseconds(25),
  };

  SessionLane lane(std::move(deps));
  TEST_ASSERT(lane.Start(true, false).ok);
  for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
    lane.ProcessPendingEvents();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);

  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  const auto push_ms = vinput::time::CurrentUnixTimestampMs();
  source.PushSamples(std::vector<int16_t>(8500, 0));
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  // Stop before the first-buffer event is pumped; the timestamp must still come from capture.
  TEST_ASSERT(lane.Stop(true, "").ok);
  PumpUntilIdle(lane);

  TEST_ASSERT(lane.IsIdle());
  const auto audio = sink.LastAudio();
  TEST_ASSERT(audio && audio->end_ms - audio->start_ms == 8500 / 16);
  TEST_ASSERT(audio && audio->start_ms >= push_ms - 20);
  TEST_ASSERT(audio && audio->start_ms <= push_ms + 20);
}

void TestClippedHeadWarningAndShortDiscardFeedback() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  auto session_state = std::make_shared<ScriptedSession::SharedState>();

  SessionLaneDependencies deps{
      .audio_source = &source,
      .event_sink = &sink,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session =
          [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
              const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            return std::make_unique<ScriptedSession>(session_state);
          },
      .run_postprocess = nullptr,
      .warn_on_clipped_head = true,
  };

  SessionLane lane(std::move(deps));
  TEST_ASSERT(lane.Start(true, false).ok);

  // First buffer already contains speech-level energy (2000) and is < 8000 samples.
  const std::vector<int16_t> short_speech(799, 2000);
  source.PushSamples(short_speech);
  for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
    lane.ProcessPendingEvents();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);
  TEST_ASSERT(lane.Stop(true, "").ok);
  PumpUntilIdle(lane);

  const auto notes = sink.Notifications();
  TEST_ASSERT(notes.empty());
  TEST_ASSERT(session_state->cancelled);
}

void TestCancelImmediateStartAndDuckerIsolation() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  auto volume_adapter = std::make_shared<FakeVolumeAdapter>(1.0);
  OutputDucker ducker(volume_adapter);

  std::mutex gate_mutex;
  std::condition_variable gate_cv;
  bool release_gen1 = false;
  bool gen1_entered = false;
  std::atomic<int> create_calls{0};
  auto gen1_state = std::make_shared<ScriptedSession::SharedState>();
  auto gen2_state = std::make_shared<ScriptedSession::SharedState>();

  SessionLaneDependencies deps{
      .audio_source = &source,
      .event_sink = &sink,
      .output_ducker = &ducker,
      .load_config = [] { return MakeTestConfig(/*duck=*/true); },
      .create_asr_session =
          [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
              const std::function<void()>&) {
            const int call = ++create_calls;
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            if (call == 1) {
              {
                const std::scoped_lock lock(gate_mutex);
                gen1_entered = true;
              }
              gate_cv.notify_all();
              std::unique_lock<std::mutex> lock(gate_mutex);
              gate_cv.wait(lock, [&] { return release_gen1; });
              return std::make_unique<ScriptedSession>(gen1_state);
            }
            return std::make_unique<ScriptedSession>(gen2_state);
          },
      .run_postprocess = nullptr,
      .warn_on_clipped_head = false,
  };

  SessionLane lane(std::move(deps));
  TEST_ASSERT(lane.Start(true, false).ok);

  // Wait deterministically until the worker has claimed generation 1's CreateSession and
  // is blocked inside the factory; otherwise generation 2's task could replace generation
  // 1's unclaimed task and generation 1 would never be created (SubmitWorkerTask overwrites
  // pending_task_).
  {
    std::unique_lock<std::mutex> lock(gate_mutex);
    TEST_ASSERT(gate_cv.wait_for(lock, std::chrono::seconds(5), [&] { return gen1_entered; }));
  }

  const auto first_session_id = lane.CurrentSessionId();
  TEST_ASSERT(first_session_id != 0);
  TEST_ASSERT(lane.Cancel(true, false).ok);
  TEST_ASSERT(lane.IsIdle());

  // Immediately start generation 2 while generation 1's CreateSession is still blocked.
  TEST_ASSERT(lane.Start(true, false).ok);
  const std::vector<int16_t> silence(160, 0);
  source.PushSamples(silence);

  // Release the generation-1 factory first: the single worker must finish the blocked
  // call before it can process generation 2's task and let it reach Recording.
  {
    const std::scoped_lock lock(gate_mutex);
    release_gen1 = true;
  }
  gate_cv.notify_all();
  for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
    lane.ProcessPendingEvents();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);

  // Deliver the old EOF only after the next recording is active.
  const auto second_session_id = lane.CurrentSessionId();
  TEST_ASSERT(second_session_id != first_session_id);
  lane.NotifySourceEof(first_session_id);
  lane.ProcessPendingEvents();
  TEST_ASSERT(lane.CurrentSessionId() == second_session_id);
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);
  TEST_ASSERT(source.IsRecording());

  // Generation 1's late session is retired without restoring generation 2's ducked volume.
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  lane.ProcessPendingEvents();

  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);
  TEST_ASSERT(gen1_state->cancelled);
  TEST_ASSERT(!gen2_state->cancelled);
  TEST_ASSERT(volume_adapter->CurrentVolume() < 0.5);

  TEST_ASSERT(lane.Cancel(true, false).ok);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  TEST_ASSERT(volume_adapter->CurrentVolume() > 0.9);
}

void TestInjectTextConcurrencyAndPostprocessCancel() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;

  SessionLaneDependencies deps{
      .audio_source = &source,
      .event_sink = &sink,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session = nullptr,
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&,
             const std::function<void()>& on_enter, const std::atomic<bool>* cancel_flag) {
            if (on_enter) {
              on_enter();
            }
            while (cancel_flag != nullptr && !cancel_flag->load(std::memory_order_acquire)) {
              std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            RecognitionPipelineResult res;
            res.payload.commitText = req.text + " (llm)";
            return res;
          },
  };

  SessionLane lane(std::move(deps));
  TEST_ASSERT(lane.InjectText(true, vinput::client::InjectStage::Final, "raw text", "polish").ok);
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Postprocessing);

  // Concurrent Start must be rejected while InjectText postprocessing is active.
  TEST_ASSERT(!lane.Start(true, false).ok);

  // Cancel with commit_raw_text=true must commit raw text and return to Idle.
  TEST_ASSERT(lane.Cancel(true, true).ok);
  PumpUntilIdle(lane);
  TEST_ASSERT(lane.IsIdle());
  TEST_ASSERT(sink.Results().size() == 1);
  TEST_ASSERT(sink.Results()[0].first.commitText == "raw text");
  TEST_ASSERT(!sink.LastAudio().has_value());
}

void TestStreamErrorAndShutdownInterrupt() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  auto gen1_state = std::make_shared<ScriptedSession::SharedState>();
  auto gen2_state = std::make_shared<ScriptedSession::SharedState>();
  gen2_state->block_finish_until_interrupt = true;

  std::mutex gate_mutex;
  std::condition_variable gate_cv;
  bool gen1_entered = false;
  std::atomic<int> create_calls{0};
  SessionLaneDependencies deps{
      .audio_source = &source,
      .event_sink = &sink,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session =
          [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
              const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            const int call = create_calls.fetch_add(1);
            if (call == 0) {
              {
                const std::scoped_lock lock(gate_mutex);
                gen1_entered = true;
              }
              gate_cv.notify_all();
              return std::make_unique<ScriptedSession>(gen1_state);
            }
            return std::make_unique<ScriptedSession>(gen2_state);
          },
      .run_postprocess = nullptr,
      .warn_on_clipped_head = false,
  };

  SessionLane lane(std::move(deps));
  TEST_ASSERT(lane.Start(true, false).ok);
  source.SimulateError("pipewire node vanished");
  PumpUntilIdle(lane);
  TEST_ASSERT(!source.IsRecording());
  TEST_ASSERT(lane.IsIdle());
  TEST_ASSERT(sink.HasStatus(vinput::dbus::Status::Error));

  // Wait deterministically until the worker has claimed generation 1's CreateSession task;
  // otherwise generation 2's Start() could overwrite pending_task_ before the worker wakes
  // up, causing generation 2 to receive gen1_state instead of gen2_state.
  {
    std::unique_lock<std::mutex> lock(gate_mutex);
    TEST_ASSERT(gate_cv.wait_for(lock, std::chrono::seconds(5), [&] { return gen1_entered; }));
  }

  // Now start a recording that enters Inferring and blocks in Finish(), then call Shutdown().
  TEST_ASSERT(lane.Start(true, false).ok);
  const std::vector<int16_t> pcm(8500, 0);
  source.PushSamples(pcm);
  for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
    lane.ProcessPendingEvents();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);
  TEST_ASSERT(lane.Stop(true, "").ok);
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Inferring);

  // Wait until the worker is actually parked inside Finish() before interrupting it.
  {
    std::unique_lock<std::mutex> lock(gen2_state->mutex);
    TEST_ASSERT(gen2_state->cv.wait_for(lock, std::chrono::seconds(5),
                                        [&] { return gen2_state->finish_entered; }));
  }
  lane.Shutdown();
  TEST_ASSERT(gen2_state->interrupted);
  TEST_ASSERT(lane.IsIdle());
}

void TestInjectTextDuringRecording() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  auto session_state = std::make_shared<ScriptedSession::SharedState>();

  SessionLaneDependencies deps{
      .audio_source = &source,
      .event_sink = &sink,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session =
          [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
              const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            return std::make_unique<ScriptedSession>(session_state);
          },
      .run_postprocess = nullptr,
  };

  SessionLane lane(std::move(deps));
  TEST_ASSERT(lane.Start(true, false).ok);
  const std::vector<int16_t> silence(160, 0);
  source.PushSamples(silence);
  for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
    lane.ProcessPendingEvents();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);

  // Phone-style injection without a scene is synchronous and must not disturb the
  // active recording session.
  TEST_ASSERT(
      lane.InjectText(true, vinput::client::InjectStage::Final, "phone text", /*scene_id=*/"").ok);
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);
  {
    const auto results = sink.Results();
    TEST_ASSERT(results.size() == 1);
    TEST_ASSERT(results[0].first.commitText == "phone text");
  }

  // The recording still finishes normally and delivers its own result afterwards.
  const std::vector<int16_t> pcm(8500, 0);
  source.PushSamples(pcm);
  TEST_ASSERT(lane.Stop(true, "").ok);
  PumpUntilIdle(lane);
  TEST_ASSERT(lane.IsIdle());
  TEST_ASSERT(sink.Results().size() == 2);
}

void TestStreamingPushFailureDoesNotDeadlockConsumerLock() {
  class LockedDrainSource final : public vinput::daemon::audio::AudioInputSource {
  public:
    bool Begin(std::string_view, FirstBufferCallback on_first, ErrorCallback,
               std::string*) override {
      recording_ = true;
      on_first_ = std::move(on_first);
      return true;
    }
    std::vector<int16_t> StopAndDrain() override {
      const std::scoped_lock lock(consumer_mutex_);
      recording_ = false;
      return {};
    }
    void Abort() override {
      const std::scoped_lock lock(consumer_mutex_);
      recording_ = false;
    }
    std::size_t DrainAvailable(SampleConsumer consumer) override {
      const std::scoped_lock lock(consumer_mutex_);
      if (!pending_.empty()) {
        if (on_first_) {
          auto cb = std::move(on_first_);
          cb(1);
        }
        consumer(pending_);
        const std::size_t n = pending_.size();
        pending_.clear();
        return n;
      }
      return 0;
    }
    [[nodiscard]] bool IsRecording() const override { return recording_; }
    [[nodiscard]] std::size_t DroppedSamples() const noexcept override { return 0; }
    void ResetDropCounters() noexcept override {}
    [[nodiscard]] std::size_t TakeDroppedSamples() noexcept override { return 0; }
    [[nodiscard]] std::optional<long> FirstBufferLatencyMs() const override { return 1; }
    [[nodiscard]] std::optional<int64_t> FirstBufferTimestampNs() const override {
      return std::nullopt;
    }

    void QueueSamples(std::vector<int16_t> pcm) { pending_ = std::move(pcm); }

  private:
    std::mutex consumer_mutex_;
    bool recording_ = false;
    FirstBufferCallback on_first_;
    std::vector<int16_t> pending_;
  };

  LockedDrainSource source;
  RecordingSink sink;
  auto session_state = std::make_shared<ScriptedSession::SharedState>();

  SessionLaneDependencies deps{
      .audio_source = &source,
      .event_sink = &sink,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session =
          [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
              const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Chunked;
            return std::make_unique<ScriptedSession>(session_state);
          },
      .run_postprocess = nullptr,
      .warn_on_clipped_head = false,
  };

  SessionLane lane(std::move(deps));
  TEST_ASSERT(lane.Start(true, false).ok);
  source.QueueSamples(std::vector<int16_t>(160, 0));
  for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
    lane.ProcessPendingEvents();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);

  // Force PushAudio failure on the next chunk while DrainAvailable holds consumer_mutex_.
  {
    const std::scoped_lock lock(session_state->mutex);
    session_state->cancelled = true;
  }
  source.QueueSamples(std::vector<int16_t>(800, 0));
  lane.ProcessPendingEvents();

  TEST_ASSERT(!source.IsRecording());
  TEST_ASSERT(lane.IsIdle());
  TEST_ASSERT(sink.HasStatus(vinput::dbus::Status::Error));
}

void TestStreamingMidSessionFinal(bool with_tail) {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  auto session_state = std::make_shared<ScriptedSession::SharedState>();
  session_state->mid_session_final_text = "first part";
  session_state->finish.events.clear();
  if (with_tail) {
    session_state->finish.events.push_back({RecognitionEventKind::FinalText,
                                            "first part tail",
                                            {},
                                            {{"first", 0}, {" part", 100}, {" tail", 510}}});
  }

  SessionLaneDependencies deps{
      .audio_source = &source,
      .event_sink = &sink,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session =
          [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
              const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Chunked;
            return std::make_unique<ScriptedSession>(session_state);
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
      .warn_on_clipped_head = false,
  };

  SessionLane lane(std::move(deps));
  TEST_ASSERT(lane.Start(true, false).ok);
  source.PushSamples(std::vector<int16_t>(8000, 100));
  for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
    lane.ProcessPendingEvents();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);
  lane.ProcessPendingEvents();

  // Push trailing samples right before Stop() without draining first.
  source.PushSamples(std::vector<int16_t>(800, 200));
  TEST_ASSERT(lane.Stop(true, "").ok);
  PumpUntilIdle(lane);
  TEST_ASSERT(lane.IsIdle());

  {
    const std::scoped_lock lock(session_state->mutex);
    TEST_ASSERT(session_state->finished);
    TEST_ASSERT(session_state->received_pcm.size() == 8800);
  }
  TEST_ASSERT(sink.Results().size() == 1);
  const auto payload = sink.Results()[0].first;
  if (!with_tail) {
    TEST_ASSERT(payload.commitText == "first part");
    TEST_ASSERT(payload.raw_tokens.size() == 1);
    TEST_ASSERT(payload.raw_tokens.front().text == "first part");
    TEST_ASSERT(payload.raw_tokens.front().offset_ms == 20);
    return;
  }
  TEST_ASSERT(payload.commitText == "first part tail");
  TEST_ASSERT(payload.raw_tokens.size() == 3);
  TEST_ASSERT(payload.raw_tokens.back().offset_ms == 510);
}

void TestAllZeroCaptureWarningNotification() {
  auto run_case = [](bool ime, const std::vector<int16_t>& samples) {
    MockAudioInputSource source(15, 16000);
    RecordingSink sink;
    auto session_state = std::make_shared<ScriptedSession::SharedState>();

    SessionLaneDependencies deps{
        .audio_source = &source,
        .event_sink = &sink,
        .load_config = [] { return MakeTestConfig(); },
        .create_asr_session =
            [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
                const std::function<void()>&) {
              desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
              return std::make_unique<ScriptedSession>(session_state);
            },
        .run_postprocess =
            [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
               const std::atomic<bool>*) {
              RecognitionPipelineResult res;
              res.payload.commitText = req.text;
              return res;
            },
        .warn_on_clipped_head = false,
    };

    SessionLane lane(std::move(deps));
    TEST_ASSERT(lane.Start(ime, false).ok);
    source.PushSamples(samples);
    for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
      lane.ProcessPendingEvents();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    TEST_ASSERT(lane.Stop(ime, "").ok);
    PumpUntilIdle(lane);
    TEST_ASSERT(lane.IsIdle());
    return sink.Notifications();
  };

  // Interactive IME capture with >= kMinSamplesForRecognition all-zero samples emits one warning.
  const auto ime_zero_notes = run_case(true, std::vector<int16_t>(8500, 0));
  TEST_ASSERT(ime_zero_notes.size() == 1);
  TEST_ASSERT(ime_zero_notes[0].level == vinput::notify::NotificationLevel::Warning);

  // Any non-zero sample (even minimal noise floor) suppresses the warning.
  TEST_ASSERT(run_case(true, std::vector<int16_t>(8500, 1)).empty());

  // Headless client captures do not emit interactive desktop warnings.
  TEST_ASSERT(run_case(false, std::vector<int16_t>(8500, 0)).empty());

  // Short discarded taps do not warn.
  TEST_ASSERT(run_case(true, std::vector<int16_t>(800, 0)).empty());
}

void TestPerAttemptAudioSourceOverrideAndFallback() {
  TEST_ASSERT(SessionLane::IsImmediateInject(vinput::client::InjectStage::Partial, "translate"));
  TEST_ASSERT(SessionLane::IsImmediateInject(vinput::client::InjectStage::Final, ""));
  TEST_ASSERT(!SessionLane::IsImmediateInject(vinput::client::InjectStage::Final, "translate"));

  MockAudioInputSource default_source(15, 16000);
  RecordingSink sink;
  auto session_state = std::make_shared<ScriptedSession::SharedState>();

  SessionLaneDependencies deps{
      .audio_source = &default_source,
      .event_sink = &sink,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session =
          [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
              const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            return std::make_unique<ScriptedSession>(session_state);
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
  };

  SessionLane lane(std::move(deps));

  auto failing_override = std::make_unique<MockAudioInputSource>(15, 16000);
  failing_override->SetFailOnBegin(true, "override failed");
  TEST_ASSERT(!lane.Start(true, false, "", "", "", std::move(failing_override)).ok);
  TEST_ASSERT(lane.IsIdle());
  TEST_ASSERT(!default_source.IsRecording());

  auto override_source = std::make_unique<MockAudioInputSource>(15, 16000);
  auto* override_ptr = override_source.get();
  TEST_ASSERT(lane.Start(true, false, "", "", "", std::move(override_source)).ok);
  TEST_ASSERT(override_ptr->IsRecording());
  TEST_ASSERT(!default_source.IsRecording());

  override_ptr->PushSamples(std::vector<int16_t>(8500, 100));
  for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
    lane.ProcessPendingEvents();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);
  TEST_ASSERT(lane.Stop(true, "").ok);
  PumpUntilIdle(lane);
  TEST_ASSERT(lane.IsIdle());
  TEST_ASSERT(sink.Results().size() == 1);

  // Subsequent normal recording falls back to the default capture source.
  TEST_ASSERT(lane.Start(true, false).ok);
  TEST_ASSERT(default_source.IsRecording());
  default_source.PushSamples(std::vector<int16_t>(8500, 100));
  for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
    lane.ProcessPendingEvents();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);
  TEST_ASSERT(lane.Stop(true, "").ok);
  PumpUntilIdle(lane);
  TEST_ASSERT(lane.IsIdle());
  TEST_ASSERT(sink.Results().size() == 2);

  // AbortActiveAttempt aborts an active override attempt and keeps the lane reusable.
  auto aborted_override = std::make_unique<MockAudioInputSource>(15, 16000);
  auto* aborted_ptr = aborted_override.get();
  TEST_ASSERT(lane.Start(true, false, "", "", "", std::move(aborted_override)).ok);
  TEST_ASSERT(aborted_ptr->IsRecording());
  lane.AbortActiveAttempt();
  TEST_ASSERT(lane.IsIdle());
  TEST_ASSERT(lane.Start(true, false).ok);
  TEST_ASSERT(default_source.IsRecording());
  TEST_ASSERT(lane.Cancel(true, false).ok);
  TEST_ASSERT(lane.IsIdle());
}

void TestAbortDuringBlockedInferringRejectsStartUntilWorkerExits() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  auto blocked_state = std::make_shared<ScriptedSession::SharedState>();
  blocked_state->block_finish_until_released = true;
  auto normal_state = std::make_shared<ScriptedSession::SharedState>();
  normal_state->finish.events = {{RecognitionEventKind::FinalText, "after-release", {}, {}}};

  std::atomic<int> created{0};
  std::atomic<int> postprocess_calls{0};

  SessionLaneDependencies deps{
      .audio_source = &source,
      .event_sink = &sink,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session =
          [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
              const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            const int idx = created.fetch_add(1, std::memory_order_relaxed);
            return std::make_unique<ScriptedSession>(idx == 0 ? blocked_state : normal_state);
          },
      .run_postprocess =
          [&](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
              const std::atomic<bool>*) {
            postprocess_calls.fetch_add(1, std::memory_order_relaxed);
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
  };

  SessionLane lane(std::move(deps));
  TEST_ASSERT(lane.Start(true, false).ok);
  source.PushSamples(std::vector<int16_t>(8500, 100));
  for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
    lane.ProcessPendingEvents();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);
  TEST_ASSERT(lane.Stop(true, "").ok);
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Inferring);

  {
    std::unique_lock<std::mutex> lock(blocked_state->mutex);
    TEST_ASSERT(blocked_state->cv.wait_for(lock, std::chrono::seconds(3),
                                           [&] { return blocked_state->finish_entered; }));
  }

  // Abort while the worker is stuck inside an uninterruptible Finish().
  lane.AbortActiveAttempt();
  TEST_ASSERT(lane.IsIdle());

  // New attempts must be rejected while the worker thread is still busy.
  TEST_ASSERT(!lane.Start(true, false).ok);
  TEST_ASSERT(!source.IsRecording());
  TEST_ASSERT(!lane.InjectText(true, vinput::client::InjectStage::Final, "late", "translate").ok);

  // Release the blocked Finish(); cancelled attempt must skip postprocess and commit nothing.
  {
    const std::scoped_lock lock(blocked_state->mutex);
    blocked_state->finish_released = true;
  }
  blocked_state->cv.notify_all();

  bool restarted = false;
  for (int i = 0; i < 100 && !restarted; ++i) {
    lane.ProcessPendingEvents();
    if (lane.Start(true, false).ok) {
      restarted = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(restarted);
  TEST_ASSERT(postprocess_calls.load(std::memory_order_relaxed) == 0);
  TEST_ASSERT(sink.Results().empty());

  source.PushSamples(std::vector<int16_t>(8500, 100));
  for (int i = 0; i < 50 && lane.CurrentPhase() != LanePhase::Recording; ++i) {
    lane.ProcessPendingEvents();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);
  TEST_ASSERT(lane.Stop(true, "").ok);
  PumpUntilIdle(lane);
  TEST_ASSERT(lane.IsIdle());
  TEST_ASSERT(sink.Results().size() == 1);
  TEST_ASSERT(sink.Results()[0].first.commitText == "after-release");
  TEST_ASSERT(postprocess_calls.load(std::memory_order_relaxed) == 1);
}

void TestShutdownTerminalStateAndEofBeforeFirstBuffer() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  std::mutex gate_mutex;
  std::condition_variable gate_cv;
  bool release_create = false;
  bool create_entered = false;
  auto session_state = std::make_shared<ScriptedSession::SharedState>();

  SessionLaneDependencies deps{
      .audio_source = &source,
      .event_sink = &sink,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session =
          [&](const CoreConfig&, BackendDescriptor* desc, std::string*,
              const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            {
              const std::scoped_lock lock(gate_mutex);
              create_entered = true;
            }
            gate_cv.notify_all();
            std::unique_lock<std::mutex> lock(gate_mutex);
            gate_cv.wait(lock, [&] { return release_create; });
            return std::make_unique<ScriptedSession>(session_state);
          },
      .run_postprocess = nullptr,
      .first_buffer_ready_timeout = std::chrono::milliseconds(5000),
  };

  SessionLane lane(std::move(deps));
  TEST_ASSERT(lane.Start(true, false).ok);
  TEST_ASSERT(lane.NextTimeoutMs() > 0);
  {
    std::unique_lock<std::mutex> lock(gate_mutex);
    TEST_ASSERT(gate_cv.wait_for(lock, std::chrono::seconds(3), [&] { return create_entered; }));
  }

  // EOF arriving before the first PCM buffer disarms the readiness timer and advances to Stopping.
  lane.NotifySourceEof(lane.CurrentSessionId());
  lane.ProcessPendingEvents();
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Stopping);
  TEST_ASSERT(lane.NextTimeoutMs() == -1);

  {
    const std::scoped_lock lock(gate_mutex);
    release_create = true;
  }
  gate_cv.notify_all();
  PumpUntilIdle(lane);
  TEST_ASSERT(lane.IsIdle());

  // Shutdown is an absorbing terminal state: repeated calls are safe and new attempts fail.
  lane.Shutdown();
  lane.Shutdown();
  TEST_ASSERT(!lane.Start(true, false).ok);
  TEST_ASSERT(!lane.InjectText(true, vinput::client::InjectStage::Final, "x", "translate").ok);
}

SessionLaneDependencies
MakeBufferedPreviewDeps(MockAudioInputSource* source, RecordingSink* sink,
                        const std::shared_ptr<ScriptedSession::SharedState>& session_state,
                        bool supports_partial = true) {
  return SessionLaneDependencies{
      .audio_source = source,
      .event_sink = sink,
      .load_config = [] { return MakeTestConfig(); },
      .create_asr_session =
          [session_state, supports_partial](const CoreConfig&, BackendDescriptor* desc,
                                            std::string*, const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            desc->capabilities.supports_partial_results = supports_partial;
            return std::make_unique<ScriptedSession>(session_state);
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
      .warn_on_clipped_head = false,
  };
}

template <typename Predicate>
bool PumpUntil(SessionLane& lane, const Predicate& pred, int max_attempts = 200) {
  for (int i = 0; i < max_attempts; ++i) {
    lane.ProcessPendingEvents();
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return pred();
}

void RunContinuousFinish(std::unique_ptr<MockAudioInputSource> source, RecordingSink& sink,
                         SessionLaneDependencies deps) {
  auto* mic = source.get();
  vinput::daemon::runtime::ContinuousCaptionDependencies captions;
  captions.capture = std::move(source);
  captions.load_config = std::move(deps.load_config);
  captions.create_asr_session = std::move(deps.create_asr_session);
  captions.run_postprocess = std::move(deps.run_postprocess);
  captions.on_result = [&sink](const auto& payload, const auto& audio) {
    sink.OnRecognitionResult(payload, false, audio);
  };
  captions.on_notification = [&sink](const auto& note) { sink.OnNotification(note); };

  vinput::daemon::runtime::ContinuousCaptionRunner runner(std::move(captions));
  vinput::client::StartCommand command;
  command.ime = false;
  command.continuous = true;
  TEST_ASSERT(runner.Start(command, false));
  mic->PushSamples(std::vector<int16_t>(16000, 2048));
  runner.RequestStop({});
  for (int i = 0; i < 200 && !runner.HasFinished(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(runner.HasFinished());
  runner.Poll();
}

void CheckFinalization(bool continuous, const ScriptedSession::FinishScript& script,
                       std::optional<std::string_view> expected_error = std::nullopt) {
  auto source = std::make_unique<MockAudioInputSource>();
  RecordingSink sink;
  auto state = std::make_shared<ScriptedSession::SharedState>();
  state->finish = script;
  state->mid_session_final_text = "early";
  auto deps = MakeBufferedPreviewDeps(source.get(), &sink, state, false);
  deps.load_config = [] {
    auto settings = MakeTestConfig();
    settings.asr.normalizeAudio = true;
    return settings;
  };
  std::atomic<int> calls{0};
  deps.run_postprocess = [&calls](const PostprocessRequest& req, const CoreConfig&,
                                  const std::function<void()>&, const std::atomic<bool>*) {
    ++calls;
    RecognitionPipelineResult result;
    result.payload.commitText = req.text;
    return result;
  };
  if (continuous) {
    RunContinuousFinish(std::move(source), sink, std::move(deps));
  } else {
    SessionLane lane(std::move(deps));
    TEST_ASSERT(lane.Start(false, false).ok);
    source->PushSamples(std::vector<int16_t>(16000, 2048));
    TEST_ASSERT(PumpUntil(lane, [&lane] { return lane.CurrentPhase() == LanePhase::Recording; }));
    TEST_ASSERT(lane.Stop(false, "").ok);
    PumpUntilIdle(lane);
    TEST_ASSERT(lane.IsIdle());
  }

  const auto results = sink.Results();
  const auto notes = sink.Notifications();
  TEST_ASSERT(state->finished == !script.push_error.has_value());
  if (expected_error.has_value()) {
    TEST_ASSERT(calls == 0);
    TEST_ASSERT(results.empty());
    TEST_ASSERT(notes.size() == 1);
    TEST_ASSERT(!notes.front().body.empty());
    if (!expected_error->empty()) {
      TEST_ASSERT(notes.front().body == *expected_error);
    }
    return;
  }
  TEST_ASSERT(notes.empty());
  TEST_ASSERT(calls == 1);
  TEST_ASSERT(results.size() == 1);
  // The default float overload converts the normalized peak back to S16.
  TEST_ASSERT(state->received_pcm.size() == 16000);
  TEST_ASSERT(state->received_pcm.front() == 32767);
  const auto& payload = results.front().first;
  const bool early_only = script.events.empty();
  TEST_ASSERT(payload.commitText == (early_only ? "early" : "tail"));
  TEST_ASSERT(payload.raw_tokens.size() == 1);
  TEST_ASSERT(payload.raw_tokens.front().text == payload.commitText);
  TEST_ASSERT(payload.raw_tokens.front().offset_ms == (early_only ? 20 : 320));
}

void TestRecognitionFinalization() {
  const RecognitionEvent first{
      .kind = RecognitionEventKind::FinalText,
      .text = "first",
      .error = {},
      .tokens = {{"first", 0}},
  };
  const RecognitionEvent tail{
      .kind = RecognitionEventKind::FinalText,
      .text = "tail",
      .error = {},
      .tokens = {{"tail", 320}},
  };
  const RecognitionEvent failure{
      .kind = RecognitionEventKind::Error, .text = {}, .error = "event error", .tokens = {}};
  const RecognitionEvent empty_error{
      .kind = RecognitionEventKind::Error, .text = {}, .error = {}, .tokens = {}};
  for (const bool continuous : {false, true}) {
    CheckFinalization(continuous, {.error = {}, .events = {first, tail}});
    CheckFinalization(continuous, {.error = {}, .events = {}});
    // An empty expected error accepts the localized fallback diagnostic.
    CheckFinalization(continuous, {.push_error = "", .error = {}}, "");
    CheckFinalization(continuous, {.throw_on_finish = true, .error = {}}, "");
    CheckFinalization(continuous, {.ok = false, .error = {}, .events = {tail}}, "");
    CheckFinalization(continuous, {.error = {}, .events = {tail, empty_error}}, "");
    CheckFinalization(continuous, {.push_error = "push failed", .error = {}}, "push failed");
    CheckFinalization(continuous, {.ok = false, .error = "finish failed", .events = {tail}},
                      "finish failed");
    CheckFinalization(continuous, {.error = "conflicting result", .events = {tail}},
                      "conflicting result");
    CheckFinalization(continuous, {.error = {}, .events = {tail, failure}}, "event error");
    CheckFinalization(continuous, {.ok = false, .error = "generic", .events = {failure, tail}},
                      "event error");
  }
}

void TestBufferedPreviewLeavesFullRecordingForFinish() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  auto session_state = std::make_shared<ScriptedSession::SharedState>();
  std::atomic<int> preview_calls{0};
  session_state->make_preview =
      [&](std::span<const int16_t> pcm) -> RecognitionSession::PreviewJob {
    if (pcm.empty() || preview_calls.fetch_add(1, std::memory_order_relaxed) > 0) {
      return {};
    }
    return [] { return std::string("preview"); };
  };

  SessionLane lane(MakeBufferedPreviewDeps(&source, &sink, session_state));
  TEST_ASSERT(lane.Start(true, false).ok);
  const std::vector<int16_t> audio(8500, 200);
  source.PushSamples(audio);
  TEST_ASSERT(PumpUntil(lane, [&] { return !sink.Partials().empty(); }));
  TEST_ASSERT(sink.Partials().front().first == "preview");
  TEST_ASSERT(sink.Results().empty());

  TEST_ASSERT(lane.Stop(true, "").ok);
  PumpUntilIdle(lane);
  TEST_ASSERT(sink.Results().size() == 1);
  TEST_ASSERT(sink.Results().front().first.commitText == "ok");
  const std::scoped_lock lock(session_state->mutex);
  TEST_ASSERT(session_state->received_pcm == audio);
}

void TestBufferedPreviewSingleInFlightAndSlowDecode() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  auto session_state = std::make_shared<ScriptedSession::SharedState>();
  std::mutex gate_mutex;
  std::condition_variable gate_cv;
  bool first_entered = false;
  bool release_first = false;
  std::atomic<int> make_calls{0};
  std::atomic<int> active_jobs{0};
  std::atomic<int> max_concurrent{0};

  session_state->make_preview =
      [&](std::span<const int16_t> pcm) -> RecognitionSession::PreviewJob {
    const int call = make_calls.fetch_add(1, std::memory_order_relaxed);
    if (pcm.empty() || call >= 2) {
      return {};
    }
    return [&, call] {
      const int cur = active_jobs.fetch_add(1, std::memory_order_relaxed) + 1;
      int prev = max_concurrent.load(std::memory_order_relaxed);
      while (cur > prev && !max_concurrent.compare_exchange_weak(prev, cur)) {
      }
      if (call == 0) {
        {
          const std::scoped_lock lock(gate_mutex);
          first_entered = true;
        }
        gate_cv.notify_all();
        std::unique_lock<std::mutex> lock(gate_mutex);
        gate_cv.wait(lock, [&] { return release_first; });
      }
      active_jobs.fetch_sub(1, std::memory_order_relaxed);
      return call == 0 ? std::string("preview-1") : std::string("preview-2");
    };
  };

  SessionLane lane(MakeBufferedPreviewDeps(&source, &sink, session_state));
  TEST_ASSERT(lane.Start(true, false).ok);
  const std::vector<int16_t> chunk1(4500, 150);
  const std::vector<int16_t> chunk2(4500, 250);
  source.PushSamples(chunk1);
  TEST_ASSERT(PumpUntil(lane, [&] {
    const std::scoped_lock lock(gate_mutex);
    return first_entered;
  }));

  // Pushing more audio while the first preview is still running must not schedule a second job.
  source.PushSamples(chunk2);
  lane.ProcessPendingEvents();
  TEST_ASSERT(make_calls.load(std::memory_order_relaxed) == 1);

  {
    const std::scoped_lock lock(gate_mutex);
    release_first = true;
  }
  gate_cv.notify_all();
  TEST_ASSERT(PumpUntil(lane, [&] { return sink.Partials().size() >= 2; }));
  TEST_ASSERT(max_concurrent.load(std::memory_order_relaxed) == 1);
  TEST_ASSERT(sink.Partials()[0].first == "preview-1");
  TEST_ASSERT(sink.Partials()[1].first == "preview-2");

  TEST_ASSERT(lane.Stop(true, "").ok);
  PumpUntilIdle(lane);
  TEST_ASSERT(sink.Results().size() == 1);
  TEST_ASSERT(sink.Results().front().first.commitText == "ok");
  const std::scoped_lock lock(session_state->mutex);
  TEST_ASSERT(session_state->received_pcm.size() == chunk1.size() + chunk2.size());
}

struct PreviewGate {
  std::mutex mutex;
  std::condition_variable cv;
  bool entered = false;
  bool release = false;
  std::atomic<int> calls{0};

  void Arm(const std::shared_ptr<ScriptedSession::SharedState>& state, std::string result_text) {
    state->make_preview = [this, text = std::move(result_text)](
                              std::span<const int16_t> pcm) -> RecognitionSession::PreviewJob {
      if (pcm.empty() || calls.fetch_add(1, std::memory_order_relaxed) > 0) {
        return {};
      }
      return [this, text] {
        {
          const std::scoped_lock lock(mutex);
          entered = true;
        }
        cv.notify_all();
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [this] { return release; });
        return text;
      };
    };
  }

  [[nodiscard]] bool Entered() {
    const std::scoped_lock lock(mutex);
    return entered;
  }

  void Release() {
    {
      const std::scoped_lock lock(mutex);
      release = true;
    }
    cv.notify_all();
  }
};

void TestBufferedPreviewLateResultDroppedOnStopAndCancel() {
  // Case 1: Preview completes after Stop has transitioned the lane out of Recording.
  {
    MockAudioInputSource source(15, 16000);
    RecordingSink sink;
    auto session_state = std::make_shared<ScriptedSession::SharedState>();
    PreviewGate gate;
    gate.Arm(session_state, "late-after-stop");

    SessionLane lane(MakeBufferedPreviewDeps(&source, &sink, session_state));
    TEST_ASSERT(lane.Start(true, false).ok);
    source.PushSamples(std::vector<int16_t>(8500, 120));
    TEST_ASSERT(PumpUntil(lane, [&] { return gate.Entered(); }));
    TEST_ASSERT(lane.Stop(true, "").ok);
    TEST_ASSERT(lane.CurrentPhase() == LanePhase::Inferring);

    gate.Release();
    PumpUntilIdle(lane);
    const auto partials = sink.Partials();
    TEST_ASSERT(
        std::ranges::none_of(partials, [](const auto& p) { return p.first == "late-after-stop"; }));
    TEST_ASSERT(sink.Results().size() == 1);
    TEST_ASSERT(sink.Results().front().first.commitText == "ok");
  }

  // Case 2: Preview completes after Cancel has returned the lane to Idle.
  {
    MockAudioInputSource source(15, 16000);
    RecordingSink sink;
    auto session_state = std::make_shared<ScriptedSession::SharedState>();
    PreviewGate gate;
    gate.Arm(session_state, "late-after-cancel");

    SessionLane lane(MakeBufferedPreviewDeps(&source, &sink, session_state));
    TEST_ASSERT(lane.Start(true, false).ok);
    source.PushSamples(std::vector<int16_t>(8500, 120));
    TEST_ASSERT(PumpUntil(lane, [&] { return gate.Entered(); }));
    TEST_ASSERT(lane.Cancel(true, false).ok);
    TEST_ASSERT(lane.IsIdle());

    gate.Release();
    for (int i = 0; i < 20; ++i) {
      lane.ProcessPendingEvents();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    TEST_ASSERT(sink.Partials().empty());
    TEST_ASSERT(sink.Results().empty());
  }
}

void TestBufferedPreviewExceptionRecoversAndFinishes() {
  MockAudioInputSource source(15, 16000);
  RecordingSink sink;
  auto session_state = std::make_shared<ScriptedSession::SharedState>();
  std::atomic<int> calls{0};

  session_state->make_preview =
      [&](std::span<const int16_t> pcm) -> RecognitionSession::PreviewJob {
    if (pcm.empty()) {
      return {};
    }
    const int idx = calls.fetch_add(1, std::memory_order_relaxed);
    if (idx == 0) {
      return []() -> std::string { throw std::runtime_error("transient preview decode failure"); };
    }
    if (idx == 1) {
      return [] { return std::string("recovered-preview"); };
    }
    return {};
  };

  SessionLane lane(MakeBufferedPreviewDeps(&source, &sink, session_state));
  TEST_ASSERT(lane.Start(true, false).ok);
  source.PushSamples(std::vector<int16_t>(8500, 180));
  TEST_ASSERT(PumpUntil(lane, [&] { return !sink.Partials().empty(); }));
  TEST_ASSERT(sink.Partials().front().first == "recovered-preview");
  TEST_ASSERT(lane.CurrentPhase() == LanePhase::Recording);

  TEST_ASSERT(lane.Stop(true, "").ok);
  PumpUntilIdle(lane);
  TEST_ASSERT(sink.Results().size() == 1);
  TEST_ASSERT(sink.Results().front().first.commitText == "ok");
}

} // namespace

int main() {
  std::printf("Running test_session_lane...\n");
  TestReadinessGatingAndSampleOrdering();
  TestFastReleaseBeforeFirstBuffer();
  TestReadinessTimeoutFallback();
  TestStopUsesFirstBufferTimestampAfterReadinessTimeout();
  TestClippedHeadWarningAndShortDiscardFeedback();
  TestCancelImmediateStartAndDuckerIsolation();
  TestInjectTextConcurrencyAndPostprocessCancel();
  TestStreamErrorAndShutdownInterrupt();
  TestInjectTextDuringRecording();
  TestStreamingPushFailureDoesNotDeadlockConsumerLock();
  TestStreamingMidSessionFinal(true);
  TestStreamingMidSessionFinal(false);
  TestRecognitionFinalization();
  TestAllZeroCaptureWarningNotification();
  TestPerAttemptAudioSourceOverrideAndFallback();
  TestAbortDuringBlockedInferringRejectsStartUntilWorkerExits();
  TestShutdownTerminalStateAndEofBeforeFirstBuffer();
  TestBufferedPreviewLeavesFullRecordingForFinish();
  TestBufferedPreviewSingleInFlightAndSlowDecode();
  TestBufferedPreviewLateResultDroppedOnStopAndCancel();
  TestBufferedPreviewExceptionRecoversAndFinishes();
  std::printf("All test_session_lane passed!\n");
  return 0;
}
