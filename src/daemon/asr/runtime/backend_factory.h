#pragma once

#include <memory>
#include <string>

#include "common/config/core_config_types.h"
#include "common/notify/notification_bridge.h"

#include "daemon/asr/runtime/recognition_contract.h"

namespace vinput::daemon::asr {

std::unique_ptr<AsrBackend>
CreateBackend(const CoreConfig& config, std::string* error,
              vinput::notify::NotificationBridge* notification_bridge = nullptr,
              vinput::notify::NotificationSink daemon_notification_sink = {});
} // namespace vinput::daemon::asr
