#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "config.h"
#if VINPUT_ENABLE_LOCAL_ASR
#include "daemon/asr/vad_trimmer.h"
#endif

namespace vinput::daemon::runtime {

// Pure fixed-window VAD segmenter over stream-absolute sample indices.
// No clock, threads, locks, or I/O. Segments are non-overlapping and carry exact
// [start_sample, end_sample) boundaries in the caller's sample timeline.
class ContinuousCaptionGate {
public:
  struct Segment {
    int64_t start_sample = 0;
    int64_t end_sample = 0;
    std::vector<int16_t> pcm;
    bool discontinuous_before = false;
  };

  explicit ContinuousCaptionGate(float gain);
#if VINPUT_ENABLE_LOCAL_ASR
  bool LoadSilero(const std::string& path);
#endif

  // Feeds PCM beginning at stream-absolute `start_sample`. A gap ahead of the
  // buffered tail closes any active utterance and marks the next one discontinuous.
  std::vector<Segment> Feed(std::span<const int16_t> pcm, int64_t start_sample);

  // Closes any active utterance at the end of buffered audio and clears pre-roll.
  std::vector<Segment> Flush();

  // Resets all state back to sample 0 (for a brand-new capture session).
  void Reset();

  [[nodiscard]] bool Speaking() const noexcept { return utt_start_.has_value(); }

private:
  bool Detect(std::span<const int16_t> window);
  Segment CloseUtterance(int64_t end_sample, bool discontinuous);
  void NotifyDiscontinuity(int64_t next_sample, std::vector<Segment>& out);
  void TrimBuffer();
  void ResetDetector();

  float gain_;
#if VINPUT_ENABLE_LOCAL_ASR
  std::unique_ptr<VadTrimmer> silero_;
#endif
  int64_t window_size_ = 320;
  std::size_t voiced_ = 0;
  std::size_t quiet_ = 0;
  std::optional<int64_t> utt_start_;
  bool discontinuity_pending_ = false;
  int64_t buf_base_ = 0;
  int64_t scan_ = 0;
  std::vector<int16_t> buf_;
};

} // namespace vinput::daemon::runtime
