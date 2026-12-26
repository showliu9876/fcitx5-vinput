#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "common/dbus/dbus_interface.h"

namespace vinput::frontend {

[[nodiscard]] const char* StatusPreeditText(vinput::dbus::Status status, bool command_mode);

[[nodiscard]] std::string LimitPreviewText(std::string_view text, int max_display_width);

[[nodiscard]] std::vector<std::string> WrapPreviewLines(std::string_view text,
                                                        int max_display_width);

[[nodiscard]] std::string TruncateUtf8TailBytes(std::string_view text, std::size_t max_bytes);

[[nodiscard]] std::string ComposeLivePreedit(const std::string& transcript_text,
                                             const std::string& fallback_text,
                                             int max_display_width = 0);

} // namespace vinput::frontend
