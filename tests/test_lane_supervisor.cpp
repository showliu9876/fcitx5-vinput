#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/client/client_command.h"
#include "common/client/client_event.h"
#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"
#include "common/notify/notification_bridge.h"
#include "common/utils/expected.h"
#include "common/utils/time_utils.h"
#include "common/utils/unique_fd.h"

#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/asr/runtime/recognition_session_manager.h"
#include "daemon/audio/audio_input_source.h"
#include "daemon/audio/mock_audio_input_source.h"
#include "daemon/audio/output_ducker.h"
#include "daemon/runtime/continuous_caption_runner.h"
#include "daemon/runtime/lane_event_sink.h"
#include "daemon/runtime/lane_supervisor.h"
#include "daemon/runtime/recognition_pipeline.h"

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
using vinput::daemon::asr::OpenedRecognitionSession;
using vinput::daemon::asr::RecognitionEvent;
using vinput::daemon::asr::RecognitionEventKind;
using vinput::daemon::asr::RecognitionSession;
using vinput::daemon::asr::RecognitionSessionManager;
using vinput::daemon::asr::SessionOpenError;
using vinput::daemon::asr::SessionOpenErrorKind;
using vinput::daemon::audio::AudioInputSource;
using vinput::daemon::audio::FakeVolumeAdapter;
using vinput::daemon::audio::MockAudioInputSource;
using vinput::daemon::runtime::LaneSupervisor;
using vinput::daemon::runtime::LaneSupervisorOptions;
using vinput::daemon::runtime::PostprocessRequest;
using vinput::daemon::runtime::RecognitionPipelineResult;

vinput::Expected<OpenedRecognitionSession, SessionOpenError>
MakeOpenedSession(std::unique_ptr<RecognitionSession> session, AudioDeliveryMode mode) {
  BackendDescriptor desc;
  desc.capabilities.audio_delivery_mode = mode;
  return OpenedRecognitionSession{.session = std::move(session), .descriptor = std::move(desc)};
}

class FakeSession final : public RecognitionSession {
public:
  explicit FakeSession(std::string text, std::atomic<std::size_t>* finished_samples = nullptr)
      : text_(std::move(text)), finished_samples_(finished_samples) {}

  bool PushAudio(std::span<const int16_t> pcm, std::string*) override {
    sample_count_ += pcm.size();
    return true;
  }

  bool Finish(std::string*) override {
    if (finished_samples_ != nullptr) {
      *finished_samples_ = sample_count_;
    }
    events_.push_back({RecognitionEventKind::FinalText, text_, {}, {{text_, 40}}});
    events_.push_back({RecognitionEventKind::Completed, {}, {}, {}});
    return true;
  }

  void Cancel() override { cancelled_ = true; }

  std::vector<RecognitionEvent> PollEvents() override {
    auto out = std::move(events_);
    events_.clear();
    return out;
  }

private:
  std::string text_;
  std::atomic<std::size_t>* finished_samples_;
  std::size_t sample_count_ = 0;
  bool cancelled_ = false;
  std::vector<RecognitionEvent> events_;
};

class StopArrivalSource final : public vinput::daemon::audio::AudioInputSource {
public:
  bool Begin(std::string_view, FirstBufferCallback, ErrorCallback, std::string*) override {
    first_ns_ = 0;
    recording_ = true;
    return true;
  }

  std::vector<int16_t> StopAndDrain() override {
    if (first_ns_ == 0) {
      // Simulate the first buffer arriving just as capture stops.
      first_ns_ = vinput::time::SteadyNowNs();
    }
    recording_ = false;
    return std::vector<int16_t>(16000, 2048);
  }

  void Abort() override { recording_ = false; }

  std::size_t DrainAvailable(SampleConsumer) override { return 0; }

  [[nodiscard]] bool IsRecording() const override { return recording_; }
  [[nodiscard]] std::size_t DroppedSamples() const noexcept override { return 0; }
  void ResetDropCounters() noexcept override {}
  [[nodiscard]] std::size_t TakeDroppedSamples() noexcept override { return 0; }
  [[nodiscard]] std::optional<long> FirstBufferLatencyMs() const override { return std::nullopt; }
  [[nodiscard]] std::optional<int64_t> FirstBufferTimestampNs() const override {
    if (first_ns_ <= 0) {
      return std::nullopt;
    }
    return first_ns_;
  }

private:
  int64_t first_ns_ = 0;
  bool recording_ = false;
};

void WaitUntilHeadlessLaneCount(LaneSupervisor& supervisor, std::size_t expected) {
  for (int i = 0; i < 200 && supervisor.HeadlessLaneCount() != expected; ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(supervisor.HeadlessLaneCount() == expected);
}

CoreConfig MakeConfig(bool duck) {
  CoreConfig cfg;
  cfg.asr.inputGain = 1.0;
  cfg.asr.normalizeAudio = false;
  cfg.global.duckOutputWhileRecording = duck;
  cfg.global.duckOutputVolume = 0.25;
  return cfg;
}

void TestMultiLaneIsolationAndConcurrentEnqueue() {
  MockAudioInputSource primary_source(15, 16000);
  auto volume_adapter = std::make_shared<FakeVolumeAdapter>(1.0);

  std::mutex sources_mutex;
  std::vector<MockAudioInputSource*> headless_sources;

  std::mutex events_mutex;
  std::vector<std::string> broadcasts;
  std::map<std::string, std::vector<std::string>, std::less<>> unicasts;

  LaneSupervisorOptions opts{
      .load_config = [] { return MakeConfig(/*duck=*/true); },
      .create_asr_session =
          [](const std::function<void()>&) {
            return MakeOpenedSession(std::make_unique<FakeSession>("hello"),
                                     AudioDeliveryMode::Buffered);
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
      .create_headless_capture =
          [&](std::string*) {
            auto src = std::make_unique<MockAudioInputSource>(15, 16000);
            const std::scoped_lock lock(sources_mutex);
            headless_sources.push_back(src.get());
            return src;
          },
      .client_broadcast =
          [&](std::string_view line) {
            const std::scoped_lock lock(events_mutex);
            broadcasts.emplace_back(line);
          },
      .client_send_to =
          [&](std::string_view cid, std::string_view line) {
            const std::scoped_lock lock(events_mutex);
            unicasts[std::string(cid)].emplace_back(line);
            return true;
          },
      .volume_adapter = volume_adapter,
  };

  LaneSupervisor supervisor(&primary_source, nullptr, nullptr, nullptr, std::move(opts));

  // Enqueue commands concurrently from 4 threads (two headless lanes + one IME inject + invalid).
  std::thread start_a(
      [&] { supervisor.EnqueueClientLine("client-a", R"({"type":"start","ime":false})"); });
  std::thread start_b(
      [&] { supervisor.EnqueueClientLine("client-b", R"({"type":"start","ime":false})"); });
  std::thread inject_ime([&] {
    supervisor.EnqueueClientLine("client-c",
                                 R"({"type":"inject","ime":true,"stage":"partial","text":"live"})");
  });
  std::thread invalid_input([&] { supervisor.EnqueueClientLine("client-d", "not-json"); });
  start_a.join();
  start_b.join();
  inject_ime.join();
  invalid_input.join();

  supervisor.FlushDeferredActions();
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 2);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("client-a") == vinput::dbus::kStatusStarting);
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("client-b") == vinput::dbus::kStatusStarting);

  // Headless lanes must NOT duck output volume.
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  TEST_ASSERT(volume_adapter->WriteCount() == 0);

  // Push audio to both headless sources and stop them concurrently.
  {
    const std::scoped_lock lock(sources_mutex);
    TEST_ASSERT(headless_sources.size() == 2);
    const std::vector<int16_t> pcm(8500, 0);
    headless_sources[0]->PushSamples(pcm);
    headless_sources[1]->PushSamples(pcm);
  }
  for (int i = 0;
       i < 50 && (supervisor.GetHeadlessLaneStatus("client-a") != vinput::dbus::kStatusRecording ||
                  supervisor.GetHeadlessLaneStatus("client-b") != vinput::dbus::kStatusRecording);
       ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("client-a") == vinput::dbus::kStatusRecording);
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("client-b") == vinput::dbus::kStatusRecording);

  supervisor.EnqueueClientLine("client-a", R"({"type":"stop","ime":false})");
  supervisor.EnqueueClientLine("client-b", R"({"type":"stop","ime":false})");
  for (int i = 0;
       i < 100 && (supervisor.GetHeadlessLaneStatus("client-a") != vinput::dbus::kStatusIdle ||
                   supervisor.GetHeadlessLaneStatus("client-b") != vinput::dbus::kStatusIdle);
       ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("client-a") == vinput::dbus::kStatusIdle);
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("client-b") == vinput::dbus::kStatusIdle);

  {
    const std::scoped_lock lock(events_mutex);
    TEST_ASSERT(!broadcasts.empty());
    TEST_ASSERT(!unicasts["client-a"].empty());
    TEST_ASSERT(!unicasts["client-b"].empty());
  }

  supervisor.ReclaimLane("client-a");
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 1);
  supervisor.Shutdown();
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 0);
}

void TestTranscribeStreamAndAutoReclaim() {
  MockAudioInputSource primary_source(15, 16000);
  auto volume_adapter = std::make_shared<FakeVolumeAdapter>(1.0);

  std::mutex events_mutex;
  std::vector<std::string> stream_events;
  bool duck = true;

  LaneSupervisorOptions opts{
      .load_config = [&duck] { return MakeConfig(duck); },
      .create_asr_session =
          [](const std::function<void()>&) {
            return MakeOpenedSession(std::make_unique<FakeSession>("streamed"),
                                     AudioDeliveryMode::Buffered);
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
      .create_headless_capture = nullptr,
      .client_broadcast = nullptr,
      .client_send_to =
          [&](std::string_view, std::string_view line) {
            const std::scoped_lock lock(events_mutex);
            stream_events.emplace_back(line);
            return true;
          },
      .volume_adapter = volume_adapter,
  };

  LaneSupervisor supervisor(&primary_source, nullptr, nullptr, nullptr, std::move(opts));

  std::array<int, 2> pipe_fds{-1, -1};
  TEST_ASSERT(pipe(pipe_fds.data()) == 0);
  const std::vector<int16_t> pcm(8500, 100);

  const auto res = supervisor.TranscribeStream(pipe_fds[0], "", /*ime=*/false);
  TEST_ASSERT(res.ok);
  TEST_ASSERT(res.payload == "__stream-1__");
  TEST_ASSERT(supervisor.StreamLaneCount() == 1);

  // Keep the background stream's ducking check independent of microphone activity.
  duck = false;
  TEST_ASSERT(supervisor.ToggleRecording("").ok);
  TEST_ASSERT(supervisor.ToggleRecording("").ok);
  TEST_ASSERT(supervisor.CancelOperation(false).ok);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);

  // Pipe capacity is not guaranteed; write from a helper thread after the reader started.
  std::thread writer([&] {
    const auto raw = std::as_bytes(std::span(pcm));
    std::size_t written = 0;
    while (written < raw.size()) {
      const ssize_t n = write(pipe_fds[1], raw.data() + written, raw.size() - written);
      if (n <= 0) {
        break;
      }
      written += static_cast<std::size_t>(n);
    }
    close(pipe_fds[1]);
  });

  for (int i = 0; i < 100 && supervisor.StreamLaneCount() > 0; ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  writer.join();
  TEST_ASSERT(supervisor.StreamLaneCount() == 0);
  TEST_ASSERT(volume_adapter->WriteCount() == 0);

  bool saw_committed = false;
  {
    const std::scoped_lock lock(events_mutex);
    for (const auto& line : stream_events) {
      if (line.find(R"("type":"committed")") != std::string::npos &&
          line.find("streamed") != std::string::npos) {
        saw_committed = true;
      }
    }
  }
  TEST_ASSERT(saw_committed);
}

void TestReloadAsrBackendDelegation() {
  MockAudioInputSource primary_source(15, 16000);
  RecognitionSessionManager manager;
  LaneSupervisorOptions opts{
      .load_config = [] { return MakeConfig(/*duck=*/false); },
      .create_asr_session = nullptr,
      .run_postprocess = nullptr,
      .create_headless_capture = nullptr,
      .client_broadcast = nullptr,
      .client_send_to = nullptr,
      .volume_adapter = nullptr,
  };
  LaneSupervisor supervisor(&primary_source, nullptr, &manager, nullptr, std::move(opts));
  const auto res = supervisor.ReloadAsrBackend();
  TEST_ASSERT(res.ok);
  const auto state = supervisor.GetAsrBackendState();
  TEST_ASSERT(!state.has_effective_backend);
}

bool ContainsBroadcast(const std::vector<std::string>& broadcasts, std::string_view needle) {
  return std::ranges::any_of(broadcasts, [needle](const std::string& line) {
    return line.find(needle) != std::string::npos;
  });
}

void TestImeStreamHandoff() {
  using vinput::file::UniqueFd;
  MockAudioInputSource microphone(15, 16000);
  std::vector<std::string> broadcasts;
  std::vector<std::string> stream_events;
  LaneSupervisorOptions opts;
  opts.load_config = [] { return MakeConfig(false); };
  opts.create_asr_session = [](const std::function<void()>&) {
    return MakeOpenedSession(std::make_unique<FakeSession>("stream"), AudioDeliveryMode::Buffered);
  };
  opts.client_broadcast = [&](std::string_view line) { broadcasts.emplace_back(line); };
  opts.client_send_to = [&](std::string_view, std::string_view line) {
    stream_events.emplace_back(line);
    return true;
  };
  LaneSupervisor supervisor(&microphone, nullptr, nullptr, nullptr, std::move(opts));
  const auto start_stream = [&](UniqueFd& writer, bool ime) {
    std::array<int, 2> fds{};
    TEST_ASSERT(pipe(fds.data()) == 0);
    UniqueFd reader(fds[0]);
    writer.Reset(fds[1]);
    // A single sample makes capture ready without triggering inference on stop.
    TEST_ASSERT(write(writer.Get(), "\x01\x00", 2) == 2);
    return supervisor.TranscribeStream(reader.Release(), "", ime);
  };
  const auto wait_for_status = [&](std::string_view status) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (supervisor.GetStatus() != status && std::chrono::steady_clock::now() < deadline) {
      supervisor.FlushDeferredActions();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    TEST_ASSERT(supervisor.GetStatus() == status);
  };

  UniqueFd background;
  TEST_ASSERT(start_stream(background, false).ok);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(broadcasts.empty());

  UniqueFd writer;
  const auto first = start_stream(writer, true);
  TEST_ASSERT(first.ok);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusStarting);
  TEST_ASSERT(!supervisor.StartRecording().ok);
  TEST_ASSERT(!supervisor.StartCommandRecording("selection").ok);
  UniqueFd other;
  TEST_ASSERT(!start_stream(other, true).ok);
  wait_for_status(vinput::dbus::kStatusRecording);
  TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"recording")"));
  supervisor.EnqueueClientLine("trigger", R"({"type":"start"})");
  supervisor.EnqueueClientLine("trigger",
                               R"({"type":"inject","stage":"partial","text":"unrelated"})");
  supervisor.EnqueueClientLine("trigger",
                               R"({"type":"inject","stage":"final","text":"unrelated-final"})");
  supervisor.FlushDeferredActions();
  TEST_ASSERT(!microphone.IsRecording());
  TEST_ASSERT(ContainsBroadcast(broadcasts, "unrelated"));
  TEST_ASSERT(ContainsBroadcast(broadcasts, "unrelated-final"));
  TEST_ASSERT(!ContainsBroadcast(stream_events, "unrelated"));
  TEST_ASSERT(!ContainsBroadcast(stream_events, "unrelated-final"));
  TEST_ASSERT(supervisor.StopRecording("").ok);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"idle")"));
  TEST_ASSERT(ContainsBroadcast(stream_events, R"("status":"idle")"));

  // Before idle streams are collected, a new microphone capture must already be possible.
  TEST_ASSERT(supervisor.StartRecording().ok);
  TEST_ASSERT(!start_stream(other, true).ok);
  supervisor.ReclaimLane(first.payload);
  TEST_ASSERT(microphone.IsRecording());
  TEST_ASSERT(supervisor.CancelOperation(false).ok);
  TEST_ASSERT(!microphone.IsRecording());

  // Toggle the primary microphone before its first buffer, leaving the background FD alone.
  const auto started = supervisor.ToggleRecording("");
  TEST_ASSERT(started.ok && started.payload == "start");
  TEST_ASSERT(microphone.IsRecording());
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusStarting);
  const auto stopped = supervisor.ToggleRecording("");
  TEST_ASSERT(stopped.ok && stopped.payload == "stop");
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusStopping);
  TEST_ASSERT(!supervisor.ToggleRecording("").ok);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusStopping);
  TEST_ASSERT(supervisor.CancelOperation(false).ok);
  TEST_ASSERT(supervisor.StreamLaneCount() == 1);

  TEST_ASSERT(start_stream(writer, true).ok);
  wait_for_status(vinput::dbus::kStatusRecording);
  const auto stream_stop = supervisor.ToggleRecording("");
  TEST_ASSERT(stream_stop.ok && stream_stop.payload == "stop");
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(supervisor.StreamLaneCount() == 1);

  TEST_ASSERT(start_stream(writer, true).ok);
  TEST_ASSERT(supervisor.CancelOperation(false).ok);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(start_stream(writer, true).ok);
  supervisor.EnqueueClientLine("trigger", R"({"type":"cancel"})");
  supervisor.FlushDeferredActions();
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);

  const auto interrupted = start_stream(writer, true);
  TEST_ASSERT(interrupted.ok);
  supervisor.ReclaimLane(interrupted.payload);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(broadcasts.back().find(R"("status":"idle")") != std::string::npos);

  TEST_ASSERT(start_stream(writer, true).ok);
  writer.Reset();
  wait_for_status(vinput::dbus::kStatusIdle);
  TEST_ASSERT(supervisor.StreamLaneCount() == 1); // Only the background stream remains.
  microphone.SetFailOnBegin(true);
  const auto failed = supervisor.ToggleRecording("");
  TEST_ASSERT(!failed.ok && failed.payload.empty() && !failed.message.empty());
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  microphone.SetFailOnBegin(false);
  TEST_ASSERT(supervisor.StartRecording().ok);
}

void TestImeStreamReceiverBroadcastAndConcurrentHeadless() {
  using vinput::file::UniqueFd;
  MockAudioInputSource microphone(15, 16000);
  auto volume_adapter = std::make_shared<FakeVolumeAdapter>(1.0);

  std::mutex sources_mutex;
  std::vector<MockAudioInputSource*> headless_sources;
  std::mutex events_mutex;
  std::vector<std::string> broadcasts;
  std::map<std::string, std::vector<std::string>, std::less<>> unicasts;

  LaneSupervisorOptions opts{
      .load_config = [] { return MakeConfig(/*duck=*/true); },
      .create_asr_session =
          [](const std::function<void()>&) {
            return MakeOpenedSession(std::make_unique<FakeSession>("ok"),
                                     AudioDeliveryMode::Buffered);
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText =
                req.scene_id == "receiver-scene" ? "receiver-headless" : "stream-ime";
            return res;
          },
      .create_headless_capture =
          [&](std::string*) {
            auto src = std::make_unique<MockAudioInputSource>(15, 16000);
            const std::scoped_lock lock(sources_mutex);
            headless_sources.push_back(src.get());
            return src;
          },
      .client_broadcast =
          [&](std::string_view line) {
            const std::scoped_lock lock(events_mutex);
            broadcasts.emplace_back(line);
          },
      .client_send_to =
          [&](std::string_view cid, std::string_view line) {
            const std::scoped_lock lock(events_mutex);
            unicasts[std::string(cid)].emplace_back(line);
            return true;
          },
      .volume_adapter = volume_adapter,
  };

  LaneSupervisor supervisor(&microphone, nullptr, nullptr, nullptr, std::move(opts));

  std::array<int, 2> fds{};
  TEST_ASSERT(pipe(fds.data()) == 0);
  UniqueFd reader(fds[0]);
  UniqueFd writer(fds[1]);

  const auto stream = supervisor.TranscribeStream(reader.Release(), "", /*ime=*/true);
  TEST_ASSERT(stream.ok);
  TEST_ASSERT(supervisor.StreamLaneCount() == 0); // Runs on primary_lane_.
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusStarting);

  // Start an independent ime=false Receiver session concurrently with the IME FD stream.
  supervisor.EnqueueClientLine("receiver-a", R"({"type":"start","ime":false})");
  supervisor.FlushDeferredActions();
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 1);
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("receiver-a") == vinput::dbus::kStatusStarting);

  const std::vector<int16_t> pcm(8500, 100);
  {
    const std::scoped_lock lock(sources_mutex);
    TEST_ASSERT(headless_sources.size() == 1);
    headless_sources[0]->PushSamples(pcm);
  }
  std::thread pcm_writer([&] {
    const auto raw = std::as_bytes(std::span(pcm));
    std::size_t written = 0;
    while (written < raw.size()) {
      const ssize_t n = write(writer.Get(), raw.data() + written, raw.size() - written);
      if (n <= 0) {
        break;
      }
      written += static_cast<std::size_t>(n);
    }
    writer.Reset();
  });

  for (int i = 0; i < 100 && (supervisor.GetStatus() != vinput::dbus::kStatusIdle ||
                              supervisor.GetHeadlessLaneStatus("receiver-a") !=
                                  vinput::dbus::kStatusRecording);
       ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  pcm_writer.join();

  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("receiver-a") == vinput::dbus::kStatusRecording);
  for (int i = 0; i < 100 && volume_adapter->WriteCount() < 2; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(volume_adapter->WriteCount() >= 2); // Ducked & restored on primary_lane_.

  supervisor.EnqueueClientLine("receiver-a",
                               R"({"type":"stop","ime":false,"scene":"receiver-scene"})");
  for (int i = 0;
       i < 100 && supervisor.GetHeadlessLaneStatus("receiver-a") != vinput::dbus::kStatusIdle;
       ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("receiver-a") == vinput::dbus::kStatusIdle);

  {
    const std::scoped_lock lock(events_mutex);
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"starting")"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("type":"committed")"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, "stream-ime"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"idle")"));
    TEST_ASSERT(!ContainsBroadcast(broadcasts, "receiver-headless"));

    const auto& stream_lines = unicasts[stream.payload];
    TEST_ASSERT(ContainsBroadcast(stream_lines, "stream-ime"));
    TEST_ASSERT(ContainsBroadcast(stream_lines, R"("status":"idle")"));

    const auto& receiver_lines = unicasts["receiver-a"];
    TEST_ASSERT(ContainsBroadcast(receiver_lines, "receiver-headless"));
    TEST_ASSERT(!ContainsBroadcast(receiver_lines, "stream-ime"));
  }

  TEST_ASSERT(supervisor.StartRecording().ok);
}

void TestPrimaryImeStatusAndClientBroadcastSequence() {
  using vinput::dbus::Status;
  TEST_ASSERT(vinput::dbus::StringToStatus(vinput::dbus::kStatusStarting) == Status::Starting);
  TEST_ASSERT(vinput::dbus::StringToStatus(vinput::dbus::kStatusStopping) == Status::Stopping);
  TEST_ASSERT(std::string_view(vinput::dbus::StatusToString(Status::Starting)) ==
              vinput::dbus::kStatusStarting);
  TEST_ASSERT(std::string_view(vinput::dbus::StatusToString(Status::Stopping)) ==
              vinput::dbus::kStatusStopping);

  MockAudioInputSource primary_source(15, 16000);
  std::mutex events_mutex;
  std::vector<std::string> broadcasts;

  LaneSupervisorOptions opts{
      .load_config = [] { return MakeConfig(/*duck=*/false); },
      .create_asr_session =
          [](const std::function<void()>&) {
            return MakeOpenedSession(std::make_unique<FakeSession>("primary-ok"),
                                     AudioDeliveryMode::Buffered);
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            TEST_ASSERT(req.scene_id == "toggle-scene");
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
      .create_headless_capture = nullptr,
      .client_broadcast =
          [&](std::string_view line) {
            const std::scoped_lock lock(events_mutex);
            broadcasts.emplace_back(line);
          },
      .client_send_to = nullptr,
      .volume_adapter = nullptr,
  };

  LaneSupervisor supervisor(&primary_source, nullptr, nullptr, nullptr, std::move(opts));
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(supervisor.StartRecording().ok);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusStarting);

  const std::vector<int16_t> pcm(8500, 0);
  primary_source.PushSamples(pcm);
  for (int i = 0; i < 50 && supervisor.GetStatus() != vinput::dbus::kStatusRecording; ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusRecording);

  const auto stopped = supervisor.ToggleRecording("toggle-scene");
  TEST_ASSERT(stopped.ok && stopped.payload == "stop");
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusInferring);
  TEST_ASSERT(!supervisor.ToggleRecording("").ok);
  for (int i = 0; i < 100 && supervisor.GetStatus() != vinput::dbus::kStatusIdle; ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);

  {
    const std::scoped_lock lock(events_mutex);
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"starting")"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"recording")"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"inferring")"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("type":"committed")"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, "primary-ok"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"idle")"));
  }
}

void TestClientAsrSelection() {
  CoreConfig config = MakeConfig(false);
  CommandAsrProvider primary;
  primary.id = "primary";
  primary.command = "/bin/sh";
  primary.args = {"-c", "cat >/dev/null && echo primary-result"};
  primary.timeoutMs = 5000;
  auto override_provider = primary;
  override_provider.id = "provider.captions.batch";
  override_provider.args.back() = "cat >/dev/null && echo original-result";
  config.asr.activeProvider = primary.id;
  config.asr.providers = {primary, override_provider};
  RecognitionSessionManager manager;
  std::string error;
  TEST_ASSERT(manager.Initialize(config, &error));
  const auto before = manager.GetReloadSnapshot();
  auto vad_variant = config;
  vad_variant.asr.vad.threshold = 0.9;
  TEST_ASSERT(manager.SynchronizeBackend(vad_variant, &error));
  const auto synced = manager.GetReloadSnapshot();
  TEST_ASSERT(synced.target_signature == before.target_signature &&
              synced.effective_signature == before.effective_signature);

  MockAudioInputSource ime;
  MockAudioInputSource* mic = nullptr;
  std::vector<std::string> broadcasts;
  std::vector<std::string> replies;
  LaneSupervisorOptions opts;
  opts.load_config = [&] { return config; };
  opts.client_is_running = [](std::string_view) { return true; };
  opts.vad_model_path.clear();
  opts.create_headless_capture = [&](std::string*) {
    auto source = std::make_unique<MockAudioInputSource>();
    mic = source.get();
    return source;
  };
  opts.client_broadcast = [&](std::string_view line) { broadcasts.emplace_back(line); };
  opts.client_send_to = [&](std::string_view id, std::string_view line) {
    TEST_ASSERT(id == "client");
    replies.emplace_back(line);
    return true;
  };
  opts.run_postprocess = [](const PostprocessRequest& req, const CoreConfig&,
                            const std::function<void()>&, const std::atomic<bool>*) {
    RecognitionPipelineResult result;
    result.payload.commitText = req.text;
    return result;
  };
  LaneSupervisor supervisor(&ime, nullptr, &manager, nullptr, std::move(opts));
  const auto send = [&](std::string_view line) {
    supervisor.EnqueueClientLine("client", line);
    supervisor.FlushDeferredActions();
  };
  const auto wait = [&](const auto& ready) {
    for (int i = 0; i < 500 && !ready(); ++i) {
      supervisor.FlushDeferredActions();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    TEST_ASSERT(ready());
  };
  send(R"({"type":"start","ime":false,"asr":"missing"})");
  send(R"({"type":"start","ime":false,"continuous":true,"asr":"missing"})");
  TEST_ASSERT(!mic && !ime.IsRecording() && broadcasts.empty());
  TEST_ASSERT(replies.size() == 2 && ContainsBroadcast(replies, R"("status":"error")"));
  send(R"({"type":"start","asr":"missing"})");
  TEST_ASSERT(!ime.IsRecording() && replies.size() == 2);
  TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"error")"));
  TEST_ASSERT(ContainsBroadcast(broadcasts, R"("ime":true)"));

  const std::vector<int16_t> voice(16000, 2048);
  const std::vector<int16_t> silence(19200, 0);
  send(R"({"type":"start","ime":false,"continuous":true,"asr":"provider.captions.batch"})");
  TEST_ASSERT(mic && mic->IsRecording());
  for (int i = 0; i < 2; ++i) {
    replies.clear();
    mic->PushSamples(voice);
    mic->PushSamples(silence);
    wait([&] { return ContainsBroadcast(replies, "original-result"); });
    override_provider.args.back() = "cat >/dev/null && echo updated-result";
    config.asr.providers = {primary, override_provider};
  }
  send(R"({"type":"stop","ime":false})");
  WaitUntilHeadlessLaneCount(supervisor, 0);
  send(R"({"type":"start","ime":false,"asr":"provider.captions.batch"})");
  TEST_ASSERT(mic && mic->IsRecording());
  mic->PushSamples(voice);
  send(R"({"type":"stop","ime":false})");
  wait([&] { return ContainsBroadcast(replies, "updated-result"); });

  const auto dictate = [&](std::string_view start, std::string_view text) {
    broadcasts.clear();
    send(start);
    TEST_ASSERT(ime.IsRecording());
    ime.PushSamples(voice);
    send(R"({"type":"stop"})");
    wait([&] { return ContainsBroadcast(broadcasts, text); });
  };
  dictate(R"({"type":"start","asr":"provider.captions.batch"})", "updated-result");
  dictate(R"({"type":"start","asr":""})", "primary-result");
  TEST_ASSERT(manager.GetReloadSnapshot().effective_provider_id == primary.id);
}

void TestContinuousHeadless(AudioDeliveryMode delivery) {
  MockAudioInputSource primary;
  MockAudioInputSource* mic = nullptr;
  std::atomic<int> sessions{0};
  std::atomic<std::size_t> finished_samples{0};
  std::vector<std::string> commits;
  std::vector<std::string> all_lines;
  LaneSupervisorOptions opts;
  opts.load_config = [] { return MakeConfig(false); };
  bool running = true;
  opts.client_is_running = [&](std::string_view) { return running; };
  opts.vad_model_path.clear(); // Use deterministic RMS input in both build variants.
  opts.create_headless_capture = [&](std::string*) {
    auto source = std::make_unique<MockAudioInputSource>();
    mic = source.get();
    return source;
  };
  opts.create_asr_session = [&](const std::function<void()>&) {
    ++sessions;
    return MakeOpenedSession(std::make_unique<FakeSession>("caption", &finished_samples), delivery);
  };
  opts.run_postprocess = [](const PostprocessRequest& req, const CoreConfig&,
                            const std::function<void()>&, const std::atomic<bool>*) {
    RecognitionPipelineResult result;
    result.payload.commitText = req.text;
    return result;
  };
  opts.client_broadcast = [](std::string_view) {};
  opts.client_send_to = [&](std::string_view id, std::string_view line) {
    TEST_ASSERT(id == "captions");
    all_lines.emplace_back(line);
    if (line.find(R"("type":"committed")") != std::string_view::npos) {
      commits.emplace_back(line);
    }
    return true;
  };
  LaneSupervisor supervisor(&primary, nullptr, nullptr, nullptr, std::move(opts));
  const auto send = [&](std::string_view line) {
    supervisor.EnqueueClientLine("captions", line);
    supervisor.FlushDeferredActions();
  };
  const auto wait_for = [&](std::size_t count) {
    for (int i = 0; i < 200 && commits.size() < count; ++i) {
      supervisor.FlushDeferredActions();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    TEST_ASSERT(commits.size() == count);
  };

  constexpr auto start =
      R"({"type":"start","ime":false,"continuous":true,"capture_device":"test"})";
  send(start);
  TEST_ASSERT(mic && mic->IsRecording() && mic->LastTarget() == "test");
  const std::vector<int16_t> silence(19200, 0);
  const std::vector<int16_t> voice(16000, 2048);
  mic->PushSamples(silence);
  supervisor.FlushDeferredActions();
  TEST_ASSERT(sessions == 0 && supervisor.GetHeadlessLaneStatus("captions") == "idle");

  // One drain, two complete utterances. Neither result may depend on worker speed.
  for (int i = 0; i < 2; ++i) {
    mic->PushSamples(voice);
    mic->PushSamples(silence);
  }
  wait_for(2);
  TEST_ASSERT(sessions == 2 && mic->IsRecording());
  const auto stamp = [](const std::string& line, const std::string& key) {
    const auto at = line.find(key);
    TEST_ASSERT(at != std::string::npos);
    return std::stoll(line.substr(at + key.size()));
  };
  const auto end = stamp(commits[0], R"("end_ms":)");
  TEST_ASSERT(end - stamp(commits[0], R"("start_ms":)") == 2500);
  TEST_ASSERT(stamp(commits[1], R"("start_ms":)") == end);
  TEST_ASSERT(commits[0].find(R"("tokens":[{"text":"caption","offset_ms":40}])") !=
              std::string::npos);
  TEST_ASSERT(stamp(commits[1], R"("end_ms":)") == end + 2200);

  mic->PushSamples(voice);
  supervisor.FlushDeferredActions();
  // The next sentence is already in the ring when IME takes the microphone.
  mic->PushSamples(silence);
  mic->PushSamples(voice);
  TEST_ASSERT(supervisor.StartRecording().ok);
  supervisor.FlushDeferredActions();
  TEST_ASSERT(!mic->IsRecording() && mic->PushSamples(voice) == 0);
  TEST_ASSERT(supervisor.CancelOperation(false).ok);
  wait_for(4);
  TEST_ASSERT(mic->IsRecording());
  TEST_ASSERT(stamp(commits[3], R"("start_ms":)") == stamp(commits[2], R"("end_ms":)"));

  mic->PushSamples(std::vector<int16_t>(4800, 2048));
  send(R"({"type":"stop","ime":false})");
  wait_for(5);
  TEST_ASSERT(finished_samples == 8000);
  TEST_ASSERT(stamp(commits[4], R"("end_ms":)") - stamp(commits[4], R"("start_ms":)") == 300);
  WaitUntilHeadlessLaneCount(supervisor, 0);
  send(start);
  TEST_ASSERT(mic && mic->IsRecording());
  mic->PushSamples(voice);
  supervisor.FlushDeferredActions();
  send(R"({"type":"cancel","ime":false})");
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 0 && commits.size() == 5);
  send(start);
  TEST_ASSERT(mic && mic->IsRecording());
  send(R"({"type":"inject","ime":false,"stage":"partial","text":"live"})");
  send(R"({"type":"inject","ime":false,"stage":"final","text":"hello"})");
  TEST_ASSERT(mic->IsRecording());
  TEST_ASSERT(commits.size() == 6);
  TEST_ASSERT(commits.back().find("hello") != std::string::npos);
  TEST_ASSERT(commits.back().find("start_ms") == std::string::npos);
  TEST_ASSERT(commits.back().find("tokens") == std::string::npos);
  TEST_ASSERT(std::ranges::any_of(all_lines, [](const auto& line) {
    return line.find(R"("type":"partial")") != std::string::npos &&
           line.find("live") != std::string::npos;
  }));
  running = false;
  supervisor.FlushDeferredActions();
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 0);
}

void TestContinuousDroppedTokenTiming() {
  class Capture final : public MockAudioInputSource {
  public:
    Capture() : MockAudioInputSource(3) {}

    std::size_t DrainAvailable(SampleConsumer consumer) override {
      const auto count = MockAudioInputSource::DrainAvailable(std::move(consumer));
      // Model a producer overflow after the read snapshot but before TakeDroppedSamples().
      if (std::exchange(overflow_on_read, false)) {
        PushSamples(std::vector<int16_t>(51200, 2048));
      }
      return count;
    }

    bool overflow_on_read = false;
  };

  class CommitSink final : public vinput::daemon::runtime::LaneEventSink {
  public:
    explicit CommitSink(std::vector<std::string>& commits) : commits_(commits) {}

    void OnStatusChanged(vinput::dbus::Status, bool) override {}
    void OnPartialText(std::string_view, bool) override {}
    void OnRecognitionResult(const vinput::result::Payload& payload, bool ime,
                             std::optional<vinput::client::AudioTimeRange> audio) override {
      if (!payload.commitText.empty()) {
        commits_.push_back(vinput::client::SerializeCommittedEvent(payload, ime, audio));
      }
    }
    void OnNotification(const vinput::notify::Notification&) override {}

  private:
    std::vector<std::string>& commits_;
  };

  std::vector<std::string> commits;
  CommitSink commit_sink(commits);
  vinput::daemon::runtime::ContinuousCaptionDependencies deps;
  auto source = std::make_unique<Capture>();
  auto* mic = source.get();
  deps.capture = std::move(source);
  deps.event_sink = &commit_sink;
  deps.load_config = [] { return MakeConfig(false); };
  deps.create_asr_session = [](const std::function<void()>&) {
    return MakeOpenedSession(std::make_unique<FakeSession>("caption"), AudioDeliveryMode::Buffered);
  };
  vinput::daemon::runtime::ContinuousCaptionRunner runner(std::move(deps));
  vinput::client::StartCommand command;
  command.ime = false;
  command.continuous = true;
  TEST_ASSERT(runner.Start(command, false));

  const std::vector<int16_t> voice(16000, 2048);
  const std::vector<int16_t> silence(19200, 0);
  const auto overflow = [&] {
    mic->PushSamples(silence);
    mic->PushSamples(voice);
    mic->PushSamples(voice);
    TEST_ASSERT(mic->DroppedSamples() == 3200);
  };
  mic->PushSamples(voice);
  runner.Poll();
  // This drain closes one utterance and leaves another open until the next Feed.
  overflow();
  runner.Poll();
  mic->PushSamples(voice);
  runner.Poll();
  runner.SetPaused(true);
  runner.SetPaused(false);
  mic->PushSamples(voice);
  runner.SetPaused(true);
  runner.SetPaused(false);
  // The overflow belongs to audio still in the ring. Its flag must survive the next drain.
  mic->overflow_on_read = true;
  runner.Poll();
  runner.Poll();
  runner.SetPaused(true);
  runner.SetPaused(false);
  // A drop first observed during stop must also cover the final Flush.
  overflow();
  runner.RequestStop({});
  for (int i = 0; i < 200 && !runner.HasFinished(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  runner.Poll();
  TEST_ASSERT(commits.size() == 6);
  for (const auto& line : commits) {
    TEST_ASSERT(line.find(R"("text":"caption")") != std::string::npos);
    TEST_ASSERT(line.find("start_ms") != std::string::npos);
    TEST_ASSERT(line.find("end_ms") != std::string::npos);
  }
  TEST_ASSERT(commits[0].find("tokens") == std::string::npos);
  TEST_ASSERT(commits[1].find("tokens") == std::string::npos);
  TEST_ASSERT(commits[2].find(R"("offset_ms":40)") != std::string::npos);
  TEST_ASSERT(commits[3].find(R"("offset_ms":40)") != std::string::npos);
  TEST_ASSERT(commits[4].find("tokens") == std::string::npos);
  TEST_ASSERT(commits[5].find("tokens") == std::string::npos);
}

void TestContinuousStopAppliesFirstBufferTimestamp() {
  MockAudioInputSource primary;
  StopArrivalSource* mic = nullptr;
  std::vector<std::string> commits;

  LaneSupervisorOptions opts;
  opts.load_config = [] { return MakeConfig(false); };
  opts.client_is_running = [](std::string_view) { return true; };
  opts.vad_model_path.clear();
  opts.create_headless_capture = [&](std::string*) {
    auto source = std::make_unique<StopArrivalSource>();
    mic = source.get();
    return source;
  };
  opts.create_asr_session = [](const std::function<void()>&) {
    return MakeOpenedSession(std::make_unique<FakeSession>("caption"), AudioDeliveryMode::Buffered);
  };
  opts.run_postprocess = [](const PostprocessRequest& req, const CoreConfig&,
                            const std::function<void()>&, const std::atomic<bool>*) {
    RecognitionPipelineResult result;
    result.payload.commitText = req.text;
    return result;
  };
  opts.client_broadcast = [](std::string_view) {};
  opts.client_send_to = [&](std::string_view id, std::string_view line) {
    TEST_ASSERT(id == "captions");
    if (line.find(R"("type":"committed")") != std::string_view::npos) {
      commits.emplace_back(line);
    }
    return true;
  };

  LaneSupervisor supervisor(&primary, nullptr, nullptr, nullptr, std::move(opts));
  const auto send = [&](std::string_view line) {
    supervisor.EnqueueClientLine("captions", line);
    supervisor.FlushDeferredActions();
  };
  send(R"({"type":"start","ime":false,"continuous":true,"capture_device":"test"})");
  TEST_ASSERT(mic && mic->IsRecording());
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  const auto before_stop_ms = vinput::time::CurrentUnixTimestampMs();
  send(R"({"type":"stop","ime":false})");
  const auto after_stop_ms = vinput::time::CurrentUnixTimestampMs();
  for (int i = 0; i < 200 && commits.empty(); ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(commits.size() == 1);
  const auto at = commits.front().find(R"("start_ms":)");
  TEST_ASSERT(at != std::string::npos);
  const auto start_ms = std::stoll(commits.front().substr(at + 11));
  TEST_ASSERT(start_ms >= before_stop_ms - 20);
  TEST_ASSERT(start_ms <= after_stop_ms + 20);
}

void TestContinuousRestartWhileWorkerBusy() {
  MockAudioInputSource primary;
  MockAudioInputSource* mic = nullptr;
  std::atomic<int> sessions{0};
  std::mutex post_mutex;
  std::condition_variable post_cv;
  std::atomic<bool> old_postprocess_entered{false};
  bool release_old_postprocess = false;
  int postprocess_calls = 0;
  std::vector<std::string> commits;

  LaneSupervisorOptions opts;
  opts.load_config = [] { return MakeConfig(false); };
  opts.client_is_running = [](std::string_view) { return true; };
  opts.vad_model_path.clear();
  opts.create_headless_capture = [&](std::string*) {
    auto source = std::make_unique<MockAudioInputSource>();
    mic = source.get();
    return source;
  };
  opts.create_asr_session = [&](const std::function<void()>&) {
    ++sessions;
    return MakeOpenedSession(std::make_unique<FakeSession>("caption"), AudioDeliveryMode::Buffered);
  };
  opts.run_postprocess = [&](const PostprocessRequest& req, const CoreConfig&,
                             const std::function<void()>&, const std::atomic<bool>*) {
    bool wait_for_release = false;
    {
      const std::scoped_lock lock(post_mutex);
      if (++postprocess_calls == 1) {
        old_postprocess_entered.store(true);
        post_cv.notify_all();
        wait_for_release = true;
      }
    }
    if (wait_for_release) {
      std::unique_lock<std::mutex> lock(post_mutex);
      post_cv.wait(lock, [&] { return release_old_postprocess; });
    }
    RecognitionPipelineResult result;
    result.payload.commitText = req.text;
    return result;
  };
  opts.client_broadcast = [](std::string_view) {};
  opts.client_send_to = [&](std::string_view id, std::string_view line) {
    TEST_ASSERT(id == "captions");
    if (line.find(R"("type":"committed")") != std::string_view::npos) {
      commits.emplace_back(line);
    }
    return true;
  };

  LaneSupervisor supervisor(&primary, nullptr, nullptr, nullptr, std::move(opts));
  const auto send = [&](std::string_view line) {
    supervisor.EnqueueClientLine("captions", line);
    supervisor.FlushDeferredActions();
  };
  constexpr auto start =
      R"({"type":"start","ime":false,"continuous":true,"capture_device":"test"})";
  const std::vector<int16_t> silence(19200, 0);
  const std::vector<int16_t> voice(16000, 2048);

  send(start);
  TEST_ASSERT(mic && mic->IsRecording());
  mic->PushSamples(voice);
  mic->PushSamples(silence);
  for (int i = 0; i < 200 && !old_postprocess_entered.load(); ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  {
    const std::scoped_lock lock(post_mutex);
    TEST_ASSERT(old_postprocess_entered.load());
  }

  // Cancel while the old worker is still unwinding, then immediately restart capture.
  auto* old_mic = mic;
  send(R"({"type":"cancel","ime":false})");
  TEST_ASSERT(!old_mic->IsRecording());
  send(start);
  TEST_ASSERT(mic && mic != old_mic && mic->IsRecording());

  // The new runner owns its own worker, so the new utterance commits without waiting
  // for the cancelled worker to finish.
  mic->PushSamples(voice);
  mic->PushSamples(silence);
  for (int i = 0; i < 200 && commits.empty(); ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(commits.size() == 1);
  TEST_ASSERT(sessions == 2);
  TEST_ASSERT(mic->IsRecording());

  {
    const std::scoped_lock lock(post_mutex);
    release_old_postprocess = true;
  }
  post_cv.notify_all();
  for (int i = 0; i < 50; ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(commits.size() == 1);
  TEST_ASSERT(sessions == 2);
  TEST_ASSERT(mic->IsRecording());
}

void TestExitedClientDefersBlockedLaneReclaim() {
  class TrackedSource final : public MockAudioInputSource {
  public:
    explicit TrackedSource(std::atomic<bool>& destroyed) : destroyed_(destroyed) {}
    TrackedSource(const TrackedSource&) = delete;
    TrackedSource& operator=(const TrackedSource&) = delete;
    TrackedSource(TrackedSource&&) = delete;
    TrackedSource& operator=(TrackedSource&&) = delete;
    ~TrackedSource() override { destroyed_.store(true); }

  private:
    std::atomic<bool>& destroyed_;
  };

  MockAudioInputSource primary;
  MockAudioInputSource* mic = nullptr;
  std::atomic<bool> destroyed{false};
  std::atomic<int> sessions{0};
  std::mutex post_mutex;
  std::condition_variable post_cv;
  std::atomic<bool> postprocess_entered{false};
  bool release_postprocess = false;
  int postprocess_calls = 0;
  bool running = true;

  LaneSupervisorOptions opts;
  opts.load_config = [] { return MakeConfig(false); };
  opts.client_is_running = [&](std::string_view) { return running; };
  opts.vad_model_path.clear();
  opts.create_headless_capture = [&](std::string*) {
    auto source = std::make_unique<TrackedSource>(destroyed);
    mic = source.get();
    return source;
  };
  opts.create_asr_session = [&](const std::function<void()>&) {
    ++sessions;
    return MakeOpenedSession(std::make_unique<FakeSession>("caption"), AudioDeliveryMode::Buffered);
  };
  opts.run_postprocess = [&](const PostprocessRequest& req, const CoreConfig&,
                             const std::function<void()>&, const std::atomic<bool>*) {
    std::unique_lock<std::mutex> lock(post_mutex);
    if (++postprocess_calls == 1) {
      postprocess_entered.store(true);
      post_cv.notify_all();
      post_cv.wait(lock, [&] { return release_postprocess; });
    }
    RecognitionPipelineResult result;
    result.payload.commitText = req.text;
    return result;
  };
  std::vector<std::string> delivered;
  opts.client_broadcast = [](std::string_view) {};
  opts.client_send_to = [&](std::string_view, std::string_view line) {
    delivered.emplace_back(line);
    return true;
  };

  LaneSupervisor supervisor(&primary, nullptr, nullptr, nullptr, std::move(opts));
  const auto send = [&](std::string_view line) {
    supervisor.EnqueueClientLine("captions", line);
    supervisor.FlushDeferredActions();
  };
  const std::vector<int16_t> silence(19200, 0);
  const std::vector<int16_t> voice(16000, 2048);

  send(R"({"type":"start","ime":false,"continuous":true,"capture_device":"test"})");
  TEST_ASSERT(mic && mic->IsRecording());
  mic->PushSamples(voice);
  mic->PushSamples(silence);
  for (int i = 0; i < 200 && !postprocess_entered.load(); ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  {
    const std::scoped_lock lock(post_mutex);
    TEST_ASSERT(postprocess_entered.load());
  }

  running = false;
  supervisor.FlushDeferredActions();
  TEST_ASSERT(!mic->IsRecording());
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 0);
  TEST_ASSERT(!destroyed.load());

  {
    const std::scoped_lock lock(post_mutex);
    release_postprocess = true;
  }
  post_cv.notify_all();
  for (int i = 0; i < 200 && !destroyed.load(); ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(destroyed.load());
  TEST_ASSERT(delivered.empty());
}

void TestStatelessHeadlessInjectAndContinuousStartupFailure() {
  MockAudioInputSource primary;
  std::atomic<int> capture_creations{0};
  bool fail_begin = false;
  std::vector<std::string> broadcasts;
  std::map<std::string, std::vector<std::string>> unicasts;

  LaneSupervisorOptions opts;
  opts.load_config = [] { return MakeConfig(false); };
  opts.client_is_running = [](std::string_view) { return true; };
  opts.vad_model_path.clear();
  opts.create_headless_capture = [&](std::string* err) -> std::unique_ptr<AudioInputSource> {
    ++capture_creations;
    if (!fail_begin) {
      if (err != nullptr) {
        *err = "no capture device";
      }
      return nullptr;
    }
    auto source = std::make_unique<MockAudioInputSource>();
    source->SetFailOnBegin(true);
    return source;
  };
  opts.client_broadcast = [&](std::string_view line) { broadcasts.emplace_back(line); };
  opts.client_send_to = [&](std::string_view id, std::string_view line) {
    unicasts[std::string(id)].emplace_back(line);
    return true;
  };

  LaneSupervisor supervisor(&primary, nullptr, nullptr, nullptr, std::move(opts));
  const auto send = [&](std::string_view client_id, std::string_view line) {
    supervisor.EnqueueClientLine(client_id, line);
    supervisor.FlushDeferredActions();
  };

  send("alpha", R"({"type":"inject","ime":false,"stage":"partial","text":"typing"})");
  send("alpha", R"({"type":"inject","ime":false,"stage":"final","text":""})");
  send("alpha", R"({"type":"inject","ime":false,"stage":"final","text":"hello"})");
  send("beta", R"({"type":"inject","ime":false,"stage":"final","text":"other"})");

  TEST_ASSERT(capture_creations.load() == 0);
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 0);
  TEST_ASSERT(broadcasts.empty());

  const auto& alpha = unicasts["alpha"];
  TEST_ASSERT(alpha.size() == 2);
  TEST_ASSERT(alpha[0].find(R"("type":"partial")") != std::string::npos);
  TEST_ASSERT(alpha[0].find("typing") != std::string::npos);
  TEST_ASSERT(alpha[0].find(R"("ime":false)") != std::string::npos);
  TEST_ASSERT(alpha[1].find(R"("type":"committed")") != std::string::npos);
  TEST_ASSERT(alpha[1].find("hello") != std::string::npos);
  TEST_ASSERT(alpha[1].find("start_ms") == std::string::npos);
  TEST_ASSERT(alpha[1].find("tokens") == std::string::npos);

  const auto& beta = unicasts["beta"];
  TEST_ASSERT(beta.size() == 1);
  TEST_ASSERT(beta[0].find("other") != std::string::npos);
  TEST_ASSERT(!ContainsBroadcast(beta, "hello"));

  fail_begin = true;
  send("fail-client", R"({"type":"start","ime":false,"continuous":true,"capture_device":"test"})");
  TEST_ASSERT(capture_creations.load() == 1);
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 0);
  TEST_ASSERT(ContainsBroadcast(unicasts["fail-client"], R"("status":"error")"));
  TEST_ASSERT(ContainsBroadcast(unicasts["fail-client"], R"("ime":false)"));
  TEST_ASSERT(broadcasts.empty());
}

void TestDualContinuousUnicastAndSceneInject() {
  MockAudioInputSource primary;
  std::vector<MockAudioInputSource*> mics;
  std::atomic<int> session_seq{0};
  std::vector<std::string> broadcasts;
  std::map<std::string, std::vector<std::string>> unicasts;

  LaneSupervisorOptions opts;
  opts.load_config = [] { return MakeConfig(false); };
  opts.client_is_running = [](std::string_view) { return true; };
  opts.vad_model_path.clear();
  opts.create_headless_capture = [&](std::string*) {
    auto source = std::make_unique<MockAudioInputSource>();
    mics.push_back(source.get());
    return source;
  };
  opts.create_asr_session = [&](const std::function<void()>&) {
    return MakeOpenedSession(std::make_unique<FakeSession>("utt-" + std::to_string(++session_seq)),
                             AudioDeliveryMode::Buffered);
  };
  opts.run_postprocess = [](const PostprocessRequest& req, const CoreConfig&,
                            const std::function<void()>&, const std::atomic<bool>*) {
    RecognitionPipelineResult result;
    result.payload.commitText = req.scene_id.empty() ? req.text : (req.scene_id + ":" + req.text);
    return result;
  };
  opts.client_broadcast = [&](std::string_view line) { broadcasts.emplace_back(line); };
  opts.client_send_to = [&](std::string_view id, std::string_view line) {
    unicasts[std::string(id)].emplace_back(line);
    return true;
  };

  LaneSupervisor supervisor(&primary, nullptr, nullptr, nullptr, std::move(opts));
  const auto send = [&](std::string_view client_id, std::string_view line) {
    supervisor.EnqueueClientLine(client_id, line);
    supervisor.FlushDeferredActions();
  };
  const auto wait_contains = [&](const std::string& client_id, std::string_view needle) {
    for (int i = 0; i < 200 && !ContainsBroadcast(unicasts[client_id], needle); ++i) {
      supervisor.FlushDeferredActions();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    TEST_ASSERT(ContainsBroadcast(unicasts[client_id], needle));
  };

  constexpr auto start =
      R"({"type":"start","ime":false,"continuous":true,"capture_device":"test"})";
  send("cap-a", start);
  send("cap-b", start);
  TEST_ASSERT(mics.size() == 2);
  TEST_ASSERT(mics[0]->IsRecording() && mics[1]->IsRecording());

  const std::vector<int16_t> voice(16000, 2048);
  const std::vector<int16_t> silence(19200, 0);
  mics[0]->PushSamples(voice);
  mics[0]->PushSamples(silence);
  wait_contains("cap-a", "utt-1");

  mics[1]->PushSamples(voice);
  mics[1]->PushSamples(silence);
  wait_contains("cap-b", "utt-2");

  TEST_ASSERT(!ContainsBroadcast(unicasts["cap-a"], "utt-2"));
  TEST_ASSERT(!ContainsBroadcast(unicasts["cap-b"], "utt-1"));
  TEST_ASSERT(broadcasts.empty());

  send("cap-a", R"({"type":"inject","ime":false,"stage":"final","text":"note"})");
  TEST_ASSERT(mics.size() == 2);
  TEST_ASSERT(ContainsBroadcast(unicasts["cap-a"], "note"));
  TEST_ASSERT(!ContainsBroadcast(unicasts["cap-b"], "note"));

  send("cap-a",
       R"({"type":"inject","ime":false,"stage":"final","text":"raw","scene":"translate"})");
  wait_contains("cap-a", "translate:raw");
  TEST_ASSERT(mics[0]->IsRecording());
  TEST_ASSERT(!ContainsBroadcast(unicasts["cap-b"], "translate:raw"));
  const auto scene_it = std::ranges::find_if(unicasts["cap-a"], [](const std::string& line) {
    return line.find("translate:raw") != std::string::npos;
  });
  TEST_ASSERT(scene_it != unicasts["cap-a"].end());
  TEST_ASSERT(scene_it->find("start_ms") == std::string::npos);
  TEST_ASSERT(scene_it->find("tokens") == std::string::npos);
}

void TestContinuousLazyLoadCancelAndRetry() {
  MockAudioInputSource primary;
  MockAudioInputSource* mic = nullptr;
  int capture_creations = 0;
  std::atomic<int> open_calls{0};
  std::atomic<int> mode{0}; // 0: BackendLoadFailed, 1: Transient, 2: Ok
  std::atomic<bool> load_failed_returned{false};
  std::vector<std::string> replies;

  LaneSupervisorOptions opts;
  opts.load_config = [] { return MakeConfig(false); };
  opts.client_is_running = [](std::string_view) { return true; };
  opts.vad_model_path.clear();
  opts.create_headless_capture = [&](std::string*) {
    ++capture_creations;
    auto source = std::make_unique<MockAudioInputSource>();
    mic = source.get();
    return source;
  };
  opts.create_asr_session = [&](const std::function<void()>&)
      -> vinput::Expected<OpenedRecognitionSession, SessionOpenError> {
    const int call = ++open_calls;
    const int current_mode = mode.load(std::memory_order_acquire);
    if (current_mode == 0) {
      load_failed_returned.store(true, std::memory_order_release);
      return vinput::MakeUnexpected(SessionOpenError{
          .kind = SessionOpenErrorKind::BackendLoadFailed,
          .message = "model load failed",
      });
    }
    if (current_mode == 1) {
      return vinput::MakeUnexpected(SessionOpenError{
          .kind = SessionOpenErrorKind::Transient,
          .message = "transient error",
      });
    }
    return MakeOpenedSession(std::make_unique<FakeSession>("ok-" + std::to_string(call)),
                             AudioDeliveryMode::Buffered);
  };
  opts.run_postprocess = [](const PostprocessRequest& req, const CoreConfig&,
                            const std::function<void()>&, const std::atomic<bool>*) {
    RecognitionPipelineResult result;
    result.payload.commitText = req.text;
    return result;
  };
  opts.client_broadcast = [](std::string_view) {};
  opts.client_send_to = [&](std::string_view, std::string_view line) {
    replies.emplace_back(line);
    return true;
  };

  LaneSupervisor supervisor(&primary, nullptr, nullptr, nullptr, std::move(opts));
  const auto send = [&](std::string_view line) {
    supervisor.EnqueueClientLine("captions", line);
    supervisor.FlushDeferredActions();
  };
  const auto wait = [&](const auto& ready) {
    for (int i = 0; i < 300 && !ready(); ++i) {
      supervisor.FlushDeferredActions();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    TEST_ASSERT(ready());
  };
  constexpr auto start =
      R"({"type":"start","ime":false,"continuous":true,"capture_device":"test"})";
  const std::vector<int16_t> voice(16000, 2048);
  const std::vector<int16_t> silence(19200, 0);

  // Cancel before any utterance never triggers backend loading.
  send(start);
  TEST_ASSERT(mic != nullptr);
  TEST_ASSERT(mic->IsRecording());
  send(R"({"type":"cancel","ime":false})");
  WaitUntilHeadlessLaneCount(supervisor, 0);
  TEST_ASSERT(open_calls.load() == 0);

  // BackendLoadFailed terminates the continuous session; retry succeeds once the worker exits.
  send(start);
  const int before_retry = capture_creations;
  TEST_ASSERT(mic != nullptr);
  TEST_ASSERT(mic->IsRecording());
  mic->PushSamples(voice);
  mic->PushSamples(silence);
  wait([&] { return load_failed_returned.load(std::memory_order_acquire); });
  mode.store(1, std::memory_order_release);
  for (int i = 0; i < 200 && capture_creations == before_retry; ++i) {
    send(start);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(capture_creations == before_retry + 1);
  TEST_ASSERT(mic != nullptr);
  TEST_ASSERT(mic->IsRecording());
  TEST_ASSERT(ContainsBroadcast(replies, R"("status":"error")"));

  // Transient open failure reports error but keeps continuous capture alive for the next utterance.
  replies.clear();
  mic->PushSamples(voice);
  mic->PushSamples(silence);
  wait([&] { return ContainsBroadcast(replies, R"("status":"error")"); });
  TEST_ASSERT(mic->IsRecording());

  mode.store(2, std::memory_order_release);
  replies.clear();
  mic->PushSamples(voice);
  mic->PushSamples(silence);
  wait([&] { return ContainsBroadcast(replies, "ok-"); });
  TEST_ASSERT(mic->IsRecording());
}

void TestInvalidAsrDoesNotCorruptBusySessions() {
  CoreConfig config = MakeConfig(false);
  CommandAsrProvider primary;
  primary.id = "primary";
  primary.command = "/bin/sh";
  primary.args = {"-c", "cat >/dev/null && echo busy-safe"};
  primary.timeoutMs = 5000;
  config.asr.activeProvider = primary.id;
  config.asr.providers = {primary};
  RecognitionSessionManager manager;
  std::string error;
  TEST_ASSERT(manager.Initialize(config, &error));

  MockAudioInputSource ime;
  MockAudioInputSource* mic = nullptr;
  std::vector<std::string> broadcasts;
  std::vector<std::string> replies;
  LaneSupervisorOptions opts;
  opts.load_config = [&] { return config; };
  opts.client_is_running = [](std::string_view) { return true; };
  opts.vad_model_path.clear();
  opts.create_headless_capture = [&](std::string*) {
    auto source = std::make_unique<MockAudioInputSource>();
    mic = source.get();
    return source;
  };
  opts.client_broadcast = [&](std::string_view line) { broadcasts.emplace_back(line); };
  opts.client_send_to = [&](std::string_view, std::string_view line) {
    replies.emplace_back(line);
    return true;
  };
  opts.run_postprocess = [](const PostprocessRequest& req, const CoreConfig&,
                            const std::function<void()>&, const std::atomic<bool>*) {
    RecognitionPipelineResult result;
    result.payload.commitText = req.text;
    return result;
  };

  LaneSupervisor supervisor(&ime, nullptr, &manager, nullptr, std::move(opts));
  const auto send = [&](std::string_view client_id, std::string_view line) {
    supervisor.EnqueueClientLine(client_id, line);
    supervisor.FlushDeferredActions();
  };
  const auto wait = [&](const auto& ready) {
    for (int i = 0; i < 400 && !ready(); ++i) {
      supervisor.FlushDeferredActions();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    TEST_ASSERT(ready());
  };
  const std::vector<int16_t> voice(16000, 2048);

  // Active primary IME recording must not receive Status::Error from a busy invalid start.asr.
  send("trigger", R"({"type":"start"})");
  TEST_ASSERT(ime.IsRecording());
  broadcasts.clear();
  send("other", R"({"type":"start","asr":"missing"})");
  TEST_ASSERT(ime.IsRecording());
  TEST_ASSERT(!ContainsBroadcast(broadcasts, R"("status":"error")"));
  ime.PushSamples(voice);
  send("trigger", R"({"type":"stop"})");
  wait([&] { return ContainsBroadcast(broadcasts, "busy-safe"); });
  wait([&] { return supervisor.GetStatus() == vinput::dbus::kStatusIdle; });

  // Active primary IME stream must not have an error mirrored to its private feed.
  std::array<int, 2> fds = {-1, -1};
  TEST_ASSERT(pipe(fds.data()) == 0);
  vinput::file::UniqueFd writer(fds[1]);
  broadcasts.clear();
  replies.clear();
  const auto stream_res = supervisor.TranscribeStream(fds[0], "", /*ime=*/true);
  TEST_ASSERT(stream_res.ok);
  send("other", R"({"type":"start","asr":"missing"})");
  TEST_ASSERT(!ContainsBroadcast(broadcasts, R"("status":"error")"));
  TEST_ASSERT(!ContainsBroadcast(replies, R"("status":"error")"));
  const auto bytes = static_cast<ssize_t>(voice.size() * sizeof(int16_t));
  TEST_ASSERT(write(writer.Get(), voice.data(), static_cast<std::size_t>(bytes)) == bytes);
  writer.Reset();
  wait([&] { return ContainsBroadcast(replies, "busy-safe"); });
  wait([&] { return supervisor.GetStatus() == vinput::dbus::kStatusIdle; });

  // Active headless single-shot recording ignores invalid start.asr without error disruption.
  replies.clear();
  send("bg", R"({"type":"start","ime":false})");
  TEST_ASSERT(mic != nullptr && mic->IsRecording());
  send("bg", R"({"type":"start","ime":false,"asr":"missing"})");
  TEST_ASSERT(mic->IsRecording());
  TEST_ASSERT(!ContainsBroadcast(replies, R"("status":"error")"));
  mic->PushSamples(voice);
  send("bg", R"({"type":"stop","ime":false})");
  wait([&] { return ContainsBroadcast(replies, "busy-safe"); });
  wait([&] { return supervisor.GetHeadlessLaneStatus("bg") == vinput::dbus::kStatusIdle; });

  // Idle primary lane still reports selection error feedback.
  broadcasts.clear();
  send("trigger", R"({"type":"start","asr":"missing"})");
  TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"error")"));
}

void TestReclaimHeadlessLaneDefersBlockedCreateSession() {
  class TrackedSource final : public MockAudioInputSource {
  public:
    explicit TrackedSource(std::atomic<bool>& destroyed) : destroyed_(destroyed) {}
    TrackedSource(const TrackedSource&) = delete;
    TrackedSource& operator=(const TrackedSource&) = delete;
    TrackedSource(TrackedSource&&) = delete;
    TrackedSource& operator=(TrackedSource&&) = delete;
    ~TrackedSource() override { destroyed_.store(true, std::memory_order_release); }

  private:
    std::atomic<bool>& destroyed_;
  };

  MockAudioInputSource primary;
  MockAudioInputSource* slow_mic = nullptr;
  std::atomic<bool> destroyed{false};
  std::mutex gate_mutex;
  std::condition_variable gate_cv;
  bool create_entered = false;
  bool release_create = false;
  std::atomic<int> calls{0};
  std::vector<std::string> broadcasts;
  std::vector<std::string> slow_replies;

  LaneSupervisorOptions opts;
  opts.load_config = [] { return MakeConfig(false); };
  opts.client_is_running = [](std::string_view) { return true; };
  opts.vad_model_path.clear();
  opts.create_headless_capture = [&](std::string*) {
    auto source = std::make_unique<TrackedSource>(destroyed);
    slow_mic = source.get();
    return source;
  };
  opts.create_asr_session = [&](const std::function<void()>&) {
    if (++calls == 1) {
      {
        const std::scoped_lock lock(gate_mutex);
        create_entered = true;
      }
      gate_cv.notify_all();
      std::unique_lock<std::mutex> lock(gate_mutex);
      gate_cv.wait(lock, [&] { return release_create; });
      return MakeOpenedSession(std::make_unique<FakeSession>("slow"), AudioDeliveryMode::Buffered);
    }
    return MakeOpenedSession(std::make_unique<FakeSession>("fast"), AudioDeliveryMode::Buffered);
  };
  opts.run_postprocess = [](const PostprocessRequest& req, const CoreConfig&,
                            const std::function<void()>&, const std::atomic<bool>*) {
    RecognitionPipelineResult result;
    result.payload.commitText = req.text;
    return result;
  };
  opts.client_broadcast = [&](std::string_view line) { broadcasts.emplace_back(line); };
  opts.client_send_to = [&](std::string_view id, std::string_view line) {
    if (id == "slow-client") {
      slow_replies.emplace_back(line);
    }
    return true;
  };

  LaneSupervisor supervisor(&primary, nullptr, nullptr, nullptr, std::move(opts));
  supervisor.EnqueueClientLine("slow-client", R"({"type":"start","ime":false})");
  supervisor.FlushDeferredActions();
  TEST_ASSERT(slow_mic != nullptr && slow_mic->IsRecording());
  {
    std::unique_lock<std::mutex> lock(gate_mutex);
    TEST_ASSERT(gate_cv.wait_for(lock, std::chrono::seconds(5), [&] { return create_entered; }));
  }

  // Reclaim must return immediately without joining the blocked model-loading worker.
  slow_replies.clear();
  supervisor.ReclaimLane("slow-client");
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 0);
  TEST_ASSERT(!slow_mic->IsRecording());
  TEST_ASSERT(!destroyed.load(std::memory_order_acquire));

  // Primary IME continues working while the retired headless worker is still blocked.
  TEST_ASSERT(supervisor.StartRecording().ok);
  primary.PushSamples(std::vector<int16_t>(16000, 2048));
  TEST_ASSERT(supervisor.StopRecording("").ok);
  for (int i = 0; i < 200 && !ContainsBroadcast(broadcasts, "fast"); ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(ContainsBroadcast(broadcasts, "fast"));

  // Once the retired worker finishes, FlushDeferredActions reaps the lane and capture.
  {
    const std::scoped_lock lock(gate_mutex);
    release_create = true;
  }
  gate_cv.notify_all();
  for (int i = 0; i < 200 && !destroyed.load(std::memory_order_acquire); ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(destroyed.load(std::memory_order_acquire));
  TEST_ASSERT(slow_replies.empty());
}

} // namespace

int main() {
  std::printf("Running test_lane_supervisor...\n");
  TestClientAsrSelection();
  TestContinuousLazyLoadCancelAndRetry();
  TestInvalidAsrDoesNotCorruptBusySessions();
  TestReclaimHeadlessLaneDefersBlockedCreateSession();
  TestContinuousHeadless(AudioDeliveryMode::Buffered);
  TestContinuousHeadless(AudioDeliveryMode::Chunked);
  TestContinuousDroppedTokenTiming();
  TestContinuousStopAppliesFirstBufferTimestamp();
  TestContinuousRestartWhileWorkerBusy();
  TestExitedClientDefersBlockedLaneReclaim();
  TestStatelessHeadlessInjectAndContinuousStartupFailure();
  TestDualContinuousUnicastAndSceneInject();
  TestMultiLaneIsolationAndConcurrentEnqueue();
  TestTranscribeStreamAndAutoReclaim();
  TestImeStreamHandoff();
  TestImeStreamReceiverBroadcastAndConcurrentHeadless();
  TestReloadAsrBackendDelegation();
  TestPrimaryImeStatusAndClientBroadcastSequence();
  std::printf("All test_lane_supervisor passed!\n");
  return 0;
}
