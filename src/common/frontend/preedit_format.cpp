#include "common/frontend/preedit_format.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <unicodelib.h>
#include <unicodelib_encodings.h>
#include <vector>

#include "common/dbus/dbus_interface.h"
#include "common/i18n.h"

namespace vinput::frontend {

namespace {

struct GraphemeSpan {
  std::size_t start;
  std::size_t length;
  std::size_t width;
};

std::vector<GraphemeSpan> ExtractGraphemes(const std::u32string& u32) {
  std::vector<GraphemeSpan> spans;
  std::size_t idx = 0;
  while (idx < u32.size()) {
    const auto len = unicode::grapheme_length(u32.data() + idx, u32.size() - idx);
    const auto width = static_cast<std::size_t>(
        std::max(0, unicode::width(u32.data() + idx, len, unicode::AmbiguousWidth::Wide)));
    spans.push_back(GraphemeSpan{.start = idx, .length = len, .width = width});
    idx += len;
  }
  return spans;
}

std::string EncodeSliceUtf8(const std::u32string& u32, std::size_t pos,
                            std::size_t count = std::u32string::npos) {
  const std::u32string sub = u32.substr(pos, count);
  std::string out;
  unicode::utf8::encode(sub.data(), sub.size(), out);
  return out;
}

std::string KeepTailWithinWidth(const std::u32string& u32, const std::vector<GraphemeSpan>& spans,
                                std::size_t max_width) {
  std::size_t used = 0;
  std::size_t start_idx = spans.size();
  for (std::size_t g = spans.size(); g > 0; --g) {
    if (used + spans[g - 1].width > max_width) {
      break;
    }
    used += spans[g - 1].width;
    start_idx = g - 1;
  }
  return (start_idx < spans.size()) ? EncodeSliceUtf8(u32, spans[start_idx].start) : std::string{};
}

std::string FoldHeadAndTail(const std::u32string& u32, const std::vector<GraphemeSpan>& spans,
                            std::size_t max_width, std::size_t ellipsis_width,
                            std::string_view ellipsis) {
  const std::size_t budget = max_width - ellipsis_width;
  std::size_t head_budget = std::max<std::size_t>(6, std::min<std::size_t>(14, budget / 4));
  if (head_budget >= budget) {
    head_budget = budget / 2;
  }
  const std::size_t tail_budget = budget - head_budget;

  std::size_t head_end = 0;
  std::size_t head_w = 0;
  while (head_end < spans.size() && head_w + spans[head_end].width <= head_budget) {
    head_w += spans[head_end].width;
    ++head_end;
  }

  std::size_t tail_start = spans.size();
  std::size_t tail_w = 0;
  while (tail_start > head_end && tail_w + spans[tail_start - 1].width <= tail_budget) {
    --tail_start;
    tail_w += spans[tail_start].width;
  }

  std::string out;
  if (head_end > 0) {
    const auto& last = spans[head_end - 1];
    out.append(EncodeSliceUtf8(u32, 0, last.start + last.length));
  }
  out.append(ellipsis);
  if (tail_start < spans.size()) {
    out.append(EncodeSliceUtf8(u32, spans[tail_start].start));
  }
  return out;
}

std::size_t FindWrappedLineEnd(const std::u32string& u32, const std::vector<GraphemeSpan>& spans,
                               std::size_t line_start, std::size_t line_limit,
                               std::size_t max_width) {
  std::size_t used = 0;
  std::size_t idx = line_start;
  std::size_t last_break = line_start;
  while (idx < line_limit && (used + spans[idx].width <= max_width || idx == line_start)) {
    used += spans[idx].width;
    const char32_t cp = u32[spans[idx].start];
    if (unicode::is_white_space(cp) || unicode::is_terminal_punctuation(cp)) {
      last_break = idx + 1;
    }
    ++idx;
  }
  if (idx < line_limit && last_break > line_start) {
    return last_break;
  }
  return idx;
}

void AppendWrappedLogicalLine(const std::u32string& u32, const std::vector<GraphemeSpan>& spans,
                              std::size_t range_start, std::size_t range_end, int max_display_width,
                              std::vector<std::string>& lines) {
  if (range_start == range_end) {
    lines.emplace_back();
    return;
  }
  if (max_display_width <= 0) {
    const std::size_t cp_start = spans[range_start].start;
    const std::size_t cp_end = (range_end < spans.size()) ? spans[range_end].start : u32.size();
    lines.push_back(EncodeSliceUtf8(u32, cp_start, cp_end - cp_start));
    return;
  }

  const auto max_width = static_cast<std::size_t>(max_display_width);
  std::size_t line_start = range_start;
  while (line_start < range_end) {
    const std::size_t line_end = FindWrappedLineEnd(u32, spans, line_start, range_end, max_width);
    const std::size_t cp_start = spans[line_start].start;
    const std::size_t cp_end = (line_end < spans.size()) ? spans[line_end].start : u32.size();
    lines.push_back(EncodeSliceUtf8(u32, cp_start, cp_end - cp_start));
    line_start = line_end;
  }
}

} // namespace

const char* StatusPreeditText(vinput::dbus::Status status, bool command_mode) {
  switch (status) {
  case vinput::dbus::Status::Starting:
    return _("... Starting ...");
  case vinput::dbus::Status::Recording:
    return command_mode ? _("... Commanding ...") : _("... Recording ...");
  case vinput::dbus::Status::Stopping:
  case vinput::dbus::Status::Inferring:
    return _("... Recognizing ...");
  case vinput::dbus::Status::Postprocessing:
    return command_mode ? _("... Applying command ... (Esc: Cancel)")
                        : _("... Postprocessing ... (Enter: Use raw ASR text, Esc: Cancel)");
  case vinput::dbus::Status::Idle:
  case vinput::dbus::Status::Error:
    return "";
  }
  return "";
}

std::string LimitPreviewText(std::string_view text, int max_display_width) {
  if (max_display_width <= 0 || text.empty()) {
    return std::string(text);
  }
  const auto max_width = static_cast<std::size_t>(max_display_width);
  std::u32string u32;
  unicode::utf8::decode(text.data(), text.size(), u32);
  const auto total_width =
      static_cast<std::size_t>(std::max(0, unicode::width(u32, unicode::AmbiguousWidth::Wide)));
  if (total_width <= max_width) {
    return std::string(text);
  }

  constexpr std::string_view kEllipsis = "...";
  constexpr std::size_t kEllipsisWidth = 3;
  const auto spans = ExtractGraphemes(u32);
  if (max_width <= kEllipsisWidth + 4) {
    return KeepTailWithinWidth(u32, spans, max_width);
  }
  return FoldHeadAndTail(u32, spans, max_width, kEllipsisWidth, kEllipsis);
}

std::vector<std::string> WrapPreviewLines(std::string_view text, int max_display_width) {
  if (text.empty()) {
    return {};
  }

  std::u32string u32;
  unicode::utf8::decode(text.data(), text.size(), u32);
  const auto spans = ExtractGraphemes(u32);
  if (spans.empty()) {
    return {std::string(text)};
  }

  std::vector<std::string> lines;
  std::size_t range_start = 0;
  for (std::size_t i = 0; i < spans.size(); ++i) {
    if (u32[spans[i].start] == U'\n') {
      AppendWrappedLogicalLine(u32, spans, range_start, i, max_display_width, lines);
      range_start = i + 1;
    }
  }
  AppendWrappedLogicalLine(u32, spans, range_start, spans.size(), max_display_width, lines);
  return lines;
}

std::string TruncateUtf8TailBytes(std::string_view text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return std::string(text);
  }
  constexpr std::string_view kPrefix = "...";
  if (max_bytes <= kPrefix.size()) {
    return std::string(kPrefix.substr(0, max_bytes));
  }
  std::size_t start = text.size() - (max_bytes - kPrefix.size());
  while (start < text.size() && (static_cast<unsigned char>(text[start]) & 0xC0U) == 0x80U) {
    ++start;
  }
  std::string out(kPrefix);
  out.append(text.substr(start));
  return out;
}

std::string ComposeLivePreedit(const std::string& transcript_text, const std::string& fallback_text,
                               int max_display_width) {
  if (transcript_text.empty()) {
    return fallback_text;
  }
  return LimitPreviewText(transcript_text, max_display_width);
}

} // namespace vinput::frontend
