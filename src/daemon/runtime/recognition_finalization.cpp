#include "daemon/runtime/recognition_finalization.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/i18n.h"
#include "common/utils/expected.h"

#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/audio/audio_utils.h"
#include "daemon/runtime/audio_recording_buffer.h"

namespace vinput::daemon::runtime {

namespace {

bool PushRemainingAudio(asr::RecognitionSession& session, std::vector<int16_t> pcm,
                        asr::AudioDeliveryMode mode, bool normalize_audio, std::string* error) {
  if (pcm.empty()) {
    return true;
  }
  if (mode == asr::AudioDeliveryMode::Chunked) {
    std::span<const int16_t> remaining(pcm);
    while (!remaining.empty()) {
      const auto count = std::min(AudioRecordingBuffer::kStreamingChunkSamples, remaining.size());
      if (!session.PushAudio(remaining.first(count), error)) {
        return false;
      }
      remaining = remaining.subspan(count);
    }
    return true;
  }
  if (!normalize_audio) {
    return session.PushAudio(pcm, error);
  }

  std::vector<float> samples(pcm.size());
  for (std::size_t i = 0; i < pcm.size(); ++i) {
    samples[i] = static_cast<float>(pcm[i]) / 32768.0F;
  }
  pcm.clear();
  pcm.shrink_to_fit();
  vinput::audio::PeakNormalize(samples);
  return session.PushAudio(samples, error);
}

} // namespace

vinput::Expected<FinalTranscript> FinishRecognition(asr::RecognitionSession& session,
                                                    std::vector<int16_t> pcm,
                                                    asr::AudioDeliveryMode mode,
                                                    bool normalize_audio) {
  std::string push_error;
  if (!PushRemainingAudio(session, std::move(pcm), mode, normalize_audio, &push_error)) {
    return vinput::UnexpectedError(push_error.empty() ? _("Failed to push audio chunk.")
                                                      : std::move(push_error));
  }

  std::string error;
  bool ok = session.Finish(&error);
  FinalTranscript final;
  // Even a failed Finish can leave a more specific diagnostic in the event queue.
  for (auto& event : session.PollEvents()) {
    switch (event.kind) {
    case asr::RecognitionEventKind::PartialText:
    case asr::RecognitionEventKind::Completed:
      break;
    case asr::RecognitionEventKind::FinalText:
      final = {.text = std::move(event.text), .tokens = std::move(event.tokens)};
      break;
    case asr::RecognitionEventKind::Error:
      ok = false;
      if (!event.error.empty()) {
        error = std::move(event.error);
      }
      break;
    }
  }
  if (!ok || !error.empty()) {
    return vinput::UnexpectedError(error.empty() ? _("Failed to finish recognition session.")
                                                 : std::move(error));
  }
  return final;
}

} // namespace vinput::daemon::runtime
