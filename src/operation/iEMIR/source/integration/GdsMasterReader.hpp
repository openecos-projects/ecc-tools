// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "Design.hpp"
#include "MasterNetwork.hpp"
#include "Technology.hpp"

namespace iemir {

// Extract cell-local merged routing-metal polygons and raw via cuts for every unique
// placed IO master in `design.io_instances` from the provided GDS libraries using
// exact "drawing" purpose mappings from `gds_layer_map`.
std::map<std::string, RawMasterGeometry> extractMasterGeometries(const Design& design, const Technology& technology,
                                                                 const std::vector<std::filesystem::path>& gds_files,
                                                                 const std::filesystem::path& gds_layer_map);

}  // namespace iemir
