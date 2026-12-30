#include "daemon/runtime/lane_supervisor.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <deque>
#include <fmt/printf.h>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/eventfd.h>
#include <utility>
#include <variant>
#include <vector>

#include "common/asr/model_manager.h"
#include "common/asr/recognition_result.h"
#include "common/client/client_command.h"
#include "common/client/client_event.h"
#include "common/client/client_manager.h"
#include "common/config/core_config.h"
#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"
#include "common/i18n.h"
#include "common/notify/notification_bridge.h"
#include "common/utils/debug_log.h"
#include "common/utils/unique_fd.h"

#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/asr/runtime/recognition_session_manager.h"
#include "daemon/audio/audio_capture.h"
#include "daemon/audio/audio_input_source.h"
#include "daemon/audio/fd_stream_audio_source.h"
#include "daemon/audio/output_ducker.h"
#include "daemon/notify/desktop_notification_sender.h"
#include "daemon/runtime/continuous_caption_runner.h"
#include "daemon/runtime/dbus_service.h"
#include "daemon/runtime/lane_event_sink.h"
#include "daemon/runtime/recognition_pipeline.h"
#include "daemon/runtime/session_lane.h"

namespace vinput::daemon::runtime {

namespace {

template <class... Ts> struct Overloaded : Ts... {
  using Ts::operator()...;
};
template <class... Ts> Overloaded(Ts...) -> Overloaded<Ts...>;

class DbusLaneSinkBase : public LaneEventSink {
public:
  explicit DbusLaneSinkBase(DbusService* dbus) : dbus_(dbus) {}

  void OnNotification(const vinput::notify::Notification& notification) final {
    if (dbus_ != nullptr) {
      dbus_->EmitDesktopNotification(notification);
    }
  }

protected:
  [[nodiscard]] DbusService* Dbus() const noexcept { return dbus_; }

private:
  DbusService* dbus_ = nullptr;
};

class HeadlessClientSink final : public DbusLaneSinkBase {
public:
  HeadlessClientSink(std::string client_id, DbusService* dbus,
                     LaneSupervisorOptions::ClientSendToFn send_to)
      : DbusLaneSinkBase(dbus), client_id_(std::move(client_id)), send_to_(std::move(send_to)) {}

  void OnStatusChanged(vinput::dbus::Status status, bool ime) override {
    if (send_to_) {
      send_to_(client_id_,
               vinput::client::SerializeStatusEvent(vinput::dbus::StatusToString(status), ime));
    }
  }

  void OnPartialText(std::string_view text, bool ime) override {
    if (send_to_) {
      send_to_(client_id_, vinput::client::SerializePartialEvent(text, ime));
    }
  }

  void OnRecognitionResult(const vinput::result::Payload& payload, bool ime,
                           std::optional<vinput::client::AudioTimeRange> audio) override {
    if (!payload.commitText.empty() && send_to_) {
      send_to_(client_id_, vinput::client::SerializeCommittedEvent(payload, ime, audio));
    }
  }

private:
  std::string client_id_;
  LaneSupervisorOptions::ClientSendToFn send_to_;
};

void EmitStreamLineToCaller(DbusService* dbus, const LaneSupervisorOptions::ClientSendToFn& send_to,
                            const std::string& client_id, const std::string& line) {
  if (dbus != nullptr) {
    dbus->EmitStreamEvent(client_id, line);
  }
  if (send_to) {
    send_to(client_id, line);
  }
}

class StreamLaneSink final : public DbusLaneSinkBase {
public:
  StreamLaneSink(std::string client_id, DbusService* dbus,
                 LaneSupervisorOptions::ClientSendToFn send_to)
      : DbusLaneSinkBase(dbus), client_id_(std::move(client_id)), send_to_(std::move(send_to)) {}

  void OnStatusChanged(vinput::dbus::Status status, bool ime) override {
    EmitStreamLineToCaller(
        Dbus(), send_to_, client_id_,
        vinput::client::SerializeStatusEvent(vinput::dbus::StatusToString(status), ime));
  }

  void OnPartialText(std::string_view text, bool ime) override {
    EmitStreamLineToCaller(Dbus(), send_to_, client_id_,
                           vinput::client::SerializePartialEvent(text, ime));
  }

  void OnRecognitionResult(const vinput::result::Payload& payload, bool ime,
                           std::optional<vinput::client::AudioTimeRange> audio) override {
    if (!payload.commitText.empty()) {
      EmitStreamLineToCaller(Dbus(), send_to_, client_id_,
                             vinput::client::SerializeCommittedEvent(payload, ime, audio));
    }
  }

private:
  std::string client_id_;
  LaneSupervisorOptions::ClientSendToFn send_to_;
};

CoreConfig LoadNormalizedConfig() {
  auto settings = LoadCoreConfig();
  NormalizeCoreConfig(&settings);
  return settings;
}

std::unique_ptr<vinput::daemon::audio::AudioInputSource>
CreateDefaultAudioCapture(std::string* error) {
  auto cap = std::make_unique<AudioCapture>();
  if (!cap->Start(error)) {
    return nullptr;
  }
  return cap;
}

void PopulateDefaultOptions(LaneSupervisorOptions& options,
                            vinput::daemon::asr::RecognitionSessionManager* recognition_manager,
                            RecognitionPipeline* pipeline) {
  if (!options.load_config) {
    options.load_config = LoadNormalizedConfig;
  }
  if (!options.create_asr_session && recognition_manager != nullptr) {
    options.create_asr_session = [recognition_manager](const std::function<void()>& wake_callback) {
      return recognition_manager->OpenSession(wake_callback);
    };
  }
  if (!options.run_postprocess && pipeline != nullptr) {
    options.run_postprocess = [pipeline](const PostprocessRequest& request,
                                         const CoreConfig& settings,
                                         const std::function<void()>& on_enter_postprocessing,
                                         const std::atomic<bool>* cancel_flag) {
      return pipeline->Process(request, settings, on_enter_postprocessing, cancel_flag);
    };
  }
  if (!options.create_headless_capture) {
    options.create_headless_capture = CreateDefaultAudioCapture;
  }
  if (!options.client_is_running) {
    options.client_is_running = vinput::client::IsRunning;
  }
  if (!options.client_broadcast) {
    options.client_broadcast = [](std::string_view line) { vinput::client::Broadcast(line); };
  }
  if (!options.client_send_to) {
    options.client_send_to = [](std::string_view client_id, std::string_view line) {
      return vinput::client::SendTo(client_id, line);
    };
  }
}

int MinPositiveTimeout(int current_min, int candidate) noexcept {
  if (candidate < 0) {
    return current_min;
  }
  if (current_min < 0) {
    return candidate;
  }
  return std::min(current_min, candidate);
}

} // namespace

class LaneSupervisor::PrimaryImeSink final : public LaneEventSink {
public:
  PrimaryImeSink(DbusService* dbus, LaneSupervisorOptions::ClientBroadcastFn broadcast,
                 LaneSupervisorOptions::ClientSendToFn send_to)
      : dbus_(dbus), broadcast_(std::move(broadcast)), send_to_(std::move(send_to)) {}

  class ScopedSuppressStreamMirror {
  public:
    explicit ScopedSuppressStreamMirror(PrimaryImeSink& sink) noexcept
        : sink_(sink), prev_(sink.suppress_stream_mirror_) {
      sink_.suppress_stream_mirror_ = true;
    }
    ~ScopedSuppressStreamMirror() { sink_.suppress_stream_mirror_ = prev_; }

    ScopedSuppressStreamMirror(const ScopedSuppressStreamMirror&) = delete;
    ScopedSuppressStreamMirror& operator=(const ScopedSuppressStreamMirror&) = delete;
    ScopedSuppressStreamMirror(ScopedSuppressStreamMirror&&) = delete;
    ScopedSuppressStreamMirror& operator=(ScopedSuppressStreamMirror&&) = delete;

  private:
    PrimaryImeSink& sink_;
    bool prev_ = false;
  };

  void BindStream(std::string stream_id) { active_stream_id_ = std::move(stream_id); }
  void ClearStream() noexcept { active_stream_id_.clear(); }
  [[nodiscard]] std::string_view ActiveStreamId() const noexcept { return active_stream_id_; }

  void OnStatusChanged(vinput::dbus::Status status, bool ime) override {
    if (ime && dbus_ != nullptr) {
      dbus_->EmitStatusChanged(vinput::dbus::StatusToString(status));
    }
    const std::string line =
        vinput::client::SerializeStatusEvent(vinput::dbus::StatusToString(status), ime);
    if (broadcast_) {
      broadcast_(line);
    }
    MirrorToStream(line);
    if (status == vinput::dbus::Status::Idle) {
      active_stream_id_.clear();
    }
  }

  void OnPartialText(std::string_view text, bool ime) override {
    if (ime && dbus_ != nullptr) {
      dbus_->EmitRecognitionPartial(std::string(text));
    }
    const std::string line = vinput::client::SerializePartialEvent(text, ime);
    if (broadcast_) {
      broadcast_(line);
    }
    MirrorToStream(line);
  }

  void OnRecognitionResult(const vinput::result::Payload& payload, bool ime,
                           std::optional<vinput::client::AudioTimeRange> audio) override {
    if (ime && dbus_ != nullptr) {
      dbus_->EmitRecognitionResult(vinput::result::Serialize(payload));
    }
    if (payload.commitText.empty()) {
      return;
    }
    const std::string line = vinput::client::SerializeCommittedEvent(payload, ime, audio);
    if (broadcast_) {
      broadcast_(line);
    }
    MirrorToStream(line);
  }

  void OnNotification(const vinput::notify::Notification& notification) override {
    if (dbus_ != nullptr) {
      dbus_->EmitDesktopNotification(notification);
    }
  }

private:
  void MirrorToStream(const std::string& line) const {
    if (suppress_stream_mirror_ || active_stream_id_.empty()) {
      return;
    }
    EmitStreamLineToCaller(dbus_, send_to_, active_stream_id_, line);
  }

  DbusService* dbus_ = nullptr;
  LaneSupervisorOptions::ClientBroadcastFn broadcast_;
  LaneSupervisorOptions::ClientSendToFn send_to_;
  std::string active_stream_id_;
  bool suppress_stream_mirror_ = false;
};

LaneSupervisor::LaneSupervisor(vinput::daemon::audio::AudioInputSource* primary_capture,
                               DbusService* dbus,
                               vinput::daemon::asr::RecognitionSessionManager* recognition_manager,
                               RecognitionPipeline* pipeline, LaneSupervisorOptions options)
    : dbus_(dbus), recognition_manager_(recognition_manager), options_(std::move(options)),
      primary_ducker_(options_.volume_adapter) {
  PopulateDefaultOptions(options_, recognition_manager_, pipeline);

  notify_fd_.Reset(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
  if (!notify_fd_.IsValid()) {
    VLOG_ERROR("failed to create lane supervisor notify fd: {}", std::strerror(errno));
  }

  if (recognition_manager_ != nullptr) {
    recognition_manager_->SetReloadResultCallback([this](bool success, const std::string& message) {
      if (success || dbus_ == nullptr || message.empty()) {
        return;
      }
      dbus_->EmitDesktopNotification(vinput::daemon::notify::MakeDaemonErrorNotification(
          std::string(_("ASR backend reload failed. The previous backend may still be active.")) +
          "\n" + message));
    });
  }

  primary_sink_ =
      std::make_unique<PrimaryImeSink>(dbus_, options_.client_broadcast, options_.client_send_to);
  primary_lane_ = std::make_unique<SessionLane>(MakeLaneDependencies(
      primary_capture, primary_sink_.get(), &primary_ducker_, /*warn_on_clipped_head=*/true));
}

LaneSupervisor::~LaneSupervisor() {
  Shutdown();
}

SessionLaneDependencies LaneSupervisor::MakeLaneDependencies(
    vinput::daemon::audio::AudioInputSource* source, LaneEventSink* sink,
    vinput::daemon::audio::OutputDucker* ducker, bool warn_on_clipped_head) const {
  return SessionLaneDependencies{
      .audio_source = source,
      .event_sink = sink,
      .output_ducker = ducker,
      .load_config = options_.load_config,
      .create_asr_session = options_.create_asr_session,
      .run_postprocess = options_.run_postprocess,
      .shared_notify_fd = notify_fd_.Get(),
      .warn_on_clipped_head = warn_on_clipped_head,
      .first_buffer_ready_timeout = options_.first_buffer_ready_timeout,
  };
}

DbusService::MethodResult LaneSupervisor::StartRecording() {
  return primary_lane_->Start(/*ime=*/true, /*is_command=*/false);
}

DbusService::MethodResult LaneSupervisor::StartCommandRecording(const std::string& selected_text) {
  return primary_lane_->Start(/*ime=*/true, /*is_command=*/true, selected_text);
}

DbusService::MethodResult LaneSupervisor::StopRecording(const std::string& scene_id) {
  return primary_lane_->Stop(/*ime=*/true, scene_id);
}

DbusService::MethodResult LaneSupervisor::ToggleRecording(const std::string& scene_id) {
  switch (primary_lane_->CurrentPhase()) {
  case LanePhase::Idle: {
    const auto result = StartRecording();
    return result.ok ? DbusService::MethodResult::Success("start") : result;
  }
  case LanePhase::Starting:
  case LanePhase::Recording: {
    const auto result = StopRecording(scene_id);
    return result.ok ? DbusService::MethodResult::Success("stop") : result;
  }
  case LanePhase::Stopping:
  case LanePhase::Inferring:
  case LanePhase::Postprocessing:
    break;
  }
  return DbusService::MethodResult::Failure(
      ::fmt::sprintf(_("Daemon is busy (status: %s)."), GetStatus().c_str()));
}

DbusService::MethodResult LaneSupervisor::CancelOperation(bool commit_raw_text) {
  return primary_lane_->Cancel(/*ime=*/true, commit_raw_text);
}

DbusService::MethodResult LaneSupervisor::StartPrimaryStream(vinput::file::UniqueFd fd,
                                                             const std::string& scene_id) {
  if (!primary_lane_->IsIdle()) {
    return DbusService::MethodResult::Failure(
        _("Voice input daemon is busy. Please wait for the current request to finish."));
  }

  const std::string client_id = "__stream-" + std::to_string(++stream_seq_) + "__";
  auto* lane_ptr = primary_lane_.get();
  auto stream_source = std::make_unique<vinput::daemon::audio::FdStreamAudioSource>(
      fd.Release(), [lane_ptr] { lane_ptr->NotifySourceEof(lane_ptr->CurrentSessionId()); });

  primary_sink_->BindStream(client_id);
  auto start_result = primary_lane_->Start(/*ime=*/true, /*is_command=*/false,
                                           /*selected_text=*/"", /*capture_device=*/"",
                                           /*default_scene_id=*/scene_id, std::move(stream_source));
  if (!start_result.ok) {
    primary_sink_->ClearStream();
    return start_result;
  }

  return DbusService::MethodResult::Success(client_id);
}

DbusService::MethodResult LaneSupervisor::StartHeadlessStream(vinput::file::UniqueFd fd,
                                                              const std::string& scene_id) {
  const std::string client_id = "__stream-" + std::to_string(++stream_seq_) + "__";
  auto managed = std::make_unique<ManagedLane>();
  managed->client_id = client_id;
  auto stream_source = std::make_unique<vinput::daemon::audio::FdStreamAudioSource>(fd.Release());
  auto* stream_source_ptr = stream_source.get();
  managed->owned_capture = std::move(stream_source);
  managed->sink = std::make_unique<StreamLaneSink>(client_id, dbus_, options_.client_send_to);
  managed->lane = std::make_unique<SessionLane>(
      MakeLaneDependencies(managed->owned_capture.get(), managed->sink.get(),
                           /*ducker=*/nullptr, /*warn_on_clipped_head=*/false));

  auto* lane_ptr = managed->lane.get();
  stream_source_ptr->SetEofCallback(
      [lane_ptr] { lane_ptr->NotifySourceEof(lane_ptr->CurrentSessionId()); });

  auto start_result = managed->lane->Start(/*ime=*/false, /*is_command=*/false,
                                           /*selected_text=*/"", /*capture_device=*/"",
                                           /*default_scene_id=*/scene_id);
  if (!start_result.ok) {
    managed->lane->Shutdown();
    return start_result;
  }

  stream_lanes_.emplace(client_id, std::move(managed));
  return DbusService::MethodResult::Success(client_id);
}

DbusService::MethodResult LaneSupervisor::TranscribeStream(int fd, const std::string& scene_id,
                                                           bool ime) {
  vinput::file::UniqueFd owned_fd(fd);
  if (shutting_down_.load(std::memory_order_acquire)) {
    return DbusService::MethodResult::Failure(_("daemon is shutting down"));
  }
  return ime ? StartPrimaryStream(std::move(owned_fd), scene_id)
             : StartHeadlessStream(std::move(owned_fd), scene_id);
}

DbusService::MethodResult LaneSupervisor::ReloadAsrBackend() {
  if (recognition_manager_ == nullptr) {
    return DbusService::MethodResult::Failure(_("ASR session manager is not initialized."));
  }
  const CoreConfig settings =
      options_.load_config ? options_.load_config() : LoadNormalizedConfig();
  std::string error;
  if (!recognition_manager_->SynchronizeBackend(settings, &error)) {
    std::string message = _("ASR backend reload failed. The previous backend may still be active.");
    if (!error.empty()) {
      message += "\n" + error;
    }
    VLOG_WARN("{}", message);
    return DbusService::MethodResult::Failure(message);
  }
  return DbusService::MethodResult::Success();
}

std::string LaneSupervisor::GetStatus() const {
  return primary_lane_->GetStatus();
}

vinput::dbus::AsrBackendState LaneSupervisor::GetAsrBackendState() const {
  if (recognition_manager_ == nullptr) {
    return {};
  }
  const auto snapshot = recognition_manager_->GetReloadSnapshot();
  return vinput::dbus::AsrBackendState{
      .target_provider_id = snapshot.target_provider_id,
      .target_model_id = snapshot.target_model_id,
      .effective_provider_id = snapshot.effective_provider_id,
      .effective_model_id = snapshot.effective_model_id,
      .last_error = snapshot.last_error,
      .reload_in_progress = snapshot.reload_in_progress,
      .has_effective_backend = snapshot.has_effective_backend,
      .remote_endpoints = {},
  };
}

void LaneSupervisor::EnqueueClientLine(std::string_view client_id, std::string_view line) {
  std::string err;
  const auto cmd = vinput::client::ParseClientCommand(line, &err);
  if (!cmd.has_value()) {
    VLOG_WARN("invalid client command: {}", err);
    return;
  }
  EnqueueClientCommand(client_id, *cmd);
}

void LaneSupervisor::EnqueueClientCommand(std::string_view client_id,
                                          const vinput::client::ClientCommand& command) {
  if (shutting_down_.load(std::memory_order_acquire)) {
    return;
  }
  {
    const std::scoped_lock lock(command_mutex_);
    command_queue_.push_back(
        QueuedClientCommand{.client_id = std::string(client_id), .command = command});
  }
  vinput::file::SignalEventFd(notify_fd_.Get());
}

int LaneSupervisor::GetNotifyFd() const noexcept {
  return notify_fd_.Get();
}

int LaneSupervisor::NextTimeoutMs() const {
  int timeout_ms = primary_lane_->NextTimeoutMs();
  for (const auto& [id, managed] : headless_lanes_) {
    (void)id;
    if (managed && managed->lane) {
      timeout_ms = MinPositiveTimeout(timeout_ms, managed->lane->NextTimeoutMs());
    }
  }
  for (const auto& [id, managed] : stream_lanes_) {
    (void)id;
    if (managed && managed->lane) {
      timeout_ms = MinPositiveTimeout(timeout_ms, managed->lane->NextTimeoutMs());
    }
  }
  return timeout_ms < 0 ? 1000 : timeout_ms;
}

void LaneSupervisor::DrainClientCommands() {
  std::deque<QueuedClientCommand> local;
  {
    const std::scoped_lock lock(command_mutex_);
    if (command_queue_.empty()) {
      return;
    }
    local.swap(command_queue_);
  }
  for (const auto& item : local) {
    DispatchClientCommand(item.client_id, item.command);
  }
}

std::optional<vinput::daemon::asr::SessionAsrOverride>
LaneSupervisor::SelectAsr(std::string_view client_id, const vinput::client::StartCommand& command) {
  std::string error;
  if (recognition_manager_ == nullptr) {
    error = _("ASR session factory is not configured.");
  } else {
    const ModelManager models;
    auto selected =
        recognition_manager_->SelectSession(options_.load_config(), command.asr, models);
    if (selected) {
      return std::move(*selected);
    }
    error = std::move(selected).error();
  }
  VLOG_WARN("client ASR selection rejected: {}", error);
  if (command.ime || client_id.empty()) {
    primary_sink_->OnStatusChanged(vinput::dbus::Status::Error, command.ime);
  } else {
    const auto status =
        vinput::client::SerializeStatusEvent(vinput::dbus::kStatusError, command.ime);
    options_.client_send_to(client_id, status);
  }
  if (dbus_ != nullptr) {
    dbus_->EmitDesktopNotification(vinput::daemon::notify::MakeDaemonErrorNotification(error));
  }
  return std::nullopt;
}

void LaneSupervisor::DispatchCommandToLane(
    SessionLane& lane, const vinput::client::ClientCommand& command,
    std::optional<vinput::daemon::asr::SessionAsrOverride> asr_override) {
  const auto result = std::visit(
      Overloaded{
          [&lane, &asr_override](const vinput::client::StartCommand& cmd) {
            const bool is_command = (cmd.mode == "command");
            return lane.Start(cmd.ime, is_command, cmd.selected_text, cmd.capture_device, {},
                              nullptr, std::move(asr_override));
          },
          [&lane](const vinput::client::StopCommand& cmd) { return lane.Stop(cmd.ime, cmd.scene); },
          [&lane](const vinput::client::CancelCommand& cmd) {
            return lane.Cancel(cmd.ime, cmd.commit_raw);
          },
          [&lane](const vinput::client::InjectCommand& cmd) {
            return lane.InjectText(cmd.ime, cmd.stage, cmd.text, cmd.scene);
          },
      },
      command);
  if (!result.ok) {
    VLOG_WARN("client command rejected: {}", result.message);
  }
}

bool LaneSupervisor::DispatchImmediateInject(std::string_view client_id,
                                             const vinput::client::ClientCommand& command,
                                             bool primary) {
  const auto* inject = std::get_if<vinput::client::InjectCommand>(&command);
  if (inject == nullptr || !SessionLane::IsImmediateInject(inject->stage, inject->scene)) {
    return false;
  }
  if (primary) {
    // Stateless injections must not reach a pipe's private StreamEvent feed.
    const PrimaryImeSink::ScopedSuppressStreamMirror suppress(*primary_sink_);
    DispatchCommandToLane(*primary_lane_, command);
  } else {
    HeadlessClientSink sink(std::string(client_id), dbus_, options_.client_send_to);
    sink.EmitImmediateText(inject->stage, inject->text, /*ime=*/false);
  }
  return true;
}

void LaneSupervisor::DispatchPrimaryStart(std::string_view client_id,
                                          const vinput::client::StartCommand& start) {
  if (auto rejected = primary_lane_->CheckStartAdmission()) {
    VLOG_WARN("client command rejected: {}", rejected->message);
    return;
  }
  std::optional<vinput::daemon::asr::SessionAsrOverride> asr_override;
  if (!start.asr.empty()) {
    asr_override = SelectAsr(client_id, start);
    if (!asr_override) {
      return;
    }
  }
  DispatchCommandToLane(*primary_lane_, start, std::move(asr_override));
}

void LaneSupervisor::DispatchHeadlessStart(std::string_view client_id,
                                           const vinput::client::StartCommand& start) {
  if (!CanStartContinuousRunner(client_id)) {
    return;
  }
  if (const auto it = headless_lanes_.find(client_id);
      it != headless_lanes_.end() && it->second && it->second->lane) {
    if (auto rejected = it->second->lane->CheckStartAdmission()) {
      VLOG_WARN("client command rejected: {}", rejected->message);
      return;
    }
  }
  std::optional<vinput::daemon::asr::SessionAsrOverride> asr_override;
  if (!start.asr.empty()) {
    asr_override = SelectAsr(client_id, start);
    if (!asr_override) {
      return;
    }
  }
  if (auto* managed = GetOrCreateHeadlessLane(client_id)) {
    DispatchCommandToLane(*managed->lane, start, std::move(asr_override));
  }
}

void LaneSupervisor::DispatchStartCommand(std::string_view client_id,
                                          const vinput::client::StartCommand& start) {
  if (start.continuous) {
    if (!start.ime && !client_id.empty()) {
      StartContinuousRunner(client_id, start);
    }
    return;
  }
  if (start.ime || client_id.empty()) {
    DispatchPrimaryStart(client_id, start);
    return;
  }
  DispatchHeadlessStart(client_id, start);
}

void LaneSupervisor::DispatchClientCommand(std::string_view client_id,
                                           const vinput::client::ClientCommand& command) {
  if (const auto* start = std::get_if<vinput::client::StartCommand>(&command)) {
    DispatchStartCommand(client_id, *start);
    return;
  }
  const bool is_ime = std::visit([](const auto& cmd) { return cmd.ime; }, command);
  const bool primary = is_ime || client_id.empty();
  if (DispatchImmediateInject(client_id, command, primary)) {
    return;
  }
  if (primary) {
    DispatchCommandToLane(*primary_lane_, command);
    return;
  }

  if (DispatchContinuousCommand(client_id, command)) {
    return;
  }

  if (auto* managed = GetOrCreateHeadlessLane(client_id)) {
    DispatchCommandToLane(*managed->lane, command);
  }
}

LaneSupervisor::ManagedLane* LaneSupervisor::GetOrCreateHeadlessLane(std::string_view client_id) {
  if (shutting_down_.load(std::memory_order_acquire) || client_id.empty()) {
    return nullptr;
  }
  if (const auto it = headless_lanes_.find(client_id); it != headless_lanes_.end()) {
    return it->second.get();
  }

  const std::string key(client_id);
  std::string cap_err;
  auto capture =
      options_.create_headless_capture ? options_.create_headless_capture(&cap_err) : nullptr;
  if (!capture) {
    VLOG_ERROR("failed to start audio capture for headless lane '{}': {}", key, cap_err);
    return nullptr;
  }

  auto managed = std::make_unique<ManagedLane>();
  managed->client_id = key;
  managed->owned_capture = std::move(capture);
  managed->sink = std::make_unique<HeadlessClientSink>(key, dbus_, options_.client_send_to);
  managed->lane = std::make_unique<SessionLane>(
      MakeLaneDependencies(managed->owned_capture.get(), managed->sink.get(),
                           /*ducker=*/nullptr, /*warn_on_clipped_head=*/true));
  return headless_lanes_.emplace(key, std::move(managed)).first->second.get();
}

bool LaneSupervisor::DispatchContinuousCommand(std::string_view client_id,
                                               const vinput::client::ClientCommand& command) {
  const auto it = continuous_runners_.find(client_id);
  if (it == continuous_runners_.end()) {
    return false;
  }
  if (const auto* stop = std::get_if<vinput::client::StopCommand>(&command)) {
    it->second->runner->RequestStop(stop->scene);
    return true;
  }
  if (std::holds_alternative<vinput::client::CancelCommand>(command)) {
    RetireContinuousRunner(it);
    if (const auto headless = headless_lanes_.find(client_id);
        headless != headless_lanes_.end() && headless->second && headless->second->lane) {
      DispatchCommandToLane(*headless->second->lane, command);
    }
    return true;
  }
  if (std::holds_alternative<vinput::client::InjectCommand>(command)) {
    return false;
  }
  return true;
}

bool LaneSupervisor::CanStartContinuousRunner(std::string_view client_id) {
  if (shutting_down_.load(std::memory_order_acquire) || client_id.empty()) {
    return false;
  }
  const auto existing = continuous_runners_.find(client_id);
  if (existing == continuous_runners_.end()) {
    return true;
  }
  if (!existing->second || !existing->second->runner) {
    continuous_runners_.erase(existing);
    return true;
  }
  if (!existing->second->runner->HasFinished()) {
    return false;
  }
  existing->second->runner->Poll();
  if (!existing->second->runner->IsStopped()) {
    return false;
  }
  continuous_runners_.erase(existing);
  return true;
}

void LaneSupervisor::StartContinuousRunner(std::string_view client_id,
                                           const vinput::client::StartCommand& command) {
  if (!CanStartContinuousRunner(client_id)) {
    VLOG_WARN("continuous start ignored for '{}': previous runner is still active", client_id);
    return;
  }
  if (const auto it = headless_lanes_.find(client_id); it != headless_lanes_.end() && it->second &&
                                                       it->second->lane &&
                                                       it->second->lane->CheckStartAdmission()) {
    VLOG_WARN("continuous start ignored for '{}': headless lane is still busy", client_id);
    return;
  }

  std::optional<vinput::daemon::asr::SessionAsrOverride> asr_override;
  if (!command.asr.empty()) {
    asr_override = SelectAsr(client_id, command);
    if (!asr_override) {
      return;
    }
  }

  const std::string key(client_id);
  std::string cap_err;
  auto capture =
      options_.create_headless_capture ? options_.create_headless_capture(&cap_err) : nullptr;
  if (!capture) {
    VLOG_ERROR("failed to start audio capture for continuous lane '{}': {}", key, cap_err);
    return;
  }
  capture->SetNotifyFd(notify_fd_.Get());

  auto load_config = asr_override
                         ? [settings = std::move(asr_override->settings)] { return settings; }
                         : options_.load_config;
  auto create_asr_session =
      asr_override ? std::move(asr_override->create_session) : options_.create_asr_session;
  auto sink = std::make_unique<HeadlessClientSink>(key, dbus_, options_.client_send_to);
  auto runner = std::make_unique<ContinuousCaptionRunner>(ContinuousCaptionDependencies{
      .capture = std::move(capture),
      .event_sink = sink.get(),
      .load_config = std::move(load_config),
      .create_asr_session = std::move(create_asr_session),
      .run_postprocess = options_.run_postprocess,
      .vad_model_path = options_.vad_model_path,
      .wake_owner = [fd = notify_fd_.Get()] { vinput::file::SignalEventFd(fd); },
  });

  if (runner->Start(command, /*start_paused=*/!primary_lane_->IsIdle())) {
    auto managed = std::make_unique<ManagedContinuousRunner>();
    managed->sink = std::move(sink);
    managed->runner = std::move(runner);
    continuous_runners_.emplace(key, std::move(managed));
  }
}

void LaneSupervisor::RetireContinuousRunner(
    std::map<std::string, std::unique_ptr<ManagedContinuousRunner>, std::less<>>::iterator it) {
  auto managed = std::move(it->second);
  continuous_runners_.erase(it);
  if (managed && managed->runner) {
    managed->runner->RequestCancel();
    retired_continuous_runners_.push_back(std::move(managed));
  }
}

void LaneSupervisor::PollContinuousRunners() {
  const bool ime_active = !primary_lane_->IsIdle();
  for (auto it = continuous_runners_.begin(); it != continuous_runners_.end();) {
    if (!options_.client_is_running(it->first)) {
      auto next = std::next(it);
      RetireContinuousRunner(it);
      it = next;
      continue;
    }
    auto& runner = *it->second->runner;
    runner.SetPaused(ime_active);
    const bool finished = runner.HasFinished();
    runner.Poll();
    if (runner.IsStopped() && finished) {
      it = continuous_runners_.erase(it);
      continue;
    }
    ++it;
  }
  ReapRetiredContinuousRunners();
}

void LaneSupervisor::ReapRetiredContinuousRunners() {
  std::erase_if(retired_continuous_runners_, [](const auto& managed) {
    return !managed || !managed->runner || managed->runner->HasFinished();
  });
}

void LaneSupervisor::RetireLane(std::unique_ptr<ManagedLane> managed) {
  if (!managed) {
    return;
  }
  if (managed->lane) {
    managed->lane->RequestShutdown();
    if (!managed->lane->HasFinished()) {
      retired_lanes_.push_back(std::move(managed));
      return;
    }
  }
}

void LaneSupervisor::ReapRetiredLanes() {
  std::erase_if(retired_lanes_, [](const auto& managed) {
    return !managed || !managed->lane || managed->lane->HasFinished();
  });
}

void LaneSupervisor::ReclaimIdleStreamLanes() {
  std::vector<std::string> to_reclaim;
  for (const auto& [id, managed] : stream_lanes_) {
    if (managed && managed->lane && managed->lane->IsIdle()) {
      to_reclaim.push_back(id);
    }
  }
  for (const auto& id : to_reclaim) {
    ReclaimLane(id);
  }
}

void LaneSupervisor::FlushDeferredActions() {
  vinput::file::DrainEventFd(notify_fd_.Get());
  DrainClientCommands();

  primary_lane_->ProcessPendingEvents();
  PollContinuousRunners();
  for (const auto& [id, managed] : headless_lanes_) {
    (void)id;
    if (managed && managed->lane) {
      managed->lane->ProcessPendingEvents();
    }
  }
  for (const auto& [id, managed] : stream_lanes_) {
    (void)id;
    if (managed && managed->lane) {
      managed->lane->ProcessPendingEvents();
    }
  }

  ReapRetiredContinuousRunners();
  ReapRetiredLanes();
  ReclaimIdleStreamLanes();
}

void LaneSupervisor::ReclaimLane(std::string_view client_id) {
  if (client_id.empty()) {
    return;
  }
  // Drop queued-but-undispatched commands for this client; FlushDeferredActions must
  // never resurrect a reclaimed lane by dispatching a stale start command.
  {
    const std::scoped_lock lock(command_mutex_);
    std::erase_if(command_queue_, [client_id](const QueuedClientCommand& item) {
      return item.client_id == client_id;
    });
  }
  if (primary_sink_ && primary_sink_->ActiveStreamId() == client_id) {
    primary_lane_->AbortActiveAttempt();
    primary_sink_->ClearStream();
    return;
  }
  if (const auto it = continuous_runners_.find(client_id); it != continuous_runners_.end()) {
    RetireContinuousRunner(it);
  }
  if (const auto it = headless_lanes_.find(client_id); it != headless_lanes_.end()) {
    auto managed = std::move(it->second);
    headless_lanes_.erase(it);
    RetireLane(std::move(managed));
  }
  if (const auto it = stream_lanes_.find(client_id); it != stream_lanes_.end()) {
    auto managed = std::move(it->second);
    stream_lanes_.erase(it);
    RetireLane(std::move(managed));
  }
}

void LaneSupervisor::Shutdown() {
  shutting_down_.store(true, std::memory_order_release);
  {
    const std::scoped_lock lock(command_mutex_);
    command_queue_.clear();
  }
  for (auto& [id, managed] : stream_lanes_) {
    (void)id;
    if (managed && managed->lane) {
      managed->lane->Shutdown();
    }
  }
  stream_lanes_.clear();

  for (auto& [id, managed] : headless_lanes_) {
    (void)id;
    if (managed && managed->lane) {
      managed->lane->Shutdown();
    }
  }
  headless_lanes_.clear();

  for (auto& managed : retired_lanes_) {
    if (managed && managed->lane) {
      managed->lane->Shutdown();
    }
  }
  retired_lanes_.clear();

  ShutdownContinuousRunners();

  if (primary_sink_) {
    primary_sink_->ClearStream();
  }
  if (primary_lane_) {
    primary_lane_->Shutdown();
  }
}

void LaneSupervisor::ShutdownContinuousRunners() {
  for (auto& [id, managed] : continuous_runners_) {
    (void)id;
    if (managed && managed->runner) {
      managed->runner->Shutdown();
    }
  }
  continuous_runners_.clear();

  for (auto& managed : retired_continuous_runners_) {
    if (managed && managed->runner) {
      managed->runner->Shutdown();
    }
  }
  retired_continuous_runners_.clear();
}

std::size_t LaneSupervisor::HeadlessLaneCount() const noexcept {
  return headless_lanes_.size() + continuous_runners_.size();
}

std::size_t LaneSupervisor::StreamLaneCount() const noexcept {
  return stream_lanes_.size();
}

std::string LaneSupervisor::GetHeadlessLaneStatus(std::string_view client_id) const {
  if (const auto it = continuous_runners_.find(client_id);
      it != continuous_runners_.end() && it->second && it->second->runner) {
    return it->second->runner->GetStatus();
  }
  if (const auto it = headless_lanes_.find(client_id);
      it != headless_lanes_.end() && it->second && it->second->lane) {
    return it->second->lane->GetStatus();
  }
  return vinput::dbus::kStatusIdle;
}

} // namespace vinput::daemon::runtime
