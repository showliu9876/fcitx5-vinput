#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vinput::frontend {

namespace HotkeyModifier {
inline constexpr std::uint8_t kNone = 0;
inline constexpr std::uint8_t kControl = 1U << 0;
inline constexpr std::uint8_t kAlt = 1U << 1;
inline constexpr std::uint8_t kShift = 1U << 2;
inline constexpr std::uint8_t kSuper = 1U << 3;
} // namespace HotkeyModifier

struct ParsedHotkey {
  std::uint32_t keysym = 0;
  std::uint8_t modifiers = HotkeyModifier::kNone;

  [[nodiscard]] bool operator==(const ParsedHotkey&) const = default;
};

[[nodiscard]] std::optional<ParsedHotkey> ParseHotkey(std::string_view spec);

[[nodiscard]] std::vector<ParsedHotkey> ParseHotkeyList(const std::vector<std::string>& specs);

[[nodiscard]] std::string FormatHotkey(std::uint32_t keysym, std::uint8_t modifiers);

[[nodiscard]] std::optional<std::string> NormalizeHotkeySpec(std::string_view spec);

[[nodiscard]] bool IsModifierKeysym(std::uint32_t keysym) noexcept;

} // namespace vinput::frontend
