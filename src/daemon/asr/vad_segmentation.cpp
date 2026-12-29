#include "daemon/asr/vad_segmentation.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <span>
#include <vector>

void VadSegment::Append(VadSlice slice) {
  ranges.push_back({slice.start_sample, slice.samples.size()});
  samples.insert(samples.end(), slice.samples.begin(), slice.samples.end());
}

std::optional<std::size_t> VadSegment::SourceSample(std::size_t offset) const {
  for (const auto& range : ranges) {
    if (offset < range.length) {
      return range.start + offset;
    }
    offset -= range.length;
  }
  return std::nullopt;
}

std::vector<VadSegment> CoalesceAndSliceSegments(std::span<const VadSlice> raw_segments,
                                                 int sample_rate, float max_segment_duration_sec,
                                                 float min_merge_duration_sec) {
  const auto to_samples = [sample_rate](float duration_sec) -> std::size_t {
    const double samples = static_cast<double>(duration_sec) * static_cast<double>(sample_rate);
    if (!std::isfinite(samples) || samples <= 0.0 ||
        samples >= static_cast<double>(std::numeric_limits<std::size_t>::max())) {
      return 0;
    }
    return static_cast<std::size_t>(samples);
  };

  const auto max_segment_samples = to_samples(max_segment_duration_sec);
  const auto min_merge_samples = to_samples(min_merge_duration_sec);

  std::vector<VadSegment> result;
  for (const auto& slice : raw_segments) {
    const auto pcm = slice.samples;
    if (pcm.empty()) {
      continue;
    }
    if (max_segment_samples > 0 && pcm.size() > max_segment_samples) {
      for (std::size_t offset = 0; offset < pcm.size(); offset += max_segment_samples) {
        const auto count = std::min(max_segment_samples, pcm.size() - offset);
        result.emplace_back().Append(
            {.samples = pcm.subspan(offset, count), .start_sample = slice.start_sample + offset});
      }
      continue;
    }
    if (result.empty() || result.back().samples.size() >= min_merge_samples ||
        result.back().samples.size() + pcm.size() > max_segment_samples) {
      result.emplace_back();
    }
    result.back().Append(slice);
  }
  return result;
}
