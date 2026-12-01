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
/**
 * @file TimedClockLoad.hh
 * @brief Common electrical and geometric facts for an active clock load.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "Point.hh"
#include "Rect.hh"
#include "constraints/ElectricalLimits.hh"

namespace icts {
class Pin;
struct FastStaLibertyCell;

namespace unified_cluster {

enum class LoadKind
{
  kSinkFF,
  kSinkMacro,
  kPreExistingSubtree,
  kBuiltBuffer,
};

enum class Polarity
{
  kNonInverted,
  kInverted,
};

struct LoadAccessGeometry
{
  Point<int> point;
  std::optional<Rect<int>> macro_box = std::nullopt;
  std::optional<std::vector<int32_t>> pin_layers = std::nullopt;
};

struct TimedClockLoad
{
  LoadKind kind = LoadKind::kSinkFF;
  LoadAccessGeometry access_geom{};
  double pin_cap_pf = 0.0;
  double slew_limit_ns = 0.0;
  double arrival_min_ns = 0.0;
  double arrival_max_ns = 0.0;
  // Upstream phase needed to produce the intended terminal phase.
  Polarity polarity = Polarity::kNonInverted;
  std::size_t sink_weight = 1U;
  Pin* pin = nullptr;
  const FastStaLibertyCell* receiver_cell = nullptr;
  ClockPinElectricalLimits electrical{};

  [[nodiscard]] auto acceptsSlew(const std::array<double, 2U>& slew) const -> bool
  {
    return slew[0] <= electrical.slew_ns[0].value_or(slew_limit_ns) && slew[1] <= electrical.slew_ns[1].value_or(slew_limit_ns);
  }
};

inline auto LoadConstrainedCap(double driver_limit_pf, bool forced, std::span<const TimedClockLoad> loads) -> double
{
  if (!forced) {
    for (const auto& load : loads) {
      driver_limit_pf = std::min(driver_limit_pf, load.electrical.cap_pf.value_or(driver_limit_pf));
    }
  }
  return driver_limit_pf;
}

}  // namespace unified_cluster
}  // namespace icts
