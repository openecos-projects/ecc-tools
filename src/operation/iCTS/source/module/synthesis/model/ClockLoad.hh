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
 * @file ClockLoad.hh
 * @brief Common electrical and geometric facts for an active clock load.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

#include "constraints/ElectricalLimits.hh"
#include "geometry/Point.hh"
#include "geometry/Rect.hh"

namespace icts {
class Pin;
struct FastStaLibertyCell;

enum class LoadKind
{
  kSinkFF,
  kSinkMacro,
  kExistingClockBranch,
  kBuiltBuffer,
};

enum class Polarity
{
  kNonInverted,
  kInverted,
};

// The terminal transition required by a sequential receiver.  This is kept
// separate from Polarity because a falling-edge receiver still consumes the
// original clock signal phase.
enum class TriggerEdge : std::uint8_t
{
  kRise,
  kFall,
  kBoth,
};

// Extrema in one timing analysis, indexed by the transition at the input.
struct EdgeArrivalWindow
{
  std::array<double, 2U> min_ns{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
  std::array<double, 2U> max_ns{-std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};

  void include(const EdgeArrivalWindow& other)
  {
    for (std::size_t edge = 0U; edge < min_ns.size(); ++edge) {
      min_ns[edge] = std::min(min_ns[edge], other.min_ns[edge]);
      max_ns[edge] = std::max(max_ns[edge], other.max_ns[edge]);
    }
  }

  [[nodiscard]] auto spread() const -> double { return std::max({0.0, max_ns[0] - min_ns[0], max_ns[1] - min_ns[1]}); }

  [[nodiscard]] auto followedBy(const EdgeArrivalWindow& next, bool inverts = false) const -> EdgeArrivalWindow
  {
    EdgeArrivalWindow result;
    for (std::size_t edge = 0U; edge < min_ns.size(); ++edge) {
      const auto local = edge ^ static_cast<std::size_t>(inverts);
      result.min_ns[edge] = min_ns[edge] + next.min_ns[local];
      result.max_ns[edge] = max_ns[edge] + next.max_ns[local];
    }
    return result;
  }
};

struct LoadAccessGeometry
{
  Point<int> point;
  std::optional<Rect<int>> macro_box = std::nullopt;
  std::optional<std::vector<int32_t>> pin_layers = std::nullopt;
  double movable_cell_span_dbu = 0.0;
  std::optional<Rect<int>> cell_footprint = std::nullopt;
};

struct ClockLoad
{
  LoadKind kind = LoadKind::kSinkFF;
  LoadAccessGeometry access_geom{};
  double pin_cap_pf = 0.0;
  double slew_limit_ns = 0.0;
  double arrival_min_ns = 0.0;
  double arrival_max_ns = 0.0;

  double insertion_offset_ns = 0.0;
  // Upstream phase needed to produce the intended terminal phase.
  Polarity polarity = Polarity::kNonInverted;
  TriggerEdge trigger_edge = TriggerEdge::kRise;
  std::size_t sink_weight = 1U;
  Pin* pin = nullptr;
  const FastStaLibertyCell* receiver_cell = nullptr;
  ClockPinElectricalLimits electrical{};
  std::size_t downstream_depth = 0U;
  std::size_t downstream_buffers = 0U;
  std::optional<std::size_t> downstream_generated_depth = std::nullopt;
  EdgeArrivalWindow late_arrivals;

  [[nodiscard]] auto lateWindow() const -> EdgeArrivalWindow
  {
    auto window = late_arrivals;
    for (std::size_t edge = 0U; edge < window.min_ns.size(); ++edge) {
      if (window.min_ns[edge] > window.max_ns[edge]) {
        window.min_ns[edge] = arrival_min_ns;
        window.max_ns[edge] = arrival_max_ns;
      }
    }
    return window;
  }

  auto applyArrivalOffset(double offset_ns) -> void
  {
    if (!std::isfinite(offset_ns)) {
      return;
    }
    insertion_offset_ns += offset_ns;
    arrival_min_ns += offset_ns;
    arrival_max_ns += offset_ns;
    for (std::size_t edge = 0U; edge < late_arrivals.min_ns.size(); ++edge) {
      if (std::isfinite(late_arrivals.min_ns[edge])) {
        late_arrivals.min_ns[edge] += offset_ns;
      }
      if (std::isfinite(late_arrivals.max_ns[edge])) {
        late_arrivals.max_ns[edge] += offset_ns;
      }
    }
  }

  [[nodiscard]] auto acceptsSlew(const std::array<double, 2U>& slew) const -> bool
  {
    return slew[0] <= electrical.slew_ns[0].value_or(slew_limit_ns) && slew[1] <= electrical.slew_ns[1].value_or(slew_limit_ns);
  }
};

inline auto LoadConstrainedCap(double driver_limit_pf, bool forced, std::span<const ClockLoad> loads) -> double
{
  if (!forced) {
    for (const auto& load : loads) {
      driver_limit_pf = std::min(driver_limit_pf, load.electrical.cap_pf.value_or(driver_limit_pf));
    }
  }
  return driver_limit_pf;
}

}  // namespace icts
