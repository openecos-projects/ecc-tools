// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
// SPDX-License-Identifier: MulanPSL-2.0
#include <cmath>
#include <limits>

#include "RouteEstimator.hh"
#include "parasitics/FastSTAParasitics.hh"
#include "wire/ClockWireGeometry.hh"

namespace icts {
namespace {

auto viaCutCapacitancePf(const std::optional<ClockWireVia>& via) -> double
{
  if (!via.has_value() || !std::isfinite(via->capacitance_pf) || via->capacitance_pf < 0.0)
    return 0.0;
  return via->capacitance_pf;
}

auto accumulateViaResistance(const ClockWireTechnology& technology, std::size_t low, std::size_t high, double* via_resistance_ohm) -> void
{
  if (via_resistance_ohm == nullptr)
    return;
  for (std::size_t layer = low; layer < high && layer < technology.vias.size(); ++layer) {
    const auto& via = technology.vias[layer];
    if (via.has_value() && std::isfinite(via->resistance_ohm) && via->resistance_ohm >= 0.0)
      *via_resistance_ohm += via->resistance_ohm;
  }
}

}  // namespace

auto RouteEstimator::measureViaStack(const Point<int>& point, std::size_t low, std::size_t high, NetParasitics& net, double* via_resistance_ohm) const -> double
{
  if (low >= high) {
    return 0.0;
  }
  ClockWireOccupancy rho;
  if (_occupancy != nullptr && _technology != nullptr) {
    const auto& tech = *_technology;
    const auto x = NearestClockTrack(tech.layers[tech.vertical_layer], true, point.get_x(), std::numeric_limits<int>::min(), std::numeric_limits<int>::max())
                       .value_or(point.get_x());
    const auto y = NearestClockTrack(tech.layers[tech.horizontal_layer], false, point.get_y(), std::numeric_limits<int>::min(), std::numeric_limits<int>::max())
                       .value_or(point.get_y());
    rho = _occupancy->querySegmentOccupancy({x, y, x, y});
  }
  double timing = 0.0;
  if (_technology)
    accumulateViaResistance(*_technology, low, high, via_resistance_ohm);
  for (std::size_t layer = low; layer <= high; ++layer) {
    const auto& metal = _via_metal[layer];
    const auto& below_high = layer == low ? metal.upper : metal.joined;
    const auto& shape = layer == high ? metal.lower : below_high;
    const auto& coefficients = metal.coupling;
    const auto coupled = _occupancy ? MeasureClockWireCoupling(coefficients, rho, shape.area_um2, shape.perimeter_um) : ClockWireCoupling{};
    const auto physical
        = static_cast<double>(shape.area_um2 * coefficients.area_capacitance_pf_per_um2 + shape.perimeter_um * coefficients.edge_capacitance_pf_per_um)
          + coupled.physicalPf();
    net.physical_load_pf += physical;
    timing += physical + coupled.coplanar_pf;
  }
  if (_technology) {
    for (std::size_t layer = low; layer < high && layer < _technology->vias.size(); ++layer) {
      const auto via_cap = viaCutCapacitancePf(_technology->vias[layer]);
      net.physical_load_pf += via_cap;
      timing += via_cap;
    }
  }
  net.timing_load_pf += timing;
  return timing;
}
}  // namespace icts
