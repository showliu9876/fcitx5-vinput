#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <fcitx-config/configuration.h>
#include <fcitx-config/rawconfig.h>
#include <fcitx-utils/capabilityflags.h>
#include <fcitx-utils/dbus/bus.h>
#include <fcitx-utils/dbus/message.h>
#include <fcitx-utils/event.h>
#include <fcitx-utils/eventdispatcher.h>
#include <fcitx-utils/handlertable.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/keysymgen.h>
#include <fcitx-utils/trackableobject.h>
#include <fcitx/addonfactory.h>
#include <fcitx/addoninstance.h>
#include <fcitx/addonmanager.h>
#include <fcitx/candidatelist.h>
#include <fcitx/event.h>
#include <fcitx/instance.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/dbus/dbus_interface.h"
#include "common/frontend/palette_session.h"
#include "common/frontend/tap_hold.h"
#include "common/scene/postprocess_scene.h"

#include "config/vinput_config.h"
#include "dbus/status_poll_gate.h"

namespace vinput::addon {
class AsyncContextWriter;

#if VINPUT_FCITX5_CORE_HAVE_CAPABILITY_DISABLE
inline constexpr auto kCapabilityDisable = fcitx::CapabilityFlag::Disable;
#else
// Upstream Fcitx5 5.0.20+ (and backports such as openKylin 5.0.18) assign bit 40 to Disable.
// On older headers (Debian 11 / Kylin V10 SP1 5.0.5), bit 40 is unused, so checking it avoids
// false positives there while preserving runtime protection on newer or backported runtimes.
inline constexpr auto kCapabilityDisable = static_cast<fcitx::CapabilityFlag>(1ULL << 40);
#endif
} // namespace vinput::addon

class VinputEngine : public fcitx::AddonInstance {
public:
  VinputEngine(fcitx::Instance* instance);
  ~VinputEngine() override;

  VinputEngine(const VinputEngine&) = delete;
  VinputEngine& operator=(const VinputEngine&) = delete;
  VinputEngine(VinputEngine&&) = delete;
  VinputEngine& operator=(VinputEngine&&) = delete;

  void selectPaletteItem(std::size_t index, fcitx::InputContext* ic);
  void selectResultCandidate(std::size_t index, fcitx::InputContext* ic);

  void reloadConfig() override;
  void save() override;
  const fcitx::Configuration* getConfig() const override;
  void setConfig(const fcitx::RawConfig& config) override;
  void handleKeyEvent(fcitx::Event& event);

  [[nodiscard]] bool isRecordingActive() const;
  [[nodiscard]] bool isPendingStart() const;
  [[nodiscard]] std::weak_ptr<bool> lifetimeToken() const { return lifetime_token_; }
  [[nodiscard]] static int matchKeyListIndex(const fcitx::Key& event_key,
                                             const fcitx::KeyList& list, bool is_release);

  static constexpr auto kTapMaxHoldDuration = vinput::frontend::kTapMaxHoldDuration;

  using TapHoldAction = vinput::frontend::TapHoldAction;

  [[nodiscard]] static constexpr TapHoldAction
  EvaluateTapHoldTiming(TriggerMode mode, std::chrono::steady_clock::duration duration) noexcept {
    vinput::frontend::TriggerMode mapped = vinput::frontend::TriggerMode::Both;
    switch (mode) {
    case TriggerMode::Tap:
      mapped = vinput::frontend::TriggerMode::Tap;
      break;
    case TriggerMode::Hold:
      mapped = vinput::frontend::TriggerMode::Hold;
      break;
    case TriggerMode::Both:
      mapped = vinput::frontend::TriggerMode::Both;
      break;
    }
    return vinput::frontend::EvaluateTapHoldTiming(mapped, duration);
  }

  void handleRecognitionPartial(const std::string& transcript_text);
  void handleRecognitionResultPayload(const std::string& payload_text);
  void onInputContextFocusIn(fcitx::InputContext* ic);
  void onInputContextFocusOut(fcitx::InputContext* ic);
  void enterRecordingStateForTest(fcitx::InputContext* ic, const fcitx::Key& trigger = fcitx::Key(),
                                  bool command_mode = false) {
    enterRecordingState(ic, trigger, command_mode);
  }
  void enterInferenceWithRawPreviewForTest(fcitx::InputContext* context) {
    enterBusyState(context, false, "Inferring", false, true);
  }
  void finishFrontendSessionForTest(fcitx::InputContext* ic = nullptr) {
    finishFrontendSession(ic);
  }

private:
  void applySettings();
  void reloadSceneConfig();
  [[nodiscard]] vinput::frontend::PaletteBackendOps makePaletteBackendOps();
  void showPaletteMenu(fcitx::InputContext* ic, const std::string& initial_query = {});
  void hidePaletteMenu();
  void resetPaletteMenuState();
  bool handlePaletteMenuKeyEvent(fcitx::KeyEvent& keyEvent);
  void toggleCommandPalette(fcitx::InputContext* ic);
  void reloadPaletteItems();
  void rebuildPaletteMenu(fcitx::InputContext* ic);
  void requestPaletteStateRefresh(fcitx::InputContext* ic);
  void showResultMenu(fcitx::InputContext* ic, const vinput::result::Payload& payload);
  void hideResultMenu();
  void resetResultMenuState();
  bool handleResultMenuKeyEvent(fcitx::KeyEvent& keyEvent);
  void cancelPendingStop();
  void cancelPendingStart();
  void scheduleStopRecording();
  void finishStopRecording();
  void setupDBusWatcher();
  bool callStartRecording();
  bool callStartCommandRecording(const std::string& selected_text);
  // Shared StartRecording/StartCommandRecording flow. Callers own the
  // command_selected_text_ pre-state; selected_text is appended to the D-Bus
  // message only when non-null. The rejected method is logged from `method`.
  bool beginRecordingCall(const char* method, const std::string* selected_text);
  // Daemon rejected a recording start: drop the frontend session and surface
  // the failure preedit, degrading to DaemonUnavailablePreeditText when the
  // reply is not a usable message.
  void handleRecordingStartRejected(fcitx::dbus::Message& reply, std::string_view log_label);
  bool callStopRecording(const std::string& scene_id);
  void callCancelOperation(bool commit_raw_text);
  bool callReloadAsrBackend(std::string* error = nullptr);
  bool callStartClient(const std::string& client_id, std::string* error = nullptr);
  bool callStopClient(const std::string& client_id, std::string* error = nullptr);
  bool callGetClientStatuses(std::vector<vinput::dbus::ClientStatus>* statuses) const;
  bool callSyncRpc(const char* member, const std::string& fallback_error, std::string* error,
                   const std::string* arg = nullptr);
  void onRecognitionResult(fcitx::dbus::Message& msg);
  void recordAsrCandidateContext(fcitx::InputContext* ic, const vinput::result::Payload& payload,
                                 bool is_command, const std::string& command_selected_text);
  void commitResultText(fcitx::InputContext* ic, const vinput::result::Payload& payload,
                        bool commit_from_llm);
  void restoreRecordingPreedit();
  void onRecognitionPartial(fcitx::dbus::Message& msg);
  void handleInjectedRecognitionPartial(fcitx::InputContext* ic,
                                        const std::string& transcript_text);
  void onStatusChanged(fcitx::dbus::Message& msg);
  void sendNotification(const std::string& message, const char* icon, int timeout_ms);
  void notifyError(const std::string& message);
  void notifyInfo(const std::string& message);
  std::string queryDaemonStatus() const;
  bool daemonSyncAllowed() const;
  void noteDaemonSyncFailure() const;
  void clearDaemonSyncFailure() const;
  void applyDaemonStatusLocally(const std::string& status,
                                fcitx::InputContext* fallback_ic = nullptr,
                                bool prefer_command_mode = false);
  void applyDaemonStatusTransition(fcitx::InputContext* ic, vinput::dbus::Status status,
                                   bool command_mode);
  bool resolveSessionRawPrev() const;
  bool shouldDelayPolledIdleStatus(const std::string& status);
  void handleDaemonStatusReply(fcitx::dbus::Message& reply);
  struct Session;
  void ensureStatusSync();
  Session& ensureFrontendSession(fcitx::InputContext* context);
  void stopStatusSyncIfIdle();
  void enterPendingStartState(fcitx::InputContext* ic, const fcitx::Key& trigger,
                              bool command_mode);
  void enterRecordingState(fcitx::InputContext* ic, const fcitx::Key& trigger, bool command_mode);
  void enterBusyState(fcitx::InputContext* ic, bool command_mode, const std::string& preedit_text,
                      bool postprocessing = false, std::optional<bool> raw_prev = std::nullopt);
  void finishFrontendSession(fcitx::InputContext* fallback_ic = nullptr);
  void syncFrontendWithDaemonStatus();
  void rememberInputContext(fcitx::InputContext* ic);
  fcitx::InputContext*
  resolveFrontendInputContext(fcitx::InputContext* fallback_ic = nullptr) const;
  void dismissMenusForVoiceActivity();
  enum class PreeditTarget : std::uint8_t { Panel, InlineIfSupported };

  void updateLiveTranscript(fcitx::InputContext* ic, const std::string& transcript,
                            const std::string& fallback,
                            PreeditTarget target = PreeditTarget::Panel);
  void updatePostprocessingPreview(fcitx::InputContext* ic, bool command_mode,
                                   const std::string& preedit_text,
                                   const std::string& transcript_text);
  void updateVoicePresentation(fcitx::InputContext* ic, const std::string& preedit_text,
                               const std::string& aux_down_text = {},
                               PreeditTarget target = PreeditTarget::Panel,
                               const std::vector<std::string>& preview_lines = {});
  void yieldInlinePreview(fcitx::InputContext* context);
  bool canPreviewInline(fcitx::InputContext* context) const;
  bool updateInlinePreview(fcitx::InputContext* ic, const std::string& text);
  void clearPreviewCandidateList(fcitx::InputContext* ic = nullptr);
  void clearVoicePresentation(fcitx::InputContext* ic);
  void appendContextEntry(const std::string& text, const char* source, fcitx::InputContext* ic);
  void flushContextBuffer();
  void accumulateContextBuffer(const std::string& text, fcitx::InputContext* ic);
  void suppressNextCommitContext(const std::string& text);
  void onCommitString(const std::string& text, fcitx::InputContext* ic);
  void registerEventHandlers();
  void connectDBus();
  void onInputContextCreated(fcitx::InputContext* ic);
  void onInputContextDestroyed(fcitx::InputContext* ic);

  fcitx::Instance* instance_;
  fcitx::EventDispatcher event_dispatcher_;
  std::vector<std::unique_ptr<fcitx::HandlerTableEntry<fcitx::EventHandler>>> eventHandlers_;
  fcitx::dbus::Bus* bus_ = nullptr;
  std::unique_ptr<fcitx::dbus::Slot> result_slot_;
  std::unique_ptr<fcitx::dbus::Slot> partial_slot_;
  std::unique_ptr<fcitx::dbus::Slot> status_slot_;
  std::unique_ptr<fcitx::dbus::Slot> pending_start_call_slot_;
  std::unique_ptr<fcitx::dbus::Slot> pending_stop_call_slot_;
  std::unique_ptr<fcitx::dbus::Slot> pending_status_call_slot_;
  vinput::addon::StatusPollGate status_poll_gate_;
  enum class InlinePreviewState : std::uint8_t { Ready, Active, PanelOnly };

  struct Session {
    Session() = default;

    enum class Phase : std::uint8_t { PendingStart, Recording, Inferring, Postprocessing };
    Phase phase = Phase::PendingStart;
    fcitx::InputContext* ic = nullptr;
    fcitx::Key trigger;
    std::chrono::steady_clock::time_point press_time;
    bool command_mode = false;
    bool trigger_released = false;
    bool raw_prev = true;
    std::string transcript_text;
    bool stop_on_release = false;
    InlinePreviewState preview = InlinePreviewState::Ready;
    fcitx::TrackableObjectReference<fcitx::InputContext> preview_context;
  };
  std::optional<Session> session_;
  fcitx::InputContext* status_ic_ = nullptr;
  fcitx::InputContext* current_focused_ic_ = nullptr;
  fcitx::InputContext* last_active_ic_ = nullptr;
  fcitx::InputContext* palette_menu_ic_ = nullptr;
  fcitx::InputContext* result_menu_ic_ = nullptr;
  fcitx::TrackableObjectReference<fcitx::InputContext> preview_list_ic_;
  std::weak_ptr<fcitx::CandidateList> preview_list_;
  fcitx::KeyList trigger_keys_{fcitx::Key(FcitxKey_Alt_R)};
  fcitx::KeyList command_keys_{fcitx::Key(FcitxKey_Control_R)};
  fcitx::KeyList menu_keys_{fcitx::Key(FcitxKey_Shift_R)};

  enum class HotkeyRole : std::uint8_t { None, Menu, Trigger, Command };
  struct HotkeyMatch {
    HotkeyRole role = HotkeyRole::None;
    fcitx::Key matched_key;
    bool is_command = false;
  };
  std::optional<fcitx::KeySym> held_key_sym_;
  HotkeyRole held_role_ = HotkeyRole::None;
  bool chord_interrupted_ = false;
  std::chrono::steady_clock::time_point held_press_time_;

  [[nodiscard]] bool handlePostprocessingKeyEvent(fcitx::KeyEvent& keyEvent);
  [[nodiscard]] bool handleMenuNavigationKeyEvent(fcitx::KeyEvent& keyEvent);
  [[nodiscard]] HotkeyMatch classifyHotkey(const fcitx::Key& event_key, bool is_release) const;
  void handleNonHotkeyKeyEvent(fcitx::KeyEvent& keyEvent);
  bool handleActiveSessionHotkeyDown(const fcitx::Key& matched_key);
  void handleHotkeyDown(fcitx::KeyEvent& keyEvent, fcitx::InputContext* ic,
                        const HotkeyMatch& match);
  void handleTapReleaseMode(fcitx::InputContext* ic, const HotkeyMatch& match,
                            std::chrono::steady_clock::time_point now);
  void handleTriggerReleaseMode(fcitx::InputContext* ic, const HotkeyMatch& match,
                                std::chrono::steady_clock::duration duration,
                                std::chrono::steady_clock::time_point now);
  void handleActiveHeldHotkeyRelease(fcitx::InputContext* ic, const HotkeyMatch& match,
                                     HotkeyRole active_role);
  void handleHotkeyUp(fcitx::KeyEvent& keyEvent, fcitx::InputContext* ic, const HotkeyMatch& match);

  bool handleDaemonRecordingPrecondition(fcitx::InputContext* ic, const fcitx::Key& trigger,
                                         bool is_command);
  bool validateCommandModePrerequisites(fcitx::InputContext* ic);
  void handleRecordingStartFailure(fcitx::InputContext* ic, bool is_command);
  void dispatchRecordingStart(fcitx::InputContext* ic, const fcitx::Key& trigger, bool is_command,
                              const std::string& selected_text);
  void startVoiceRecording(fcitx::InputContext* ic, const fcitx::Key& trigger, bool is_command);

  fcitx::KeyList page_prev_keys_{
      fcitx::Key(FcitxKey_Page_Up),
      fcitx::Key(FcitxKey_KP_Page_Up),
  };
  fcitx::KeyList page_next_keys_{
      fcitx::Key(FcitxKey_Page_Down),
      fcitx::Key(FcitxKey_KP_Page_Down),
  };
  bool palette_menu_visible_ = false;
  bool result_menu_visible_ = false;
  std::string active_scene_id_;
  vinput::scene::Config scene_config_;
  vinput::frontend::PaletteSession palette_session_;
  std::optional<std::string> pending_suppressed_commit_text_;
  std::string command_selected_text_;
  std::string context_buffer_text_;
  fcitx::InputContext* context_buffer_ic_ = nullptr;
  std::unique_ptr<fcitx::EventSourceTime> context_flush_timer_;
  int max_context_lines_ = 0;
  std::vector<vinput::result::Candidate> result_candidates_;
  std::chrono::steady_clock::time_point last_trigger_time_;
  mutable std::chrono::steady_clock::time_point daemon_sync_blocked_until_;
  mutable std::string last_known_daemon_status_;
  std::optional<std::chrono::steady_clock::time_point> polled_idle_since_;
  std::optional<fcitx::Key> pending_postprocessing_release_;
  vinput::dbus::AsrBackendState cached_asr_backend_state_;
  bool has_cached_asr_backend_state_ = false;
  std::atomic<uint64_t> asr_state_refresh_seq_{0};
  std::shared_ptr<bool> lifetime_token_ = std::make_shared<bool>(true);
  std::unique_ptr<fcitx::EventSourceTime> pending_stop_event_;
  std::unique_ptr<fcitx::EventSourceTime> pending_start_event_;
  fcitx::Key pending_start_trigger_;
  fcitx::TrackableObjectReference<fcitx::InputContext> pending_start_ic_;
  std::unique_ptr<fcitx::EventSourceTime> status_sync_event_;
  VinputConfig config_;
  std::unique_ptr<vinput::addon::AsyncContextWriter> context_writer_;
  int max_streaming_display_width_{60};
  TriggerMode trigger_mode_{TriggerMode::Both};
};

class VinputEngineFactory : public fcitx::AddonFactory {
  fcitx::AddonInstance* create(fcitx::AddonManager* manager) override;
};
