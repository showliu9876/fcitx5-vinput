#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <utility>
#include <vector>

#include "daemon/runtime/continuous_caption_gate.h"

#include "config.h"

namespace {
using vinput::daemon::runtime::ContinuousCaptionGate;

void Check(bool ok, int line) {
  if (!ok) {
    std::fprintf(stderr, "Continuous caption check failed at line %d\n", line);
    std::abort();
  }
}

void TestPreRollAndRemainder() {
  ContinuousCaptionGate gate(1.0F);
  std::vector<int16_t> pcm(16000, 0);
  pcm.insert(pcm.end(), 16000, 2000);
  pcm.insert(pcm.end(), 19200, 0);
  pcm.insert(pcm.end(), 16000, -2000);
  pcm.insert(pcm.end(), 19200, 0);

  // Non-aligned feeds must produce exact non-overlapping sample-absolute segments.
  const std::span<const int16_t> input(pcm);
  Check(gate.Feed(input.first(17599), 0).empty(), __LINE__);
  Check(gate.Feed(input.subspan(17599, 1), 17599).empty(), __LINE__);
  Check(gate.Speaking(), __LINE__);

  auto segs = gate.Feed(input.subspan(17600), 17600);
  Check(segs.size() == 2, __LINE__);
  Check(segs[0].start_sample == 11200 && segs[0].end_sample == 51200, __LINE__);
  Check(segs[0].pcm.size() == 40000, __LINE__);
  Check(segs[1].start_sample >= segs[0].end_sample, __LINE__);
  Check(std::cmp_equal(segs[1].end_sample, pcm.size()), __LINE__);
  Check(!segs[0].discontinuous_before && !segs[1].discontinuous_before, __LINE__);
  Check(gate.Flush().empty(), __LINE__);
}

void TestChunkSizeInvariance() {
  std::vector<int16_t> pcm(16000, 0);
  pcm.insert(pcm.end(), 16000, 2000);
  pcm.insert(pcm.end(), 25600, 0);
  pcm.insert(pcm.end(), 16000, -2000);
  pcm.insert(pcm.end(), 25600, 0);

  const auto run = [&pcm](std::span<const std::size_t> pattern) {
    ContinuousCaptionGate gate(1.0F);
    std::vector<ContinuousCaptionGate::Segment> out;
    std::size_t offset = 0;
    std::size_t idx = 0;
    while (offset < pcm.size()) {
      const std::size_t n = std::min(pattern[idx++ % pattern.size()], pcm.size() - offset);
      auto chunk_segs =
          gate.Feed(std::span<const int16_t>(pcm).subspan(offset, n), static_cast<int64_t>(offset));
      out.insert(out.end(), chunk_segs.begin(), chunk_segs.end());
      offset += n;
    }
    auto tail = gate.Flush();
    out.insert(out.end(), tail.begin(), tail.end());
    return out;
  };

  constexpr std::array<std::size_t, 1> kSmall{320};
  constexpr std::array<std::size_t, 5> kIrregular{17, 512, 777, 1600, 4096};
  constexpr std::array<std::size_t, 1> kLarge{16000};
  const auto base = run(kSmall);
  const auto irregular = run(kIrregular);
  const auto large = run(kLarge);
  Check(base.size() == 2 && irregular.size() == 2 && large.size() == 2, __LINE__);
  for (std::size_t i = 0; i < base.size(); ++i) {
    Check(base[i].start_sample == irregular[i].start_sample &&
              base[i].end_sample == irregular[i].end_sample,
          __LINE__);
    Check(base[i].start_sample == large[i].start_sample &&
              base[i].end_sample == large[i].end_sample,
          __LINE__);
  }
}

void TestDiscontinuityAndCeiling() {
  ContinuousCaptionGate gate(1.0F);
  const std::vector<int16_t> voice(16000, 2500);
  Check(gate.Feed(voice, 0).empty(), __LINE__);
  Check(gate.Speaking(), __LINE__);
  // A 480-sample drop closes the open utterance before the gap and flags the next one.
  auto after_gap = gate.Feed(voice, 16480);
  Check(after_gap.size() == 1 && after_gap[0].end_sample == 16000 &&
            !after_gap[0].discontinuous_before,
        __LINE__);
  auto flushed = gate.Flush();
  Check(flushed.size() == 1 && flushed[0].start_sample >= 16480 && flushed[0].discontinuous_before,
        __LINE__);

  gate.Reset();
  const std::vector<int16_t> hot(1280, 2500);
  Check(gate.Feed(hot, 0).empty(), __LINE__);
  // A discontinuity before any utterance must not carry voiced_ across the gap.
  Check(gate.Feed(std::span<const int16_t>(hot).first(320), 1280 + 480).empty(), __LINE__);
  Check(!gate.Speaking() && gate.Flush().empty(), __LINE__);

  gate.Reset();
  const std::vector<int16_t> long_voice(240000 + 8043, 2500);
  const auto ceiling = gate.Feed(long_voice, 0);
  Check(ceiling.size() == 1 && ceiling[0].start_sample == 0 && ceiling[0].end_sample == 240000,
        __LINE__);
  const auto last = gate.Flush();
  Check(last.size() == 1 && last[0].start_sample == 240000 && last[0].end_sample == 248043,
        __LINE__);
  Check(!gate.Speaking() && gate.Flush().empty(), __LINE__);
}
} // namespace

int main() {
  TestPreRollAndRemainder();
  TestChunkSizeInvariance();
  TestDiscontinuityAndCeiling();
#if VINPUT_ENABLE_LOCAL_ASR
  ContinuousCaptionGate gate(1.0F);
  Check(gate.LoadSilero(TEST_VAD_PATH), __LINE__);
  const std::vector<int16_t> silence(32000, 0);
  Check(gate.Feed(silence, 0).empty(), __LINE__);
  Check(gate.Flush().empty(), __LINE__);
#endif
  return 0;
}
