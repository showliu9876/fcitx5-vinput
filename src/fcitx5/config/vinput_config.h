#pragma once

#include <fcitx-config/configuration.h>
#include <fcitx-config/option.h>

class VinputConfig : public fcitx::Configuration {
public:
  VinputConfig();
  ~VinputConfig() override = default;
  VinputConfig(const VinputConfig&) = delete;
  VinputConfig& operator=(const VinputConfig&) = delete;
  VinputConfig(VinputConfig&&) = delete;
  VinputConfig& operator=(VinputConfig&&) = delete;

  [[nodiscard]] const char* typeName() const override { return "VinputConfig"; }

  fcitx::ExternalOption modelManager;
};
