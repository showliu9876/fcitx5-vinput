#include "config/vinput_config.h"

#include <fcitx-utils/i18n.h>

VinputConfig::VinputConfig()
    : modelManager(this, "ModelManager", _("Open Vinput Settings"), "vinput-gui") {}
