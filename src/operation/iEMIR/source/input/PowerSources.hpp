// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "Design.hpp"

namespace iemir {

struct PowerSource
{
  std::string name;
  Point location;
  std::string layer_name;
  std::string net_name;
};

std::vector<PowerSource> readPlocFiles(const std::vector<std::filesystem::path>& paths, int32_t micron_dbu);
void validatePowerSources(const std::vector<PowerSource>& sources, const Design& design);

}  // namespace iemir
