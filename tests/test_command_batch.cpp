#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/asr/model_manager.h"
#include "common/config/core_config_types.h"
#include "common/notify/notification_bridge.h"
#include "common/utils/expected.h"

#include "daemon/asr/backends/command_batch_backend.h"
#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/asr/runtime/recognition_session_manager.h"

#include "scoped_xdg_config.h"

namespace {

void ExpectTrue(bool condition, const std::string& message) {
  if (!condition) {
    std::cerr << "ExpectTrue failed: " << message << "\n";
    std::abort();
  }
}

void TestSessionBindings() {
  using vinput::daemon::asr::RecognitionSessionManager;
  using vinput::daemon::asr::SessionOpenErrorKind;
  RecognitionSessionManager manager;
  const ModelManager models;
  CoreConfig config;
  CommandAsrProvider primary_cmd;
  primary_cmd.id = "primary";
  primary_cmd.command = "/bin/true";
  CommandAsrProvider secondary_cmd = primary_cmd;
  secondary_cmd.id = "secondary";
  CommandAsrProvider broken_cmd;
  broken_cmd.id = "broken";
  broken_cmd.command = "";
  config.asr.providers = {primary_cmd, secondary_cmd, broken_cmd};
  config.asr.activeProvider = primary_cmd.id;
  std::string error;
  ExpectTrue(manager.Initialize(config, &error), "Initialize primary backend");
  const auto before = manager.GetReloadSnapshot();

  auto first = manager.SelectSession(config, secondary_cmd.id, models);
  auto second = manager.SelectSession(config, secondary_cmd.id, models);
  ExpectTrue(first.has_value() && second.has_value(), "Select matching explicit providers");
  ExpectTrue(manager.ActiveSharedBackendCount() == 0, "Explicit backend must load lazily");

  const auto open_secondary = [](const auto& selected) {
    auto opened = selected->create_session({});
    ExpectTrue(opened.has_value() && opened->session != nullptr &&
                   opened->descriptor.provider_id == "secondary",
               "Open independent session from shared selection");
  };
  std::thread concurrent([&] { open_secondary(first); });
  open_secondary(second);
  concurrent.join();
  ExpectTrue(manager.ActiveSharedBackendCount() == 1,
             "Matching explicit selections share one backend");

  {
    auto primary_sel = manager.SelectSession(config, primary_cmd.id, models);
    ExpectTrue(primary_sel.has_value(), "Select provider matching effective backend");
    auto primary_opened = primary_sel->create_session({});
    ExpectTrue(primary_opened.has_value() && primary_opened->descriptor.provider_id == "primary",
               "Reuse effective backend when signature matches");
  }

  secondary_cmd.env["VINPUT_ASR_TOKEN_TIMESTAMPS"] = "true";
  config.asr.providers = {primary_cmd, secondary_cmd, broken_cmd};
  {
    auto env_variant = manager.SelectSession(config, secondary_cmd.id, models);
    ExpectTrue(env_variant.has_value(), "Select provider with changed environment");
    auto env_opened = env_variant->create_session({});
    ExpectTrue(env_opened.has_value(), "Open session for changed environment");
    ExpectTrue(manager.ActiveSharedBackendCount() == 2,
               "New environment requires a distinct shared backend");
  }

  auto broken = manager.SelectSession(config, broken_cmd.id, models);
  ExpectTrue(broken.has_value(), "Configured empty-command provider defers failure to load");
  auto broken_opened = broken->create_session({});
  ExpectTrue(!broken_opened.has_value() &&
                 broken_opened.error().kind == SessionOpenErrorKind::BackendLoadFailed &&
                 !broken_opened.error().message.empty(),
             "Report BackendLoadFailed on broken explicit override");
  ExpectTrue(manager.ActiveSharedBackendCount() == 1,
             "Evict failed backend slot immediately so retries do not reuse it");

  auto default_opened = manager.OpenSession({});
  ExpectTrue(default_opened.has_value() && default_opened->session != nullptr &&
                 default_opened->descriptor.provider_id == "primary",
             "Keep effective backend untouched");
  const auto after = manager.GetReloadSnapshot();
  ExpectTrue(before.target_signature == after.target_signature &&
                 before.effective_signature == after.effective_signature &&
                 after.last_error.empty(),
             "Overrides must leave global reload state alone");

  first = vinput::UnexpectedError("");
  ExpectTrue(manager.ActiveSharedBackendCount() == 1,
             "Keep shared backend while another selection owns it");
  open_secondary(second);
  second = vinput::UnexpectedError("");
  ExpectTrue(manager.ActiveSharedBackendCount() == 0,
             "Release shared backend immediately when last owner exits");
}

void TestEmptyCommandRejected() {
  CommandAsrProvider provider;
  provider.id = "test-empty";
  provider.command = "";

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend == nullptr, "Empty command must fail creation");
  ExpectTrue(!error.empty(), "Error message must be populated on failure");
}

void TestNormalExecution() {
  CommandAsrProvider provider;
  provider.id = "test-batch-echo";
  provider.command = "/bin/sh";
  provider.args = {"-c", "echo 'recognized text from batch'"};
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed: " + error);

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed: " + error);

  const std::vector<int16_t> pcm = {100, 200, 300};
  ExpectTrue(session->PushAudio(pcm, &error), "PushAudio failed: " + error);
  ExpectTrue(session->Finish(&error), "Finish failed: " + error);

  const auto events = session->PollEvents();
  ExpectTrue(events.size() == 2, "Expected 2 events, got " + std::to_string(events.size()));
  ExpectTrue(events[0].kind == vinput::daemon::asr::RecognitionEventKind::FinalText,
             "First event must be FinalText");
  ExpectTrue(events[0].text == "recognized text from batch", "Text mismatch: " + events[0].text);
  ExpectTrue(events[0].tokens.empty(), "Plain text batch output must have empty tokens");
  ExpectTrue(events[1].kind == vinput::daemon::asr::RecognitionEventKind::Completed,
             "Second event must be Completed");
}

std::vector<vinput::daemon::asr::RecognitionEvent> RunBatchScript(std::string_view provider_id,
                                                                  std::string_view script,
                                                                  bool* finish_ok,
                                                                  std::string* finish_error) {
  CommandAsrProvider provider;
  provider.id = std::string(provider_id);
  provider.command = "/bin/sh";
  provider.args = {"-c", std::string(script)};
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed: " + error);
  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed: " + error);
  *finish_ok = session->Finish(finish_error);
  return session->PollEvents();
}

void TestFinalJsonWithValidTokens() {
  bool ok = false;
  std::string error;
  const auto events = RunBatchScript(
      "test-batch-final-tokens",
      R"(printf '%s\n' '{"type":"final","text":"  hello world  ","tokens":[{"text":" "},{"text":" hello","offset_ms":0},{"text":" world "},{"text":" ","offset_ms":300}]}')",
      &ok, &error);
  ExpectTrue(ok && error.empty(), "Valid final JSON must succeed: " + error);
  ExpectTrue(events.size() == 2, "Expected FinalText and Completed events");
  ExpectTrue(events[0].kind == vinput::daemon::asr::RecognitionEventKind::FinalText,
             "First event must be FinalText");
  ExpectTrue(events[0].text == "hello world", "Trimmed final text mismatch: " + events[0].text);
  ExpectTrue(events[0].tokens.size() == 2, "Edge whitespace tokens must be trimmed");
  ExpectTrue(events[0].tokens[0].text == "hello" && events[0].tokens[0].offset_ms == 0,
             "First token must keep zero offset after leading trim");
  ExpectTrue(events[0].tokens[1].text == " world" && !events[0].tokens[1].offset_ms.has_value(),
             "Second token must preserve leading space and omitted offset_ms");
}

void TestFinalJsonMalformedAndMismatchedTokensFallback() {
  bool ok = false;
  std::string error;
  const auto mismatch_events = RunBatchScript(
      "test-batch-mismatched-tokens",
      R"(printf '%s\n' '{"type":"final","text":"hello world","tokens":[{"text":"hello","offset_ms":0}]}')",
      &ok, &error);
  ExpectTrue(ok && error.empty(), "Mismatched tokens must still preserve final text");
  ExpectTrue(!mismatch_events.empty() &&
                 mismatch_events[0].kind == vinput::daemon::asr::RecognitionEventKind::FinalText &&
                 mismatch_events[0].text == "hello world" && mismatch_events[0].tokens.empty(),
             "Mismatched tokens must be dropped while preserving text");

  const auto bad_type_events = RunBatchScript(
      "test-batch-malformed-tokens",
      R"(printf '%s\n' '{"type":"final","text":"hello","tokens":"not-an-array"}')", &ok, &error);
  ExpectTrue(ok && error.empty(), "Malformed tokens field must preserve final text");
  ExpectTrue(!bad_type_events.empty() &&
                 bad_type_events[0].kind == vinput::daemon::asr::RecognitionEventKind::FinalText &&
                 bad_type_events[0].text == "hello" && bad_type_events[0].tokens.empty(),
             "Malformed tokens must be dropped while preserving text");

  const auto bad_offset_events = RunBatchScript(
      "test-batch-bad-offset",
      R"(printf '%s\n' '{"type":"final","text":"ab","tokens":[{"text":"a","offset_ms":-5},{"text":"b","offset_ms":1.5}]}')",
      &ok, &error);
  ExpectTrue(ok && error.empty(), "Invalid offset_ms must preserve final text and token slices");
  ExpectTrue(!bad_offset_events.empty() && bad_offset_events[0].tokens.size() == 2 &&
                 !bad_offset_events[0].tokens[0].offset_ms.has_value() &&
                 !bad_offset_events[0].tokens[1].offset_ms.has_value(),
             "Negative or fractional offset_ms must be omitted");
}

void TestFinalJsonEmptyTextIsError() {
  bool ok = true;
  std::string error;
  const auto events =
      RunBatchScript("test-batch-empty-final-json",
                     R"(printf '%s\n' '{"type":"final","text":"   "}')", &ok, &error);
  ExpectTrue(!ok && !error.empty(), "Empty trimmed final.text must fail");
  ExpectTrue(!events.empty() && events[0].kind == vinput::daemon::asr::RecognitionEventKind::Error,
             "Empty trimmed final.text must emit Error event");
}

void TestNonFinalJsonFallsBackToPlainText() {
  for (const std::string text :
       {R"({"type":"partial","text":"hello"})", R"({"type":"final","text":123})",
        R"({"type":"final","text":"first"} trailing text)",
        R"({"type":"final","text":"first"}{"type":"final","text":"second"})"}) {
    bool ok = false;
    std::string error;
    const auto events =
        RunBatchScript("test-batch-fallback", "printf '  %s  ' '" + text + "'", &ok, &error);
    ExpectTrue(ok && error.empty(), "Plain-text fallback must succeed: " + text);
    ExpectTrue(events.size() == 2 &&
                   events[0].kind == vinput::daemon::asr::RecognitionEventKind::FinalText &&
                   events[0].text == text && events[0].tokens.empty(),
               "Only a single valid final event may replace the original output: " + text);
  }
}

void TestStderrPipedToNotificationBridge() {
  std::vector<vinput::notify::Notification> received;
  vinput::notify::NotificationBridge bridge([&](const auto& n) { received.push_back(n); });

  CommandAsrProvider provider;
  provider.id = "test-batch-stderr";
  provider.command = "/bin/sh";
  provider.args = {
      "-c",
      "echo '{\"title\": \"Batch Warning\", \"body\": \"Token low\"}' >&2\n"
      "echo 'Verbatim batch notice' >&2\n"
      "echo 'hello batch'\n",
  };
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error, &bridge);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed: " + error);

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed: " + error);

  ExpectTrue(session->Finish(&error), "Finish failed: " + error);

  const auto events = session->PollEvents();
  ExpectTrue(!events.empty() &&
                 events[0].kind == vinput::daemon::asr::RecognitionEventKind::FinalText,
             "Must produce final text");
  ExpectTrue(events[0].text == "hello batch", "Output mismatch");

  ExpectTrue(received.size() == 2,
             "Expected 2 notifications, got " + std::to_string(received.size()));
  ExpectTrue(received[0].title == "Batch Warning", "JSON notification title mismatch");
  ExpectTrue(received[0].body == "Token low", "JSON notification body mismatch");
  ExpectTrue(received[1].title == "test-batch-stderr",
             "Plain text notification should default title to provider title/id");
  ExpectTrue(received[1].body == "Verbatim batch notice", "Plain text notification body mismatch");
}

void TestBatchStderrAllLinesDelivered() {
  std::vector<vinput::notify::Notification> received;
  vinput::notify::NotificationBridge bridge([&](const auto& n) { received.push_back(n); });

  CommandAsrProvider provider;
  provider.id = "test-batch-flood";
  provider.command = "/bin/sh";
  provider.args = {
      "-c",
      "for i in $(seq 1 25); do echo \"flood line $i\" >&2; done\n"
      "echo 'done text'\n",
  };
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error, &bridge);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed");

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed");

  ExpectTrue(session->Finish(&error), "Finish failed: " + error);
  ExpectTrue(received.size() == 25,
             "All 25 stderr lines must be delivered without artificial cap, got " +
                 std::to_string(received.size()));
}

void TestCommandFailure() {
  CommandAsrProvider provider;
  provider.id = "test-batch-fail";
  provider.command = "/bin/sh";
  provider.args = {"-c", "exit 42"};
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed");

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed");

  const bool ok = session->Finish(&error);
  ExpectTrue(!ok, "Finish must fail on exit code != 0");
  ExpectTrue(!error.empty(), "Error message must be set");

  const auto events = session->PollEvents();
  ExpectTrue(events.size() == 2, "Expected Error and Completed events");
  ExpectTrue(events[0].kind == vinput::daemon::asr::RecognitionEventKind::Error,
             "First event must be Error");
  ExpectTrue(events[1].kind == vinput::daemon::asr::RecognitionEventKind::Completed,
             "Second event must be Completed");
}

void TestCommandTimeout() {
  CommandAsrProvider provider;
  provider.id = "test-batch-timeout";
  provider.command = "/bin/sh";
  provider.args = {"-c", "sleep 5"};
  provider.timeoutMs = 100;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed");

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed");

  const bool ok = session->Finish(&error);
  ExpectTrue(!ok, "Finish must fail on timeout");
  ExpectTrue(!error.empty(), "Error message must be set");

  const auto events = session->PollEvents();
  ExpectTrue(!events.empty() && events[0].kind == vinput::daemon::asr::RecognitionEventKind::Error,
             "First event must be Error");
}

void TestEmptyOutputIsError() {
  CommandAsrProvider provider;
  provider.id = "test-batch-empty-output";
  provider.command = "/bin/sh";
  provider.args = {"-c", "true"};
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed");

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed");

  const bool ok = session->Finish(&error);
  ExpectTrue(!ok, "Finish must fail on empty output");

  const auto events = session->PollEvents();
  ExpectTrue(!events.empty() && events[0].kind == vinput::daemon::asr::RecognitionEventKind::Error,
             "First event must be Error");
}

void TestCancel() {
  CommandAsrProvider provider;
  provider.id = "test-batch-cancel";
  provider.command = "/bin/sh";
  provider.args = {"-c", "echo 'should not matter'"};
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed");

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed");

  session->Cancel();
  const auto events = session->PollEvents();
  ExpectTrue(events.size() == 1, "Expected 1 event after cancel");
  ExpectTrue(events[0].kind == vinput::daemon::asr::RecognitionEventKind::Completed,
             "Event must be Completed");

  // Unified Cancel -> Finish contract (Issue #709): a cancelled session must
  // report failure, not silently succeed as a no-op.
  ExpectTrue(!session->Finish(&error), "Finish after cancel must fail");
  ExpectTrue(!error.empty(), "Finish after cancel reports a non-empty error");
}

void TestStderrLocalizedTitleFromCache() {
  const vinput::test::ScopedXdgConfigDir xdg("vinput_test_batch_i18n");
  vinput::test::ScopedXdgConfigDir::WriteLocalI18n(
      R"({"test-batch-localized.title":"Localized Batch ASR"})");

  std::vector<vinput::notify::Notification> received;
  vinput::notify::NotificationBridge bridge([&](const auto& n) { received.push_back(n); });

  CommandAsrProvider provider;
  provider.id = "test-batch-localized";
  provider.command = "/bin/sh";
  provider.args = {"-c", "echo 'plain batch notice' >&2; echo 'ok'"};
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error, &bridge);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed");
  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed");
  ExpectTrue(session->Finish(&error), "Finish failed");
  ExpectTrue(received.size() == 1 && received[0].title == "Localized Batch ASR",
             "Batch stderr notification must use localized provider title");
}

} // namespace

int main() {
  std::cout << "Running command batch tests...\n";
  TestSessionBindings();
  TestEmptyCommandRejected();
  TestNormalExecution();
  TestFinalJsonWithValidTokens();
  TestFinalJsonMalformedAndMismatchedTokensFallback();
  TestFinalJsonEmptyTextIsError();
  TestNonFinalJsonFallsBackToPlainText();
  TestStderrPipedToNotificationBridge();
  TestBatchStderrAllLinesDelivered();
  TestCommandFailure();
  TestCommandTimeout();
  TestEmptyOutputIsError();
  TestCancel();
  TestStderrLocalizedTitleFromCache();
  std::cout << "All command batch tests passed successfully!\n";
  return 0;
}
