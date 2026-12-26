#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <fcitx-utils/capabilityflags.h>
#include <fcitx-utils/dbus/matchrule.h>
#include <fcitx-utils/dbus/message.h>
#include <fcitx-utils/event.h>
#include <fcitx-utils/i18n.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/textformatflags.h>
#include <fcitx/candidatelist.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputpanel.h>
#include <fcitx/text.h>
#include <fcitx/userinterface.h>
#include <fmt/printf.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/dbus/dbus_interface.h"
#include "common/frontend/preedit_format.h"
#include "common/runtime/runtime_defaults.h"
#include "common/scene/postprocess_scene.h"
#include "common/utils/debug_log.h"

#include "config/vinput_config.h"
#include "core/vinput.h"
#include "notifications_public.h"

using namespace vinput::dbus;

namespace {

constexpr auto kStatusClock = 1; // POSIX CLOCK_MONOTONIC
constexpr uint64_t kStatusSyncIntervalUsec = 200ULL * 1000;
constexpr std::size_t kWaylandSafePreeditBytes = 3900; // Below Wayland IMv2 4000-byte limit.
constexpr auto kPolledIdleRecoveryDelay =
    std::chrono::milliseconds(vinput::runtime::kDbusCallTimeoutMs);
std::string StartingPreeditText() {
  return vinput::frontend::StatusPreeditText(vinput::dbus::Status::Starting, false);
}
std::string RecordingPreeditText() {
  return vinput::frontend::StatusPreeditText(vinput::dbus::Status::Recording, false);
}

std::string CommandingPreeditText() {
  return vinput::frontend::StatusPreeditText(vinput::dbus::Status::Recording, true);
}

std::string InferringPreeditText() {
  return vinput::frontend::StatusPreeditText(vinput::dbus::Status::Inferring, false);
}

std::string PostprocessingPreeditText(bool command_mode, bool raw_prev = true) {
  if (command_mode || raw_prev) {
    return vinput::frontend::StatusPreeditText(vinput::dbus::Status::Postprocessing, command_mode);
  }
  return _("... Postprocessing ... (Esc: Cancel)");
}

std::string ApplyingCommandPreeditText() {
  return vinput::frontend::StatusPreeditText(vinput::dbus::Status::Postprocessing, true);
}

std::string CommandTranscriptPreeditText(const std::string& text) {
  return fmt::sprintf(_("Command: %s"), text);
}

std::string DaemonUnavailablePreeditText() {
  return _("Voice input daemon is unavailable.");
}

std::string DaemonNotRespondingPreeditText() {
  return _("Voice input daemon is not responding.");
}

using vinput::frontend::ComposeLivePreedit;
using vinput::frontend::LimitPreviewText;

std::string RenderMethodCallFailure(std::string_view error_name, std::string_view error_message,
                                    std::string fallback) {
  if (error_name == "org.freedesktop.DBus.Error.ServiceUnknown" ||
      error_name == "org.freedesktop.DBus.Error.NameHasNoOwner") {
    return DaemonUnavailablePreeditText();
  }
  if (error_name == "org.freedesktop.DBus.Error.NoReply" ||
      error_name == "org.freedesktop.DBus.Error.Timeout") {
    return DaemonNotRespondingPreeditText();
  }

  if (!error_message.empty()) {
    const auto newline_pos = error_message.find('\n');
    if (newline_pos != std::string_view::npos) {
      return std::string(error_message.substr(0, newline_pos));
    }
    return std::string(error_message);
  }
  return fallback;
}

void AssignRpcError(std::string* error, std::string_view message) {
  if (error != nullptr) {
    if (message.empty()) {
      error->clear();
    } else {
      *error = message;
    }
  }
}

const vinput::result::Candidate*
FindAsrCandidate(const std::vector<vinput::result::Candidate>& candidates, bool is_command,
                 std::string_view command_selected_text) {
  for (const auto& candidate : candidates) {
    if (candidate.source == vinput::result::kSourceAsr) {
      return &candidate;
    }
  }
  for (const auto& candidate : candidates) {
    if (candidate.source != vinput::result::kSourceRaw) {
      continue;
    }
    if (!is_command || candidate.text != command_selected_text) {
      return &candidate;
    }
  }
  return nullptr;
}

struct LlmCandidateSummary {
  int distinct_count = 0;
  bool commit_from_llm = false;
};

LlmCandidateSummary SummarizeLlmCandidates(const std::vector<vinput::result::Candidate>& candidates,
                                           std::string_view commit_text) {
  LlmCandidateSummary summary;
  for (const auto& candidate : candidates) {
    if (candidate.source != vinput::result::kSourceLlm) {
      continue;
    }
    ++summary.distinct_count;
    if (candidate.text == commit_text) {
      summary.commit_from_llm = true;
    }
  }
  return summary;
}

bool HasPreviewFormat(const fcitx::Text& text) {
  return text.size() == 1 && text.formatAt(0).test(fcitx::TextFormatFlag::Underline) &&
         text.formatAt(0).test(fcitx::TextFormatFlag::DontCommit);
}

} // namespace

void VinputEngine::setupDBusWatcher() {
  if (bus_ == nullptr) {
    return;
  }

  const std::weak_ptr<bool> token = lifetime_token_;

  const fcitx::dbus::MatchRule result_rule(kBusName, kObjectPath, kInterface,
                                           kSignalRecognitionResult);

  result_slot_ = bus_->addMatch(result_rule, [this, token](fcitx::dbus::Message& msg) {
    if (token.expired()) {
      return true;
    }
    onRecognitionResult(msg);
    return true;
  });

  const fcitx::dbus::MatchRule partial_rule(kBusName, kObjectPath, kInterface,
                                            kSignalRecognitionPartial);

  partial_slot_ = bus_->addMatch(partial_rule, [this, token](fcitx::dbus::Message& msg) {
    if (token.expired()) {
      return true;
    }
    onRecognitionPartial(msg);
    return true;
  });

  const fcitx::dbus::MatchRule status_rule(kBusName, kObjectPath, kInterface, kSignalStatusChanged);

  status_slot_ = bus_->addMatch(status_rule, [this, token](fcitx::dbus::Message& msg) {
    if (token.expired()) {
      return true;
    }
    onStatusChanged(msg);
    return true;
  });
}

bool VinputEngine::callStartRecording() {
  command_selected_text_.clear();
  return beginRecordingCall(kMethodStartRecording, nullptr);
}

bool VinputEngine::callStartCommandRecording(const std::string& selected_text) {
  command_selected_text_ = selected_text;
  return beginRecordingCall(kMethodStartCommandRecording, &selected_text);
}

bool VinputEngine::beginRecordingCall(const char* method, const std::string* selected_text) {
  flushContextBuffer();
  if (bus_ == nullptr || !daemonSyncAllowed()) {
    noteDaemonSyncFailure();
    return false;
  }
  auto msg = bus_->createMethodCall(kBusName, kObjectPath, kInterface, method);
  if (selected_text != nullptr) {
    msg << *selected_text;
  }
  const std::weak_ptr<bool> token = lifetime_token_;
  pending_start_call_slot_ = msg.callAsync(vinput::runtime::kDbusCallTimeoutUsec,
                                           [this, token, method](fcitx::dbus::Message& reply) {
                                             if (token.expired()) {
                                               return true;
                                             }
                                             auto slot = std::move(pending_start_call_slot_);
                                             if (!reply || reply.isError()) {
                                               handleRecordingStartRejected(reply, method);
                                               return true;
                                             }
                                             clearDaemonSyncFailure();
                                             return true;
                                           });
  if (!pending_start_call_slot_) {
    noteDaemonSyncFailure();
    return false;
  }
  return true;
}

void VinputEngine::handleRecordingStartRejected(fcitx::dbus::Message& reply,
                                                std::string_view log_label) {
  noteDaemonSyncFailure();
  VLOG_ERROR("{} rejected by daemon", log_label);
  auto* ic = resolveFrontendInputContext();
  finishFrontendSession(ic);
  if (ic == nullptr) {
    return;
  }
  updateVoicePresentation(ic, reply
                                  ? RenderMethodCallFailure(reply.errorName(), reply.errorMessage(),
                                                            DaemonUnavailablePreeditText())
                                  : DaemonUnavailablePreeditText());
}

bool VinputEngine::callStopRecording(const std::string& scene_id) {
  if (bus_ == nullptr || !daemonSyncAllowed()) {
    noteDaemonSyncFailure();
    return false;
  }
  auto msg = bus_->createMethodCall(kBusName, kObjectPath, kInterface, kMethodStopRecording);
  msg << scene_id;
  const std::weak_ptr<bool> token = lifetime_token_;
  pending_stop_call_slot_ = msg.callAsync(
      vinput::runtime::kDbusCallTimeoutUsec, [this, token](fcitx::dbus::Message& reply) {
        if (token.expired()) {
          return true;
        }
        auto slot = std::move(pending_stop_call_slot_);
        if (!reply || reply.isError()) {
          noteDaemonSyncFailure();
          VLOG_ERROR("StopRecording rejected by daemon");
          auto* ic = resolveFrontendInputContext();
          finishFrontendSession(ic);
          if (ic) {
            updateVoicePresentation(
                ic, reply ? RenderMethodCallFailure(reply.errorName(), reply.errorMessage(),
                                                    DaemonUnavailablePreeditText())
                          : DaemonUnavailablePreeditText());
          }
          return true;
        }
        clearDaemonSyncFailure();
        return true;
      });
  if (!pending_stop_call_slot_) {
    noteDaemonSyncFailure();
    return false;
  }
  return true;
}

void VinputEngine::callCancelOperation(bool commit_raw_text) {
  if (bus_ == nullptr) {
    return;
  }

  auto msg = bus_->createMethodCall(kBusName, kObjectPath, kInterface, kMethodCancelOperation);
  msg << commit_raw_text;
  msg.send();
}

void VinputEngine::ensureStatusSync() {
  const bool needs_sync = session_.has_value() || status_ic_ != nullptr;
  if (!needs_sync) {
    stopStatusSyncIfIdle();
    return;
  }

  if (!status_sync_event_) {
    const std::weak_ptr<bool> token = lifetime_token_;
    status_sync_event_ = instance_->eventLoop().addTimeEvent(
        kStatusClock, fcitx::now(kStatusClock) + kStatusSyncIntervalUsec, 0,
        [this, token](fcitx::EventSourceTime* event, uint64_t) {
          if (token.expired()) {
            return false;
          }
          syncFrontendWithDaemonStatus();
          if (!session_.has_value() && status_ic_ == nullptr) {
            return false;
          }
          event->setNextInterval(kStatusSyncIntervalUsec);
          return true;
        });
    return;
  }

  status_sync_event_->setTime(fcitx::now(kStatusClock) + kStatusSyncIntervalUsec);
  status_sync_event_->setEnabled(true);
}

void VinputEngine::stopStatusSyncIfIdle() {
  if (session_.has_value() || status_ic_ != nullptr) {
    return;
  }
  if (status_sync_event_) {
    status_sync_event_->setEnabled(false);
  }
  status_poll_gate_.Cancel();
  pending_status_call_slot_.reset();
}

VinputEngine::Session& VinputEngine::ensureFrontendSession(fcitx::InputContext* context) {
  if (session_) {
    return *session_;
  }
  Session& session = session_.emplace(Session{});
  session.press_time = std::chrono::steady_clock::now();
  // Check before our own starting or recording status replaces the panel preedit.
  const auto& panel = context->inputPanel();
  if (!panel.preedit().empty() || !panel.clientPreedit().empty()) {
    session.preview = InlinePreviewState::PanelOnly;
  }
  return session;
}

void VinputEngine::enterPendingStartState(fcitx::InputContext* ic, const fcitx::Key& trigger,
                                          bool command_mode) {
  if (ic == nullptr) {
    return;
  }
  rememberInputContext(ic);
  status_poll_gate_.Invalidate(); // A prior session's delayed status is stale.
  if (status_ic_ != nullptr && status_ic_ != ic) {
    clearVoicePresentation(status_ic_);
  }
  const bool raw_prev = vinput::scene::Resolve(scene_config_, active_scene_id_).raw_prev;
  Session& session = ensureFrontendSession(ic);
  session.phase = Session::Phase::PendingStart;
  session.ic = ic;
  session.trigger = trigger;
  session.command_mode = command_mode;
  session.raw_prev = raw_prev;
  status_ic_ = ic;
  updateVoicePresentation(
      ic, ComposeLivePreedit({}, StartingPreeditText(), max_streaming_display_width_));
  ensureStatusSync();
}

void VinputEngine::enterRecordingState(fcitx::InputContext* ic, const fcitx::Key& trigger,
                                       bool command_mode) {
  if (ic == nullptr) {
    return;
  }
  rememberInputContext(ic);
  if (status_ic_ != nullptr && status_ic_ != ic) {
    clearVoicePresentation(status_ic_);
  }
  const bool stop_after_start =
      (trigger_mode_ == TriggerMode::Hold || (session_ && session_->stop_on_release)) && session_ &&
      session_->phase == Session::Phase::PendingStart && session_->trigger_released;
  const bool raw_prev = session_ ? session_->raw_prev
                                 : vinput::scene::Resolve(scene_config_, active_scene_id_).raw_prev;
  Session& session = ensureFrontendSession(ic);
  session.phase = Session::Phase::Recording;
  session.ic = ic;
  session.trigger = trigger;
  session.command_mode = command_mode;
  session.raw_prev = raw_prev;
  status_ic_ = ic;
  restoreRecordingPreedit();
  ensureStatusSync();
  if (stop_after_start) {
    scheduleStopRecording();
  }
}

void VinputEngine::enterBusyState(fcitx::InputContext* ic, bool command_mode,
                                  const std::string& preedit_text, bool postprocessing,
                                  std::optional<bool> raw_prev) {
  if (ic == nullptr) {
    return;
  }
  rememberInputContext(ic);
  if (status_ic_ != nullptr && status_ic_ != ic) {
    clearVoicePresentation(status_ic_);
  }
  const bool effective_raw_prev = raw_prev.value_or(
      session_ ? session_->raw_prev
               : vinput::scene::Resolve(scene_config_, active_scene_id_).raw_prev);
  const auto phase = postprocessing ? Session::Phase::Postprocessing : Session::Phase::Inferring;
  auto* prior_ic = ensureFrontendSession(ic).ic;
  yieldInlinePreview(prior_ic);
  if (!session_) {
    return;
  }
  session_->phase = phase;
  session_->ic = ic;
  session_->trigger = fcitx::Key();
  session_->command_mode = command_mode;
  session_->raw_prev = effective_raw_prev;
  status_ic_ = ic;
  if (!session_->raw_prev) {
    updateVoicePresentation(ic, preedit_text);
  } else if (postprocessing && !session_->transcript_text.empty()) {
    updatePostprocessingPreview(ic, command_mode, preedit_text, session_->transcript_text);
  } else {
    updateLiveTranscript(ic, session_->transcript_text, preedit_text);
  }
  ensureStatusSync();
}

void VinputEngine::updatePostprocessingPreview(fcitx::InputContext* ic, bool command_mode,
                                               const std::string& preedit_text,
                                               const std::string& transcript_text) {
  const std::string status_text = command_mode ? ApplyingCommandPreeditText() : preedit_text;
  const std::string raw_text =
      command_mode ? CommandTranscriptPreeditText(transcript_text) : transcript_text;
  if (config_.multilinePreview.value()) {
    const auto lines = vinput::frontend::WrapPreviewLines(raw_text, max_streaming_display_width_);
    if (lines.size() > 1) {
      updateVoicePresentation(ic, status_text, {}, PreeditTarget::Panel, lines);
      return;
    }
  }
  const auto transcript = LimitPreviewText(raw_text, max_streaming_display_width_);
  updateVoicePresentation(ic, status_text, transcript);
}

void VinputEngine::finishFrontendSession(fcitx::InputContext* fallback_ic) {
  status_poll_gate_.Invalidate();
  auto* ic = status_ic_;
  if (session_) {
    ic = session_->ic;
  } else if (fallback_ic != nullptr) {
    ic = fallback_ic;
  }
  yieldInlinePreview(ic);
  session_.reset();
  polled_idle_since_.reset();
  command_selected_text_.clear();
  if (status_ic_ == ic) {
    status_ic_ = nullptr;
  }
  if (ic != nullptr) {
    clearVoicePresentation(ic);
  }
  stopStatusSyncIfIdle();
}

std::string VinputEngine::queryDaemonStatus() const {
  if (bus_ == nullptr || !daemonSyncAllowed()) {
    return {};
  }

  auto msg = bus_->createMethodCall(kBusName, kObjectPath, kInterface, kMethodGetStatus);
  auto reply = msg.call(vinput::runtime::kDbusCallTimeoutUsec);
  if (!reply || reply.isError()) {
    VLOG_DEBUG("daemon status query failed reply={} error={}", reply ? reply.errorName() : "(null)",
               reply ? reply.errorMessage() : "(no reply)");
    noteDaemonSyncFailure();
    return {};
  }
  clearDaemonSyncFailure();

  std::string status;
  reply >> status;
  last_known_daemon_status_ = status;
  return status;
}

bool VinputEngine::callSyncRpc(const char* member, const std::string& fallback_error,
                               std::string* error, const std::string* arg) {
  if (bus_ == nullptr) {
    AssignRpcError(error, _("D-Bus is unavailable."));
    noteDaemonSyncFailure();
    return false;
  }
  if (!daemonSyncAllowed()) {
    AssignRpcError(error, _("Daemon access is temporarily throttled."));
    noteDaemonSyncFailure();
    return false;
  }

  auto msg = bus_->createMethodCall(kBusName, kObjectPath, kInterface, member);
  if (arg != nullptr) {
    msg << *arg;
  }
  auto reply = msg.call(vinput::runtime::kDbusCallTimeoutUsec);
  if (!reply) {
    VLOG_DEBUG("D-Bus RPC '{}' failed: no reply", member);
    noteDaemonSyncFailure();
    AssignRpcError(error, _("Failed to contact vinput-daemon."));
    return false;
  }

  if (reply.isError()) {
    VLOG_DEBUG("D-Bus RPC '{}' failed reply={} error={}", member, reply.errorName(),
               reply.errorMessage());
    noteDaemonSyncFailure();
    const std::string err_msg = reply.errorMessage();
    AssignRpcError(error, err_msg.empty() ? fallback_error : err_msg);
    return false;
  }

  clearDaemonSyncFailure();
  AssignRpcError(error, {});
  return true;
}

bool VinputEngine::callReloadAsrBackend(std::string* error) {
  return callSyncRpc(kMethodReloadAsrBackend, _("Failed to reload ASR backend."), error);
}

bool VinputEngine::daemonSyncAllowed() const {
  return std::chrono::steady_clock::now() >= daemon_sync_blocked_until_;
}

void VinputEngine::noteDaemonSyncFailure() const {
  daemon_sync_blocked_until_ =
      std::chrono::steady_clock::now() + vinput::runtime::kDaemonFailureCooldown;
  VLOG_DEBUG(
      "daemon sync temporarily throttled for {} ms",
      std::chrono::duration_cast<std::chrono::milliseconds>(vinput::runtime::kDaemonFailureCooldown)
          .count());
}

void VinputEngine::clearDaemonSyncFailure() const {
  daemon_sync_blocked_until_ = std::chrono::steady_clock::time_point{};
}

bool VinputEngine::shouldDelayPolledIdleStatus(const std::string& status) {
  if (status != kStatusIdle || !session_) {
    polled_idle_since_.reset();
    return false;
  }
  const auto now = std::chrono::steady_clock::now();
  if (!polled_idle_since_) {
    polled_idle_since_ = now;
  }
  if (now - *polled_idle_since_ < kPolledIdleRecoveryDelay) {
    return true;
  }
  polled_idle_since_.reset();
  return false;
}

void VinputEngine::handleDaemonStatusReply(fcitx::dbus::Message& reply) {
  if (!reply || reply.isError()) {
    noteDaemonSyncFailure();
    return;
  }
  clearDaemonSyncFailure();

  std::string status;
  reply >> status;
  last_known_daemon_status_ = status;
  if (status.empty() || (!session_ && status_ic_ == nullptr)) {
    return;
  }

  if (shouldDelayPolledIdleStatus(status)) {
    return;
  }
  applyDaemonStatusLocally(status);
}

void VinputEngine::syncFrontendWithDaemonStatus() {
  if (bus_ == nullptr || !daemonSyncAllowed()) {
    return;
  }
  const auto ticket = status_poll_gate_.TryBegin();
  if (!ticket.has_value()) {
    return; // Exactly one status query may be pending.
  }

  auto msg = bus_->createMethodCall(kBusName, kObjectPath, kInterface, kMethodGetStatus);
  const std::weak_ptr<bool> token = lifetime_token_;
  pending_status_call_slot_ =
      msg.callAsync(vinput::runtime::kDbusCallTimeoutUsec,
                    [this, token, ticket = *ticket](fcitx::dbus::Message& reply) {
                      if (token.expired() || !status_poll_gate_.IsActive(ticket)) {
                        return true;
                      }
                      auto slot = std::move(pending_status_call_slot_);
                      if (!status_poll_gate_.Complete(ticket)) {
                        return true; // A newer session or status signal superseded this query.
                      }
                      handleDaemonStatusReply(reply);
                      return true;
                    });
  if (!pending_status_call_slot_) {
    status_poll_gate_.Cancel();
    noteDaemonSyncFailure();
  }
}

bool VinputEngine::resolveSessionRawPrev() const {
  if (session_.has_value()) {
    return session_->raw_prev;
  }
  return vinput::scene::Resolve(scene_config_, active_scene_id_).raw_prev;
}

void VinputEngine::applyDaemonStatusTransition(fcitx::InputContext* ic, vinput::dbus::Status status,
                                               bool command_mode) {
  const auto trigger = session_ ? session_->trigger : fcitx::Key();
  switch (status) {
  case Status::Starting:
    if (!session_ || session_->phase != Session::Phase::PendingStart) {
      enterPendingStartState(ic, trigger, command_mode);
    }
    return;
  case Status::Recording:
    enterRecordingState(ic, trigger, command_mode);
    return;
  case Status::Stopping:
  case Status::Inferring:
    enterBusyState(ic, command_mode, InferringPreeditText(), false, resolveSessionRawPrev());
    return;
  case Status::Postprocessing: {
    const bool raw_prev = resolveSessionRawPrev();
    enterBusyState(ic, command_mode, PostprocessingPreeditText(command_mode, raw_prev), true,
                   raw_prev);
    return;
  }
  case Status::Idle:
  case Status::Error:
    finishFrontendSession(ic);
    return;
  }
}

void VinputEngine::applyDaemonStatusLocally(const std::string& status,
                                            fcitx::InputContext* fallback_ic,
                                            bool prefer_command_mode) {
  if (status == kStatusIdle && !session_.has_value() && status_ic_ == nullptr) {
    return;
  }

  auto* ic = resolveFrontendInputContext(fallback_ic);
  if (ic == nullptr) {
    return;
  }

  const bool command_mode = session_ ? session_->command_mode : prefer_command_mode;
  applyDaemonStatusTransition(ic, vinput::dbus::StringToStatus(status), command_mode);
}

void VinputEngine::recordAsrCandidateContext(fcitx::InputContext* ic,
                                             const vinput::result::Payload& payload,
                                             bool is_command,
                                             const std::string& command_selected_text) {
  const auto* asr_candidate =
      FindAsrCandidate(payload.candidates, is_command, command_selected_text);
  if (asr_candidate != nullptr && !asr_candidate->text.empty()) {
    appendContextEntry(asr_candidate->text, "asr", ic);
  }
}

void VinputEngine::commitResultText(fcitx::InputContext* ic, const vinput::result::Payload& payload,
                                    bool commit_from_llm) {
  if (commit_from_llm) {
    appendContextEntry(payload.commitText, "llm", ic);
  }
  suppressNextCommitContext(payload.commitText);
  ic->commitString(payload.commitText);
}

void VinputEngine::restoreRecordingPreedit() {
  if (session_.has_value()) {
    // A status refresh can maintain an inline preview, but only a partial can start one.
    const bool keep_inline = session_->preview == InlinePreviewState::Active &&
                             session_->phase == Session::Phase::Recording &&
                             !session_->command_mode && !session_->transcript_text.empty();
    updateLiveTranscript(session_->ic, session_->transcript_text,
                         session_->command_mode ? CommandingPreeditText() : RecordingPreeditText(),
                         keep_inline ? PreeditTarget::InlineIfSupported : PreeditTarget::Panel);
  }
}

void VinputEngine::onRecognitionResult(fcitx::dbus::Message& msg) {
  std::string payload_text;
  msg >> payload_text;
  handleRecognitionResultPayload(payload_text);
}

void VinputEngine::handleRecognitionResultPayload(const std::string& payload_text) {
  const bool recording_active = isRecordingActive();
  const bool has_session = session_.has_value() && !recording_active;
  const bool is_command = has_session && session_->command_mode;
  const std::string command_selected_text = is_command ? command_selected_text_ : std::string{};
  auto* ic = resolveFrontendInputContext();

  if (ic == nullptr) {
    return;
  }

  rememberInputContext(ic);

  const auto payload = vinput::result::Parse(payload_text);
  if (!recording_active) {
    finishFrontendSession(ic);
  } else if (status_ic_ == ic && (!session_.has_value() || status_ic_ != session_->ic)) {
    clearVoicePresentation(status_ic_);
    status_ic_ = nullptr;
  }

  if (payload.commitText.empty()) {
    if (recording_active) {
      restoreRecordingPreedit();
    }
    return;
  }

  recordAsrCandidateContext(ic, payload, is_command, command_selected_text);
  const auto llm_summary = SummarizeLlmCandidates(payload.candidates, payload.commitText);

  // Dictation presents every distinct choice: raw is option 1 and the primary LLM rewrite is
  // focused. Command mode keeps its existing behavior because its payload also contains the
  // selected text and spoken command as metadata candidates.
  // Concurrently injected results during an active recording session never open the candidate menu.
  const bool should_show_result_menu =
      !recording_active &&
      (is_command ? llm_summary.distinct_count > 1 : payload.candidates.size() > 1);
  if (should_show_result_menu) {
    showResultMenu(ic, payload);
    return;
  }

  commitResultText(ic, payload, llm_summary.commit_from_llm);

  if (recording_active) {
    restoreRecordingPreedit();
  }
}

void VinputEngine::onRecognitionPartial(fcitx::dbus::Message& msg) {
  std::string transcript_text;
  msg >> transcript_text;
  handleRecognitionPartial(transcript_text);
}

void VinputEngine::handleInjectedRecognitionPartial(fcitx::InputContext* ic,
                                                    const std::string& transcript_text) {
  if (transcript_text.empty()) {
    if (status_ic_ == ic) {
      status_ic_ = nullptr;
      clearVoicePresentation(ic);
    }
    return;
  }
  if (status_ic_ != nullptr && status_ic_ != ic) {
    clearVoicePresentation(status_ic_);
  }
  status_ic_ = ic;
  updateLiveTranscript(ic, transcript_text, "");
}

void VinputEngine::handleRecognitionPartial(const std::string& transcript_text) {
  auto* ic = resolveFrontendInputContext();
  if (ic == nullptr) {
    return;
  }

  rememberInputContext(ic);
  if (!session_.has_value()) {
    handleInjectedRecognitionPartial(ic, transcript_text);
    return;
  }

  auto& session = *session_;
  session.transcript_text = transcript_text;
  if (session.phase == Session::Phase::Postprocessing) {
    enterBusyState(ic, session.command_mode,
                   PostprocessingPreeditText(session.command_mode, session.raw_prev), true,
                   session.raw_prev);
    return;
  }

  if (session.phase == Session::Phase::Inferring && !session.raw_prev) {
    return;
  }

  const bool dictating = session.phase == Session::Phase::Recording && !session.command_mode &&
                         !transcript_text.empty();
  std::string fallback = session.command_mode ? CommandingPreeditText() : RecordingPreeditText();
  if (session.phase == Session::Phase::Inferring) {
    fallback = InferringPreeditText();
  }
  updateLiveTranscript(ic, transcript_text, fallback,
                       dictating ? PreeditTarget::InlineIfSupported : PreeditTarget::Panel);
}

void VinputEngine::onStatusChanged(fcitx::dbus::Message& msg) {
  // StatusChanged is more current than any previously scheduled GetStatus.
  status_poll_gate_.Invalidate();
  std::string status;
  msg >> status;
  last_known_daemon_status_ = status;
  polled_idle_since_.reset();

  auto* ic = resolveFrontendInputContext();
  if (ic != nullptr) {
    rememberInputContext(ic);
  }
  applyDaemonStatusLocally(status);
}

void VinputEngine::sendNotification(const std::string& message, const char* icon, int timeout_ms) {
  if (message.empty()) {
    return;
  }

  const std::string title = _("Voice Input");
  auto* notifications = instance_->addonManager().addon("notifications", true);
  if (notifications != nullptr) {
    notifications->call<fcitx::INotifications::sendNotification>(
        "vinput", 0, icon, title, message, std::vector<std::string>{}, timeout_ms,
        fcitx::NotificationActionCallback{}, fcitx::NotificationClosedCallback{});
  } else {
    VLOG_WARN("vinput: {}: {}", title, message);
  }
}

void VinputEngine::notifyError(const std::string& message) {
  sendNotification(message, "dialog-error", vinput::runtime::kErrorNotificationTimeoutMs);
}

void VinputEngine::notifyInfo(const std::string& message) {
  sendNotification(message, "dialog-information", vinput::runtime::kInfoNotificationTimeoutMs);
}

void VinputEngine::dismissMenusForVoiceActivity() {
  hidePaletteMenu();
  hideResultMenu();
}

void VinputEngine::updateLiveTranscript(fcitx::InputContext* ic, const std::string& transcript,
                                        const std::string& fallback, PreeditTarget target) {
  if (ic == nullptr) {
    return;
  }
  if (transcript.empty()) {
    updateVoicePresentation(ic, fallback, {}, target);
    return;
  }
  if (target == PreeditTarget::InlineIfSupported) {
    dismissMenusForVoiceActivity();
    const std::string inline_text = vinput::frontend::TruncateUtf8TailBytes(
        ComposeLivePreedit(transcript, fallback, max_streaming_display_width_),
        kWaylandSafePreeditBytes);
    if (updateInlinePreview(ic, inline_text)) {
      clearPreviewCandidateList();
      ic->inputPanel().setPreedit({});
      ic->inputPanel().setAuxDown({});
      ic->updatePreedit();
      ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
      return;
    }
  }
  if (!config_.multilinePreview.value()) {
    updateVoicePresentation(ic,
                            ComposeLivePreedit(transcript, fallback, max_streaming_display_width_),
                            {}, PreeditTarget::Panel);
    return;
  }
  const auto lines = vinput::frontend::WrapPreviewLines(transcript, max_streaming_display_width_);
  if (lines.size() > 1) {
    updateVoicePresentation(ic, fallback, {}, PreeditTarget::Panel, lines);
    return;
  }
  updateVoicePresentation(ic, lines.empty() ? fallback : lines.front(), {}, PreeditTarget::Panel);
}

bool VinputEngine::canPreviewInline(fcitx::InputContext* context) const {
  const auto flags = context->capabilityFlags();
  return config_.inlinePreview.value() && current_focused_ic_ == context &&
         context->isPreeditEnabled() && flags.test(fcitx::CapabilityFlag::Preedit) &&
         !flags.testAny(fcitx::CapabilityFlag::PasswordOrSensitive) &&
         !flags.test(vinput::addon::kCapabilityDisable);
}

void VinputEngine::yieldInlinePreview(fcitx::InputContext* context) {
  if (!session_ || session_->ic != context) {
    return;
  }
  auto* bound = session_->preview_context.get();
  session_->preview = InlinePreviewState::PanelOnly;
  session_->preview_context.unwatch();
  // The input method may already have replaced our provisional text.
  if (bound != nullptr && HasPreviewFormat(bound->inputPanel().clientPreedit())) {
    bound->inputPanel().setClientPreedit({});
    bound->updatePreedit();
  }
}

bool VinputEngine::updateInlinePreview(fcitx::InputContext* ic, const std::string& text) {
  if (!session_ || session_->preview == InlinePreviewState::PanelOnly) {
    return false;
  }
  auto& panel = ic->inputPanel();
  const bool ready = session_->preview == InlinePreviewState::Ready;
  const bool available =
      ready ? panel.clientPreedit().empty()
            : session_->preview_context.get() == ic && HasPreviewFormat(panel.clientPreedit());
  if (!available || !canPreviewInline(ic) || session_->ic != ic) {
    yieldInlinePreview(session_->ic);
    return false;
  }
  if (ready) {
    session_->preview_context = ic->watch();
    session_->preview = InlinePreviewState::Active;
  }

  // Losing focus must not commit a provisional hypothesis.
  fcitx::Text preview;
  preview.append(text, {fcitx::TextFormatFlag::Underline, fcitx::TextFormatFlag::DontCommit});
  preview.setCursor(static_cast<int>(text.size()));
  panel.setClientPreedit(preview);
  return true;
}

void VinputEngine::clearPreviewCandidateList(fcitx::InputContext* ic) {
  auto* owner = preview_list_ic_.get();
  if (owner == nullptr || (ic != nullptr && owner != ic)) {
    return;
  }
  const auto owned = preview_list_.lock();
  if (owned && owner->inputPanel().candidateList() == owned) {
    owner->inputPanel().setCandidateList({});
    owner->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
  }
  preview_list_.reset();
  preview_list_ic_.unwatch();
}

void VinputEngine::updateVoicePresentation(fcitx::InputContext* ic, const std::string& preedit_text,
                                           const std::string& aux_down_text, PreeditTarget target,
                                           const std::vector<std::string>& preview_lines) {
  if (ic == nullptr) {
    return;
  }
  dismissMenusForVoiceActivity();
  if (target == PreeditTarget::Panel && session_ &&
      session_->preview == InlinePreviewState::Active) {
    yieldInlinePreview(ic);
  }
  fcitx::Text preedit;
  const bool use_inline = target != PreeditTarget::Panel && updateInlinePreview(ic, preedit_text);
  if (!use_inline) {
    preedit.append(preedit_text);
  }
  fcitx::Text aux_down;
  aux_down.append(aux_down_text);
  ic->inputPanel().setPreedit(preedit);
  ic->inputPanel().setAuxDown(aux_down);
  if (!use_inline && !preview_lines.empty()) {
    if (auto* old_ic = preview_list_ic_.get(); old_ic != nullptr && old_ic != ic) {
      clearPreviewCandidateList(old_ic);
    }
    // Use one DisplayOnlyCandidateWord per line for Fcitx5 5.0.5 compatibility
    // (Text::splitByLine was added in 5.0.6).
    auto list = std::make_unique<fcitx::DisplayOnlyCandidateList>();
    list->setLayoutHint(fcitx::CandidateLayoutHint::Vertical);
    list->setCursorIndex(-1);
    list->setContent(preview_lines);
    ic->inputPanel().setCandidateList(std::move(list));
    preview_list_ = ic->inputPanel().candidateList();
    preview_list_ic_ = ic->watch();
  } else {
    clearPreviewCandidateList();
  }
  ic->updatePreedit();
  ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
}

void VinputEngine::clearVoicePresentation(fcitx::InputContext* ic) {
  updateVoicePresentation(ic, {});
}
