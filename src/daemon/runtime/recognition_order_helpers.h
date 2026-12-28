#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "daemon/asr/runtime/recognition_contract.h"

namespace vinput::daemon::runtime {

// Collects final text and terminal error state from recognition events returned after Finish().
void CollectFinishEvents(const std::vector<vinput::daemon::asr::RecognitionEvent>& events,
                         std::string& final_text, std::string& error_out, bool& ok);

// Pushes captured PCM to a recognition session according to delivery mode and normalization.
// Clears `pcm` as samples are consumed.
bool PushOrderPcm(vinput::daemon::asr::RecognitionSession& session, std::vector<int16_t>& pcm,
                  vinput::daemon::asr::AudioDeliveryMode mode, bool normalize_audio,
                  std::string* error_out);

} // namespace vinput::daemon::runtime
