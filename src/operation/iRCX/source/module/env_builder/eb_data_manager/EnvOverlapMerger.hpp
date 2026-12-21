// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cstdint>
#include <vector>

#include "CrossLayerOverlap.hpp"
#include "EdgeEnvInterval.hpp"
#include "EnvTypes.hpp"

namespace ircx {

std::vector<EdgeEnvInterval> mergeTrackOverlaps(int32_t start_coord, int32_t end_coord,
                                                const std::vector<EnvTrackOverlap>& lower_overlaps,
                                                const std::vector<EnvTrackOverlap>& upper_overlaps);

std::vector<CrossLayerOverlap> mergePixelOverlaps(int32_t start_coord, int32_t end_coord,
                                                  const std::vector<EnvLayerPixelOverlapList>& lower_layers,
                                                  const std::vector<EnvLayerPixelOverlapList>& upper_layers);

std::vector<CrossLayerOverlap> clipCrossLayerOverlaps(const std::vector<CrossLayerOverlap>& overlaps,
                                                      int32_t start_coord, int32_t end_coord);

}  // namespace ircx
