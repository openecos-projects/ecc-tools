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
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#include "ClockWireTechnology.hh"

namespace icts {

inline auto ClockTrackFloorDiv(int64_t value, int64_t divisor) -> int64_t
{
  return value / divisor - static_cast<int64_t>(value % divisor < 0);
}

inline auto NearestClockTrack(const ClockWireLayer& layer, bool vertical, int64_t coordinate, int64_t low, int64_t high) -> std::optional<int64_t>
{
  if (low > high)
    return std::nullopt;
  std::optional<int64_t> result;
  for (const auto& track : layer.tracks) {
    if (track.vertical != vertical || track.pitch_dbu <= 0 || (track.count && *track.count <= 0))
      continue;
    auto first = -ClockTrackFloorDiv(track.start_dbu - low, track.pitch_dbu);
    auto last = ClockTrackFloorDiv(high - track.start_dbu, track.pitch_dbu);
    if (track.count) {
      first = std::max<int64_t>(first, 0);
      last = std::min(last, *track.count - 1);
    }
    if (first > last)
      continue;
    const auto before = ClockTrackFloorDiv(coordinate - track.start_dbu, track.pitch_dbu);
    for (const auto index : {std::clamp(before, first, last), std::clamp(before + 1, first, last)}) {
      const auto point = track.start_dbu + index * track.pitch_dbu;
      if (!result || std::pair{std::abs(point - coordinate), point} < std::pair{std::abs(*result - coordinate), *result})
        result = point;
    }
  }
  return result;
}

inline auto ClockWireWidthDbu(const ClockWireTechnology& technology, std::size_t layer, std::optional<double> width_um) -> double
{
  const auto minimum = technology.layers[layer].width_dbu;
  const auto width = width_um ? *width_um * technology.dbu_per_um : minimum;
  // The configured width applies to the original routing pair. Escape metal
  // also has to accommodate the minimum width of its own LEF routing layer.
  if (layer != technology.horizontal_layer && layer != technology.vertical_layer && std::isfinite(width) && width > 0)
    return std::max(width, static_cast<double>(minimum));
  return width;
}

// The physical metal index uses doubled DBU for half-widths and enclosures.
inline auto ClockWireSpacingMargin(const ClockWireLayer& layer, double width_dbu) -> int64_t
{
  return std::llround(width_dbu) + 2LL * layer.spacing_dbu.value_or(0);
}

}  // namespace icts
