#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdlib.h>
#include <string>
#include <system_error>
#include <unistd.h>
#include <variant>
#include <vector>

#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"
#include "common/frontend/palette_core.h"
#include "common/frontend/palette_session.h"
#include "common/frontend/preedit_format.h"
#include "common/frontend/tap_hold.h"
#include "common/scene/postprocess_scene.h"

namespace {

using std::chrono::milliseconds;
using vinput::frontend::AppendCodepointUtf8;
using vinput::frontend::ComposeLivePreedit;
using vinput::frontend::EvaluateTapHoldTiming;
using vinput::frontend::LimitPreviewText;
using vinput::frontend::PaletteBackendOps;
using vinput::frontend::PaletteContinueQuery;
using vinput::frontend::PaletteKind;
using vinput::frontend::PaletteSession;
using vinput::frontend::PopLastUtf8Char;
using vinput::frontend::ResolveLocalAsrProviderId;
using vinput::frontend::StatusPreeditText;
using vinput::frontend::TapHoldAction;
using vinput::frontend::TriggerMode;
using vinput::frontend::TruncateUtf8TailBytes;
using vinput::frontend::WrapPreviewLines;

void Expect(bool cond, const char* msg) {
  if (!cond) {
    std::cerr << "FAIL: " << msg << "\n";
    std::exit(1);
  }
}

void TestTapHold() {
  Expect(EvaluateTapHoldTiming(TriggerMode::Hold, milliseconds(50)) == TapHoldAction::HoldStop,
         "Hold mode always stops on release");
  Expect(EvaluateTapHoldTiming(TriggerMode::Tap, milliseconds(500)) == TapHoldAction::TapToggle,
         "Tap mode always toggles on release");
  Expect(EvaluateTapHoldTiming(TriggerMode::Both, milliseconds(100)) == TapHoldAction::BothTapLock,
         "Both mode locks on short tap");
  Expect(EvaluateTapHoldTiming(TriggerMode::Both, milliseconds(200)) == TapHoldAction::HoldStop,
         "Both mode stops at threshold");
}

void TestPaletteUtils() {
  CoreConfig cfg;
  Expect(ResolveLocalAsrProviderId(cfg) == "sherpa-onnx",
         "Empty providers falls back to sherpa-onnx");

  LocalAsrProvider custom;
  custom.id = "my-local-asr";
  cfg.asr.providers.emplace_back(custom);
  Expect(ResolveLocalAsrProviderId(cfg) == "my-local-asr",
         "Custom local ASR provider ID must be preserved");

  LocalAsrProvider second;
  second.id = "sherpa-onnx";
  cfg.asr.providers.emplace_back(second);
  cfg.asr.activeProvider = "sherpa-onnx";
  Expect(ResolveLocalAsrProviderId(cfg) == "sherpa-onnx",
         "Active local ASR provider ID takes precedence over first local provider");

  std::string text = "ab中";
  PopLastUtf8Char(&text);
  Expect(text == "ab", "PopLastUtf8Char removes full multi-byte UTF-8 char");
  PopLastUtf8Char(&text);
  Expect(text == "a", "PopLastUtf8Char removes ASCII char");
}

void TestPreeditFormatting() {
  Expect(std::string(StatusPreeditText(vinput::dbus::Status::Idle, false)).empty(),
         "Idle preedit text is empty");
  Expect(!std::string(StatusPreeditText(vinput::dbus::Status::Recording, false)).empty(),
         "Recording preedit text is non-empty");
  Expect(ComposeLivePreedit("", "fallback", 10) == "fallback",
         "Empty transcript uses fallback text");

  const std::string cjk = "这是一段非常长的中文实时识别预览文本用于验证按视觉列宽折叠";
  const std::string folded = LimitPreviewText(cjk, 20);
  Expect(folded.find("...") != std::string::npos, "Long CJK text is folded with ellipsis");
  Expect(folded.size() < cjk.size(), "Folded text is shorter than original");

  // WrapPreviewLines keeps every line without a hard line-count cap.
  Expect(WrapPreviewLines("", 20).empty(), "Empty text wraps to empty lines");
  const auto unwrapped = WrapPreviewLines(cjk, 0);
  Expect(unwrapped.size() == 1 && unwrapped.front() == cjk, "Zero width disables wrapping");

  const auto explicit_lf = WrapPreviewLines("hello\nworld", 60);
  Expect(explicit_lf.size() == 2 && explicit_lf[0] == "hello" && explicit_lf[1] == "world",
         "Explicit newline forces line break even within width");
  const auto blank_lf = WrapPreviewLines("a\n\nb", 60);
  Expect(blank_lf.size() == 3 && blank_lf[0] == "a" && blank_lf[1].empty() && blank_lf[2] == "b",
         "Consecutive newlines preserve empty line");
  const auto zero_lf = WrapPreviewLines("x\ny", 0);
  Expect(zero_lf.size() == 2 && zero_lf[0] == "x" && zero_lf[1] == "y",
         "Zero width still splits explicit newlines");

  const std::string hard_sample = "你好，1234567890abcde";
  const auto hard_wrapped = WrapPreviewLines(hard_sample, 10);
  Expect(hard_wrapped.size() == 3 && hard_wrapped[0] == "你好，1234" &&
             hard_wrapped[1] == "567890abcd" && hard_wrapped[2] == "e",
         "Hard wrap fills full visual width without stopping early at punctuation");

  const std::string mixed = "你好世界，这是一个很长的测试！And some ASCII words to wrap around.";
  const auto wrapped = WrapPreviewLines(mixed, 20);
  Expect(wrapped.size() >= 3, "Long mixed text wraps across multiple lines");
  std::string joined;
  for (const auto& line : wrapped) {
    joined.append(line);
  }
  Expect(joined == mixed, "Wrapped lines preserve every character in order");

  // TruncateUtf8TailBytes stays within byte cap and never splits a UTF-8 codepoint.
  Expect(TruncateUtf8TailBytes("short", 10) == "short", "Short text stays unchanged");
  Expect(TruncateUtf8TailBytes("你好世界", 2) == "..", "Tiny cap truncates ellipsis safely");
  std::string huge;
  while (huge.size() < 200) {
    huge.append("你好world ");
  }
  const std::string capped = TruncateUtf8TailBytes(huge, 50);
  Expect(capped.size() <= 50, "Truncated output respects byte limit");
  Expect(capped.starts_with("..."), "Truncated output starts with ellipsis");
  Expect((static_cast<unsigned char>(capped[3]) & 0xC0U) != 0x80U,
         "Truncated tail starts on a UTF-8 codepoint boundary");
}

class ScopedTempXdgEnv {
public:
  ScopedTempXdgEnv() {
    dir_ = std::filesystem::temp_directory_path() /
           ("vinput-test-frontend-" + std::to_string(static_cast<long>(getpid())));
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
    std::filesystem::create_directories(dir_ / "config", ec);
    std::filesystem::create_directories(dir_ / "cache", ec);
    SaveAndSet("XDG_CONFIG_HOME", (dir_ / "config").string(), &old_config_);
    SaveAndSet("XDG_CACHE_HOME", (dir_ / "cache").string(), &old_cache_);
  }

  ~ScopedTempXdgEnv() {
    Restore("XDG_CONFIG_HOME", old_config_);
    Restore("XDG_CACHE_HOME", old_cache_);
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  ScopedTempXdgEnv(const ScopedTempXdgEnv&) = delete;
  ScopedTempXdgEnv& operator=(const ScopedTempXdgEnv&) = delete;
  ScopedTempXdgEnv(ScopedTempXdgEnv&&) = delete;
  ScopedTempXdgEnv& operator=(ScopedTempXdgEnv&&) = delete;

private:
  static void SaveAndSet(const char* name, const std::string& value,
                         std::optional<std::string>* backup) {
    if (const char* prev = std::getenv(name); prev != nullptr) {
      *backup = std::string(prev);
    }
    setenv(name, value.c_str(), 1);
  }

  static void Restore(const char* name, const std::optional<std::string>& backup) {
    if (backup.has_value()) {
      setenv(name, backup->c_str(), 1);
    } else {
      unsetenv(name);
    }
  }

  std::filesystem::path dir_;
  std::optional<std::string> old_config_;
  std::optional<std::string> old_cache_;
};

void TestPaletteSession() {
  const ScopedTempXdgEnv xdg_guard;
  PaletteSession session;
  session.Reload(nullptr);
  Expect(session.VisibleCount() == 4, "Default empty query lists 4 top-level palette commands");

  CoreConfig cfg;
  vinput::scene::Definition s1;
  s1.id = "raw";
  s1.label = "Raw";
  vinput::scene::Definition s2;
  s2.id = "translate";
  s2.label = "Translate";
  cfg.scenes.definitions = {s1, s2};
  cfg.scenes.activeScene = "translate";

  ClientSpec trig;
  trig.id = "trigger.demo";
  cfg.triggers.push_back(trig);
  const std::vector<vinput::dbus::ClientStatus> statuses = {
      {.id = "trigger.demo", .running = true, .pid = 4242},
  };

  session.ReloadFromConfig(cfg, &statuses);
  Expect(session.VisibleCount() == 4, "ReloadFromConfig starts with 4 commands");
  const auto outcome = session.ExecuteVisible(0, PaletteBackendOps{});
  Expect(std::holds_alternative<PaletteContinueQuery>(outcome),
         "Executing command entry returns PaletteContinueQuery");

  session.SetQuery("/scene ");
  Expect(session.VisibleCount() == 2, "/scene query lists configured scenes");
  Expect(session.ActiveVisibleIndex() == 1, "Active scene index is highlighted");
  Expect(session.FindVisibleIndex(PaletteKind::Scene, "translate") == 1,
         "FindVisibleIndex locates scene by identity");
  Expect(!session.MenuTitle().empty(), "MenuTitle returns non-empty title");

  session.SetQuery("/proc ");
  Expect(session.VisibleCount() == 1, "/proc query lists configured client");
  const auto* proc_item = session.VisibleItem(0);
  Expect(proc_item != nullptr && proc_item->active, "Cached running status marks process active");

  std::string utf8;
  AppendCodepointUtf8(U'A', &utf8);
  AppendCodepointUtf8(0x4E2DU, &utf8);
  Expect(utf8 == "A\xE4\xB8\xAD", "AppendCodepointUtf8 encodes ASCII and CJK");

  session.Clear();
  Expect(session.VisibleCount() == 0 && session.Query().empty(), "Clear resets query and items");
}

} // namespace

int main() {
  TestTapHold();
  TestPaletteUtils();
  TestPreeditFormatting();
  TestPaletteSession();
  std::cout << "test_frontend_core passed\n";
  return 0;
}
