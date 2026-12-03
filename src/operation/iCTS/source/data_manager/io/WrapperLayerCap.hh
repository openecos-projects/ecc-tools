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

namespace icts::wrapper_io {

// iDB keeps the LEF "attribute not specified" sentinel (-1) when a routing layer
// LEF omits CAPACITANCE or EDGECAPACACITANCE. Treat that sentinel as "not modelled" (0),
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

}  // namespace icts::wrapper_io
