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
#include <optional>
#include <string>
#include <unordered_map>

#include "ClusterSynthesizer.hh"
#include "FastSTALiberty.hh"
#include "synthesis/model/ClockBuildResult.hh"

namespace icts::clustering {

struct BoundaryArrivalWindow
{
  double min_ns;
  double max_ns;
  std::size_t endpoints;
};

struct SynthesizedPinSlew
{
  EdgeValues late_ns;
  std::optional<EdgeValues> early_ns;
};

class ClockTreeBuilder
{
 public:
  explicit ClockTreeBuilder(const SdcClockData& constraints) : _limits(constraints) {}
  auto buildForNet(const ClockBuildRequest& request) -> ClockBuildResult;
  auto logDriverPulls(const std::string& clock_name) const -> void;

 private:
  std::unordered_map<std::string, BoundaryArrivalWindow> _built_windows;
  std::unordered_map<std::string, SynthesizedPinSlew> _built_load_slews;
  FastStaReceiverCellCache _receiver_cells;
  ScopedElectricalLimits _limits;
  DriverAnchorPullStats _driver_pulls;
};

}  // namespace icts::clustering
