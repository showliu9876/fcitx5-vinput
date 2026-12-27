#pragma once

#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace vinput::frontend {

enum class TriggerMode : std::uint8_t {
  Tap = 0,
  Hold = 1,
  Both = 2,
};

enum class TapHoldAction : std::uint8_t {
  HoldStop,
  TapToggle,
  BothTapLock,
};

inline constexpr auto kTapMaxHoldDuration = std::chrono::milliseconds(200);

[[nodiscard]] constexpr std::string_view TriggerModeToString(TriggerMode mode) noexcept {
  switch (mode) {
  case TriggerMode::Tap:
    return "tap";
  case TriggerMode::Hold:
    return "hold";
  case TriggerMode::Both:
    return "both";
  }
  return "both";
}

[[nodiscard]] inline TriggerMode ParseTriggerMode(std::string_view value) noexcept {
  auto eq_ci = [](std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
      return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(a[i])) != b[i]) {
        return false;
      }
    }
    return true;
  };
  if (eq_ci(value, "tap")) {
    return TriggerMode::Tap;
  }
  if (eq_ci(value, "hold")) {
    return TriggerMode::Hold;
  }
  return TriggerMode::Both;
}

[[nodiscard]] constexpr TapHoldAction
EvaluateTapHoldTiming(TriggerMode mode, std::chrono::steady_clock::duration held) noexcept {
  switch (mode) {
  case TriggerMode::Hold:
    return TapHoldAction::HoldStop;
  case TriggerMode::Tap:
    return TapHoldAction::TapToggle;
  case TriggerMode::Both:
    return (held < kTapMaxHoldDuration) ? TapHoldAction::BothTapLock : TapHoldAction::HoldStop;
  }
  return TapHoldAction::HoldStop;
}

} // namespace vinput::frontend
