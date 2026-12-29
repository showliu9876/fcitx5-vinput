#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/utils/expected.h"

#include "daemon/asr/runtime/recognition_contract.h"

namespace vinput::daemon::runtime {

struct FinalTranscript {
  std::string text;
  std::vector<vinput::result::Token> tokens;
};

// Deliver the remaining PCM and resolve all events after Finish. An empty
// successful transcript leaves any final already received by the caller intact.
[[nodiscard]] vinput::Expected<FinalTranscript> FinishRecognition(asr::RecognitionSession& session,
                                                                  std::vector<int16_t> pcm,
                                                                  asr::AudioDeliveryMode mode,
                                                                  bool normalize_audio);

} // namespace vinput::daemon::runtime
