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
 * @file WrapperLayerCap.hh
 * @brief Shared LEF routing-layer capacitance sentinel resolution for iCTS IO wrapper.
 */

#pragma once

#include <cmath>
#include <optional>

#include "Wrapper.hh"

namespace icts::wrapper_io {

// An omitted LEF CAPACITANCE or EDGECAPACITANCE can carry a -1 sentinel. Treat that sentinel as "not modelled" (0),
// while rejecting any other negative or non-finite value.
inline auto LefLayerCapacitanceOrZero(double value) -> std::optional<double>
{
  if (std::isfinite(value) && value >= 0.0) {
    return value;
  }
  if (value == -1.0) {
    return 0.0;
  }
  return std::nullopt;
}

// The LEF perimeter capacitance is grounded. FastSTA and the affine segment
// timing model apply their late-corner interpretation at the point of use.
inline auto GroundedWireProfile(double area, double edge, double length, double width) -> Wrapper::WireCapacitanceProfile
{
  const double area_pf = area * length * width;
  const double edge_pf = edge * 2.0 * (length + width);
  const double ground = area_pf + edge_pf;
  return {.area_cap_pf = area_pf,
          .edge_cap_pf = edge_pf,
          .ground_cap_pf = ground,
          .coupling_cap_pf = 0.0,
          .timing_coupling_factor = 0.0,
          .total_cap_pf = ground,
          .timing_effective_cap_pf = ground};
}

}  // namespace icts::wrapper_io
