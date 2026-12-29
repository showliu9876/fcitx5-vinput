#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unicodelib.h>
#include <unicodelib_encodings.h>
#include <utility>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/utils/string_utils.h"

#include "daemon/asr/vad_segmentation.h"

namespace vinput::daemon::asr::sherpa {

struct Transcript {
  std::string text;
  std::vector<vinput::result::Token> tokens;
};

namespace detail {

inline std::optional<char32_t> DecodeFirstCodepoint(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  std::size_t bytes = 0;
  char32_t cp = 0;
  if (!unicode::utf8::decode_codepoint(text.data(), text.size(), bytes, cp)) {
    return std::nullopt;
  }
  return cp;
}

inline std::optional<char32_t> DecodeLastCodepoint(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  std::size_t start = text.size() - 1;
  std::size_t stepped = 0;
  while (start > 0 && stepped < 3 && (static_cast<std::uint8_t>(text[start]) & 0xC0U) == 0x80U) {
    --start;
    ++stepped;
  }
  std::size_t bytes = 0;
  char32_t cp = 0;
  if (!unicode::utf8::decode_codepoint(text.data() + start, text.size() - start, bytes, cp) ||
      bytes != text.size() - start) {
    return std::nullopt;
  }
  return cp;
}

// Space-separated scripts: cased alphabets (Latin, Cyrillic, Greek, ...),
// decimal digits (excluding CJK ideographic/circled numerals like "〇"),
// and Hangul letters. Uses primary script() rather than is_script() so
// Script::Common punctuation with Hangul Script_Extensions (e.g. "。")
// is excluded.
inline bool IsSpaceSeparatedWordChar(char32_t cp) {
  return unicode::is_cased_letter(cp) ||
         unicode::general_category(cp) == unicode::GeneralCategory::Decimal_Number ||
         (unicode::is_letter(cp) && unicode::script(cp) == unicode::Script::Hangul);
}

} // namespace detail

inline bool NeedsJoinSpace(std::string_view left, std::string_view right) {
  const auto last = detail::DecodeLastCodepoint(left);
  const auto first = detail::DecodeFirstCodepoint(right);
  return last.has_value() && first.has_value() && detail::IsSpaceSeparatedWordChar(*last) &&
         detail::IsSpaceSeparatedWordChar(*first);
}

inline void AppendSegment(Transcript& out, Transcript part) {
  if (part.text.empty()) {
    return;
  }
  const bool space = NeedsJoinSpace(out.text, part.text);
  if (part.tokens.empty() || (!out.text.empty() && out.tokens.empty())) {
    out.tokens.clear();
  } else {
    if (space) {
      part.tokens.front().text.insert(0, 1, ' ');
    }
    for (auto& token : part.tokens) {
      out.tokens.push_back(std::move(token));
    }
  }
  if (space) {
    out.text += ' ';
  }
  out.text.append(part.text);
}

// Map decoder seconds before rounding to milliseconds so that a cut between
// two samples cannot move a token to the other side of a removed silence.
inline std::optional<int64_t> TokenOffset(float seconds, const VadSegment* segment) {
  const double position = std::round(static_cast<double>(seconds) * 16000.0);
  if (!std::isfinite(position) || seconds < 0 || position > std::numeric_limits<int32_t>::max()) {
    return std::nullopt;
  }
  const auto sample = static_cast<std::size_t>(position);
  if (segment == nullptr) {
    return static_cast<int64_t>(sample / 16);
  }
  const auto source = segment->SourceSample(sample);
  if (!source.has_value()) {
    return std::nullopt;
  }
  return static_cast<int64_t>(*source / 16);
}

// Sherpa may prefix every CJK piece with a space, even when the transcript
// contains none. Consume whitespace from the transcript itself. Never guess
// boundaries when a model rewrites non-whitespace characters.
inline std::vector<vinput::result::Token> AlignTokens(std::string_view text,
                                                      std::span<const char* const> pieces,
                                                      std::span<const float> timestamps,
                                                      const VadSegment* segment = nullptr) {
  if (pieces.empty() || pieces.size() != timestamps.size()) {
    return {};
  }
  std::vector<vinput::result::Token> tokens;
  tokens.reserve(pieces.size());
  for (std::size_t i = 0; i < pieces.size(); ++i) {
    const auto piece = vinput::str::Trim(pieces[i]);
    const auto first = text.find_first_not_of(" \t\r\n\v\f");
    const auto spaces = first == std::string_view::npos ? text.size() : first;
    if (!text.substr(spaces).starts_with(piece)) {
      return {};
    }
    const auto size = spaces + piece.size();
    if (size != 0) {
      tokens.push_back({std::string(text.substr(0, size)), TokenOffset(timestamps[i], segment)});
      text.remove_prefix(size);
    }
  }
  if (tokens.empty() || !vinput::str::Trim(text).empty()) {
    return {};
  }
  // A segment's trailing whitespace can become internal after a VAD join.
  tokens.back().text.append(text);
  return tokens;
}

} // namespace vinput::daemon::asr::sherpa
