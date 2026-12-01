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

#include <cstddef>
#include <string>
#include <unordered_map>

#include "UnifiedClusterEngine.hh"
#include "data_manager/adapter/fast_sta/liberty/FastSTALiberty.hh"
#include "synthesis/topology/Topology.hh"

namespace icts::unified_cluster {

struct BoundaryArrivalWindow
{
  double min_ns;
  double max_ns;
  std::size_t endpoints;
};

class UnifiedClockDomainBuilder
{
 public:
  explicit UnifiedClockDomainBuilder(const SdcClockData& constraints) : _limits(constraints) {}
  auto build(const ClockDomainBuildInput& domain) -> Topology::Build;
  auto logDriverPulls(const std::string& clock_name) const -> void;

 private:
  std::unordered_map<std::string, BoundaryArrivalWindow> _built_windows;
  FastStaReceiverCellCache _receiver_cells;
  ScopedElectricalLimits _limits;
  DriverAnchorPullStats _driver_pulls;
};

}  // namespace icts::unified_cluster
