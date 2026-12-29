#include "daemon/runtime/recognition_order_helpers.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/i18n.h"

#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/audio/audio_utils.h"
#include "daemon/runtime/audio_recording_buffer.h"

namespace vinput::daemon::runtime {

namespace {

bool PushBufferedNormalizedPcm(vinput::daemon::asr::RecognitionSession& session,
                               std::vector<int16_t>& pcm, std::string* error_out) {
  std::vector<float> float_samples(pcm.size());
  for (std::size_t i = 0; i < pcm.size(); ++i) {
    float_samples[i] = static_cast<float>(pcm[i]) / 32768.0F;
  }
  pcm.clear();
  pcm.shrink_to_fit();
  vinput::audio::PeakNormalize(float_samples);
  return session.PushAudio(float_samples, error_out);
}

bool PushChunkedPcm(vinput::daemon::asr::RecognitionSession& session, std::vector<int16_t>& pcm,
                    std::string* error_out) {
  const std::span<const int16_t> all(pcm);
  for (std::size_t offset = 0; offset < all.size();
       offset += AudioRecordingBuffer::kStreamingChunkSamples) {
    const std::size_t count =
        std::min(AudioRecordingBuffer::kStreamingChunkSamples, all.size() - offset);
    if (!session.PushAudio(all.subspan(offset, count), error_out)) {
      pcm.clear();
      return false;
    }
  }
  pcm.clear();
  return true;
}

} // namespace

void CollectFinishEvents(std::vector<vinput::daemon::asr::RecognitionEvent> events,
                         vinput::daemon::asr::RecognitionEvent& final_event, std::string& error_out,
                         bool& ok) {
  for (auto& event : events) {
    switch (event.kind) {
    case vinput::daemon::asr::RecognitionEventKind::PartialText:
    case vinput::daemon::asr::RecognitionEventKind::Completed:
      break;
    case vinput::daemon::asr::RecognitionEventKind::FinalText:
      final_event = std::move(event);
      break;
    case vinput::daemon::asr::RecognitionEventKind::Error:
      ok = false;
      if (!event.error.empty()) {
        error_out = event.error;
      }
      break;
    }
  }
}

bool PushOrderPcm(vinput::daemon::asr::RecognitionSession& session, std::vector<int16_t>& pcm,
                  vinput::daemon::asr::AudioDeliveryMode mode, bool normalize_audio,
                  std::string* error_out) {
  if (pcm.empty()) {
    return true;
  }
  std::string push_error;
  bool pushed = false;
  if (normalize_audio && mode == vinput::daemon::asr::AudioDeliveryMode::Buffered) {
    pushed = PushBufferedNormalizedPcm(session, pcm, &push_error);
  } else if (mode == vinput::daemon::asr::AudioDeliveryMode::Chunked) {
    pushed = PushChunkedPcm(session, pcm, &push_error);
  } else {
    pushed = session.PushAudio(pcm, &push_error);
    pcm.clear();
  }
  if (!pushed && error_out != nullptr) {
    *error_out = push_error.empty() ? _("Failed to push audio chunk.") : std::move(push_error);
  }
  return pushed;
}

} // namespace vinput::daemon::runtime
