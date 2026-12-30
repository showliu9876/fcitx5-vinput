#pragma once

#include <cmath>
#include <cstdint>
#include <glaze/json/json_t.hpp>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/json/json_access.h"

namespace vinput::daemon::asr {

inline std::vector<vinput::result::Token> ReadFinalTokens(const glz::json_t& payload,
                                                          std::string_view text) {
  const auto* node = vinput::json::Find(payload, "tokens");
  if (node == nullptr) {
    return {};
  }
  const auto* pieces = node->get_if<glz::json_t::array_t>();
  if (pieces == nullptr || pieces->size() > text.size()) {
    return {};
  }
  std::vector<vinput::result::Token> tokens;
  tokens.reserve(pieces->size());
  for (const auto& piece : *pieces) {
    auto value = vinput::json::String(piece, "text");
    if (value.empty() || !text.starts_with(value)) {
      return {};
    }
    text.remove_prefix(value.size());
    const double offset = vinput::json::Number(piece, "offset_ms", -1);
    std::optional<int64_t> ms;
    if (offset >= 0 && offset < static_cast<double>(std::numeric_limits<int64_t>::max()) &&
        std::trunc(offset) == offset) {
      ms = static_cast<int64_t>(offset);
    }
    tokens.push_back({std::move(value), ms});
  }
  if (!text.empty()) {
    return {};
  }
  // Validate the provider's exact wire text before trimming the final transcript.
  vinput::result::TrimTokenEdges(tokens);
  return tokens;
}

} // namespace vinput::daemon::asr
