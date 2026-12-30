#pragma once

#include <string>

#include "common/asr/model_manager.h"
#include "common/config/core_config_types.h"
#include "common/utils/expected.h"

namespace vinput::asr {

// Apply one explicit /asr resource ID to a caller-owned snapshot. Only the
// palette persists it. The daemon keeps its effective backend for empty IDs.
[[nodiscard]] Expected<void> ApplySelection(CoreConfig& config, const std::string& id,
                                            const ModelManager& models);

} // namespace vinput::asr
