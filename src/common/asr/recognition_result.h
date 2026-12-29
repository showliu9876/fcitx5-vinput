#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vinput::result {

inline constexpr const char* kSourceRaw = "raw";
inline constexpr const char* kSourceLlm = "llm";
inline constexpr const char* kSourceAsr = "asr";
inline constexpr const char* kSourceCancel = "cancel";

// Client-only timing relative to the start of the captured utterance.
struct Token {
  std::string text;
  std::optional<int64_t> offset_ms;
};

// Mirror whole-transcript trimming without changing internal spaces or onsets.
void TrimTokenEdges(std::vector<Token>& tokens);

struct Candidate {
  std::string text;
  std::string source;
};

struct Payload {
  std::string commitText;
  std::vector<Candidate> candidates;
  // Only the client event serializer projects these onto a matching raw candidate.
  std::vector<Token> raw_tokens;
};

std::string Serialize(const Payload& payload);
Payload Parse(std::string_view payload);

} // namespace vinput::result
