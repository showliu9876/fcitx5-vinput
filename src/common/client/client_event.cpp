#include "common/client/client_event.h"

#include <cstdint>
#include <glaze/core/common.hpp>
#include <glaze/core/meta.hpp>
#include <glaze/json/write.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/utils/string_utils.h"

namespace vinput::client {

namespace {

// Glaze escapes \b \t \n \f \r \" \\ and deliberately writes NUL bytes for any
// other control character below 0x20, which would invalidate the whole JSONL
// line for every receiver. Strip those un-escapable bytes at the boundary.
std::string SanitizeText(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    const auto byte = static_cast<std::uint8_t>(c);
    const bool glaze_escapable = c == '\b' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
    if (byte < 0x20 && !glaze_escapable) {
      continue;
    }
    out.push_back(c);
  }
  return out;
}

struct StatusWire {
  std::string type = "status";
  std::string status;
  bool ime = true;
};

struct PartialWire {
  std::string type = "partial";
  std::string text;
  bool ime = true;
};

using Tokens = std::vector<vinput::result::Token>;

bool ConsumeToken(std::string_view& remaining, std::string_view piece) {
  if (piece.empty() || !remaining.starts_with(piece)) {
    return false;
  }
  remaining.remove_prefix(piece.size());
  // A byte-level token must not split a UTF-8 code point.
  return remaining.empty() || (static_cast<std::uint8_t>(remaining.front()) & 0xC0U) != 0x80U;
}

std::optional<Tokens> CandidateTokens(const Tokens& raw_tokens, std::string_view remaining,
                                      const AudioTimeRange& audio) {
  if (raw_tokens.empty() || audio.start_ms < 0 || audio.end_ms <= audio.start_ms) {
    return std::nullopt;
  }
  Tokens tokens = raw_tokens;
  // Postprocessing trims the raw candidate. Plain offline dictation preserves its edges.
  if (vinput::str::Trim(remaining).size() == remaining.size()) {
    vinput::result::TrimTokenEdges(tokens);
  }
  int64_t last = -1;
  for (auto& token : tokens) {
    if (!ConsumeToken(remaining, token.text)) {
      return std::nullopt;
    }
    token.text = SanitizeText(token.text);
    if (token.offset_ms.has_value()) {
      const auto ms = *token.offset_ms;
      if (ms < 0 || ms >= audio.end_ms - audio.start_ms || ms < last) {
        token.offset_ms.reset();
      } else {
        last = ms;
      }
    }
  }
  if (!remaining.empty() || last < 0) {
    return std::nullopt;
  }
  return tokens;
}

struct CandidateWire {
  std::string text;
  std::string source;
  std::optional<Tokens> tokens;
};

struct CommittedWire {
  std::string type = "committed";
  std::string text;
  std::vector<CandidateWire> candidates;
  bool ime = true;
  std::optional<int64_t> start_ms;
  std::optional<int64_t> end_ms;
};

} // namespace

} // namespace vinput::client

template <> struct glz::meta<vinput::client::StatusWire> {
  using T = vinput::client::StatusWire;
  static constexpr auto value = object("type", &T::type, "status", &T::status, "ime", &T::ime);
};

template <> struct glz::meta<vinput::client::PartialWire> {
  using T = vinput::client::PartialWire;
  static constexpr auto value = object("type", &T::type, "text", &T::text, "ime", &T::ime);
};

template <> struct glz::meta<vinput::result::Token> {
  using T = vinput::result::Token;
  static constexpr auto value = object("text", &T::text, "offset_ms", &T::offset_ms);
};

template <> struct glz::meta<vinput::client::CandidateWire> {
  using T = vinput::client::CandidateWire;
  static constexpr auto value =
      object("text", &T::text, "source", &T::source, "tokens", &T::tokens);
};

template <> struct glz::meta<vinput::client::CommittedWire> {
  using T = vinput::client::CommittedWire;
  static constexpr auto value =
      object("type", &T::type, "text", &T::text, "candidates", &T::candidates, "ime", &T::ime,
             "start_ms", &T::start_ms, "end_ms", &T::end_ms);
};

namespace vinput::client {

std::string SerializeStatusEvent(std::string_view status, bool ime) {
  StatusWire wire;
  wire.status = SanitizeText(status);
  wire.ime = ime;
  std::string out;
  if (bool(glz::write_json(wire, out))) {
    return {};
  }
  return out;
}

std::string SerializePartialEvent(std::string_view text, bool ime) {
  PartialWire wire;
  wire.text = SanitizeText(text);
  wire.ime = ime;
  std::string out;
  if (bool(glz::write_json(wire, out))) {
    return {};
  }
  return out;
}

std::string SerializeCommittedEvent(const vinput::result::Payload& payload, bool ime,
                                    std::optional<AudioTimeRange> audio) {
  CommittedWire wire;
  if (audio) {
    wire.start_ms = audio->start_ms;
    wire.end_ms = audio->end_ms;
  }
  wire.text = SanitizeText(payload.commitText);
  wire.ime = ime;
  wire.candidates.reserve(payload.candidates.size());
  for (const auto& cand : payload.candidates) {
    wire.candidates.push_back(CandidateWire{
        .text = SanitizeText(cand.text),
        .source = cand.source,
        .tokens = audio.has_value() && cand.source == vinput::result::kSourceRaw
                      ? CandidateTokens(payload.raw_tokens, cand.text, *audio)
                      : std::nullopt,
    });
  }
  // Plain dictation bypasses the postprocessor and has no candidates. Leave
  // that legacy representation intact unless a timed raw transcript is available.
  if (wire.candidates.empty() && audio.has_value()) {
    auto tokens = CandidateTokens(payload.raw_tokens, payload.commitText, *audio);
    if (tokens.has_value()) {
      wire.candidates.push_back({wire.text, vinput::result::kSourceRaw, std::move(tokens)});
    }
  }
  std::string out;
  if (bool(glz::write_json(wire, out))) {
    return {};
  }
  return out;
}

} // namespace vinput::client
