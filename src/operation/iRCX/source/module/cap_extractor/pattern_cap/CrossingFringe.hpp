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

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace ircx::pattern_cap {

struct CrossingLayerGeometry
{
  double minimum_width_um = 0.0;
  double bottom_um = 0.0;
  double top_um = 0.0;
  bool operator==(const CrossingLayerGeometry&) const = default;
};

inline void validateCrossingLayer(const CrossingLayerGeometry& layer)
{
  if (!std::isfinite(layer.minimum_width_um) || layer.minimum_width_um <= 0.0 ||
      !std::isfinite(layer.bottom_um) || !std::isfinite(layer.top_um) ||
      layer.top_um <= layer.bottom_um) {
    throw std::invalid_argument("invalid crossing process layer geometry");
  }
}

// Pure-physics effective-interval fringe margin model (DBU); the physical metal is not widened.
inline std::int64_t crossingFringeDbu(const CrossingLayerGeometry& target,
                                      const CrossingLayerGeometry& crossing,
                                      std::int64_t dbu_per_micron)
{
  validateCrossingLayer(target);
  validateCrossingLayer(crossing);
  if (dbu_per_micron <= 0) {
    throw std::invalid_argument("crossing extension requires positive DBU scale");
  }
  const double gap = std::max(crossing.bottom_um - target.top_um, target.bottom_um - crossing.top_um);
  if (!std::isfinite(gap) || gap <= 0.0) {
    throw std::invalid_argument("crossing layers require a positive surface gap");
  }
  const double margin = std::min(crossing.minimum_width_um, gap * 0.5) * static_cast<double>(dbu_per_micron);
  if (!std::isfinite(margin) || margin > std::numeric_limits<std::int32_t>::max()) {
    throw std::invalid_argument("crossing extension exceeds DBU range");
  }
  return std::llround(margin);
}

// Pure-physics unclamped crossing fringe margin:
//   m_um = min(max(w_nom, w_eff), max(cross_fringe_factor * gap, 0.5 * w_eff))
// Preserves etch monotonicity across both positive-etch (narrowing, e.g. Cbest/CMIN)
// and negative-etch (widening, e.g. Cworst/CMAX) corners.
inline std::int64_t crossingMarginUnclampedDbu(const CrossingLayerGeometry& target,
                                               const CrossingLayerGeometry& crossing_etched,
                                               double crossing_nominal_wmin_um,
                                               double cross_fringe_factor,
                                               std::int64_t dbu_per_micron)
{
  validateCrossingLayer(target);
  validateCrossingLayer(crossing_etched);
  if (dbu_per_micron <= 0 || !std::isfinite(crossing_nominal_wmin_um) || crossing_nominal_wmin_um <= 0.0 ||
      !std::isfinite(cross_fringe_factor) || cross_fringe_factor < 0.0) {
    throw std::invalid_argument("invalid unclamped crossing margin parameters");
  }
  const double gap = std::max(crossing_etched.bottom_um - target.top_um, target.bottom_um - crossing_etched.top_um);
  const double w_eff = crossing_etched.minimum_width_um;
  const double m_um = std::min(std::max(crossing_nominal_wmin_um, w_eff),
                               std::max(cross_fringe_factor * gap, 0.5 * w_eff));
  return std::llround(m_um * static_cast<double>(dbu_per_micron));
}

inline bool isProcessCrossExtension(std::string_view mode)
{
  return mode == "process_edge" || mode == "process_fringe" || mode == "process_edge_floor" ||
         mode == "process_edge_unclamped" || mode == "process_gap_fringe" || mode == "etched_process_edge";
}

}  // namespace ircx::pattern_cap
