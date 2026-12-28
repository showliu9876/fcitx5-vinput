#include "daemon/runtime/continuous_caption_gate.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "config.h"
#if VINPUT_ENABLE_LOCAL_ASR
#include "daemon/asr/vad_trimmer.h"
#endif

namespace vinput::daemon::runtime {

namespace {

constexpr int64_t kSamplesPerMs = 16;
constexpr int64_t kPreRollSamples = 400 * kSamplesPerMs;
constexpr int64_t kMaxUtteranceSamples = 15000 * kSamplesPerMs;
constexpr std::size_t kSilenceMs = 1200;
constexpr std::size_t kOnsetMs = 100;
#if VINPUT_ENABLE_LOCAL_ASR
constexpr int64_t kSileroWindow = 512;
#endif

} // namespace

ContinuousCaptionGate::ContinuousCaptionGate(float gain) : gain_(gain) {}

#if VINPUT_ENABLE_LOCAL_ASR
bool ContinuousCaptionGate::LoadSilero(const std::string& path) {
  auto vad = std::make_unique<VadTrimmer>();
  VadTrimParams params;
  params.min_silence_duration = static_cast<float>(kSilenceMs) / 1000.0F;
  if (!vad->Init(path, 16000, "cpu", params)) {
    return false;
  }
  silero_ = std::move(vad);
  window_size_ = kSileroWindow;
  return true;
}
#endif

bool ContinuousCaptionGate::Detect(std::span<const int16_t> window) {
  const auto scale = [this](int16_t s) {
    return std::clamp(static_cast<float>(s) * gain_ / 32768.0F, -1.0F, 1.0F);
  };
#if VINPUT_ENABLE_LOCAL_ASR
  if (silero_) {
    std::array<float, static_cast<std::size_t>(kSileroWindow)> samples{};
    std::ranges::transform(window, samples.begin(), scale);
    return silero_->AcceptWindow(samples);
  }
#endif
  constexpr double kRms = 0.005;
  double energy = 0.0;
  for (const auto s : window) {
    const double value = scale(s);
    energy += value * value;
  }
  const bool hot = energy >= kRms * kRms * static_cast<double>(window.size());
  voiced_ = hot ? voiced_ + window.size() : 0;
  quiet_ = hot ? 0 : quiet_ + window.size();
  return !utt_start_.has_value() ? voiced_ >= kOnsetMs * static_cast<std::size_t>(kSamplesPerMs)
                                 : quiet_ < kSilenceMs * static_cast<std::size_t>(kSamplesPerMs);
}

ContinuousCaptionGate::Segment ContinuousCaptionGate::CloseUtterance(int64_t end_sample,
                                                                     bool discontinuous) {
  const int64_t start = utt_start_.value_or(buf_base_);
  const int64_t clamped_end =
      std::max(start, std::min(end_sample, buf_base_ + static_cast<int64_t>(buf_.size())));
  Segment seg;
  seg.start_sample = start;
  seg.end_sample = clamped_end;
  seg.discontinuous_before = discontinuous || discontinuity_pending_;
  const auto begin_off = static_cast<std::ptrdiff_t>(std::max<int64_t>(0, start - buf_base_));
  const auto end_off = static_cast<std::ptrdiff_t>(std::max<int64_t>(0, clamped_end - buf_base_));
  if (end_off > begin_off) {
    seg.pcm.assign(buf_.begin() + begin_off, buf_.begin() + end_off);
  }

  // Advance buffer past the closed segment so consecutive segments never overlap.
  const int64_t drop_to = std::max(buf_base_, clamped_end);
  const auto drop = static_cast<std::ptrdiff_t>(drop_to - buf_base_);
  if (drop > 0) {
    buf_.erase(buf_.begin(), buf_.begin() + drop);
    buf_base_ = drop_to;
  }
  scan_ = std::max(scan_, buf_base_);
  utt_start_.reset();
  discontinuity_pending_ = false;
  ResetDetector();
  return seg;
}

void ContinuousCaptionGate::NotifyDiscontinuity(int64_t next_sample, std::vector<Segment>& out) {
  if (utt_start_.has_value()) {
    out.push_back(CloseUtterance(scan_, /*discontinuous=*/false));
    discontinuity_pending_ = true;
  } else {
    discontinuity_pending_ = true;
    ResetDetector();
  }
  buf_.clear();
  buf_base_ = next_sample;
  scan_ = next_sample;
}

void ContinuousCaptionGate::TrimBuffer() {
  int64_t keep_from = scan_ - kPreRollSamples;
  if (utt_start_.has_value()) {
    keep_from = std::min(keep_from, *utt_start_);
  }
  keep_from = std::max(buf_base_, keep_from);
  const int64_t drop = keep_from - buf_base_;
  if (drop > 0) {
    buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(drop));
    buf_base_ = keep_from;
  }
}

std::vector<ContinuousCaptionGate::Segment>
ContinuousCaptionGate::Feed(std::span<const int16_t> pcm, int64_t start_sample) {
  std::vector<Segment> out;
  const int64_t buf_end = buf_base_ + static_cast<int64_t>(buf_.size());
  if (start_sample > buf_end) {
    NotifyDiscontinuity(start_sample, out);
  }
  if (!pcm.empty()) {
    buf_.insert(buf_.end(), pcm.begin(), pcm.end());
  }

  while (buf_base_ + static_cast<int64_t>(buf_.size()) - scan_ >= window_size_) {
    const auto off = static_cast<std::size_t>(scan_ - buf_base_);
    const auto window =
        std::span<const int16_t>(buf_).subspan(off, static_cast<std::size_t>(window_size_));
    scan_ += window_size_;
    const bool speaking = Detect(window);
    if (!utt_start_.has_value()) {
      if (!speaking) {
        continue;
      }
      utt_start_ = std::max(buf_base_, scan_ - kPreRollSamples);
    }
    const bool ceiling_hit = (scan_ - *utt_start_) + window_size_ > kMaxUtteranceSamples;
    if (!speaking || ceiling_hit) {
      out.push_back(CloseUtterance(scan_, /*discontinuous=*/false));
    }
  }

  TrimBuffer();
  return out;
}

std::vector<ContinuousCaptionGate::Segment> ContinuousCaptionGate::Flush() {
  std::vector<Segment> out;
  const int64_t end = buf_base_ + static_cast<int64_t>(buf_.size());
  if (utt_start_.has_value()) {
    out.push_back(CloseUtterance(end, /*discontinuous=*/false));
  }
  buf_.clear();
  buf_base_ = end;
  scan_ = end;
  return out;
}

void ContinuousCaptionGate::Reset() {
  buf_.clear();
  buf_base_ = 0;
  scan_ = 0;
  utt_start_.reset();
  discontinuity_pending_ = false;
  ResetDetector();
}

void ContinuousCaptionGate::ResetDetector() {
  voiced_ = 0;
  quiet_ = 0;
#if VINPUT_ENABLE_LOCAL_ASR
  if (silero_) {
    silero_->Reset();
  }
#endif
}

} // namespace vinput::daemon::runtime
