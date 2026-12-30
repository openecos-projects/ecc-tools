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
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "ClusterSynthesizer.hh"
#include "FastSTALiberty.hh"
#include "synthesis/model/ClockBuildResult.hh"

namespace icts {
struct FastStaClockPathLimits;
}

namespace icts::clustering {

// Read a sequential receiver's required terminal transition without changing
// the clock signal phase. Clock-gating latch arcs are intentionally ignored.
auto clockLoadTriggerEdge(const FastStaLibertyCell* receiver) -> TriggerEdge;

struct BoundaryArrivalWindow
{
  double min_ns;
  double max_ns;
  std::size_t endpoints;
  std::size_t max_depth = 0U;
  std::size_t buffer_count = 0U;
  EdgeArrivalWindow late;
  std::size_t generated_depth = 0U;
};

class ClockTreeBuilder
{
 public:
  explicit ClockTreeBuilder(const SdcClockData& constraints, ClusterPreparation* preparation = nullptr, std::mutex* shared_preparation = nullptr,
                            const FastStaClockPathLimits* paths = nullptr)
      : _limits(constraints), _preparation(preparation), _preparation_lock(shared_preparation ? shared_preparation : &_preparation_mutex), _paths(paths)
  {
  }
  using SourceSizing
      = std::function<std::optional<ClockBuildResult>(ClusterSynthInput&, const ScopedElectricalLimits&, ClusterSynthMetrics&, DriverAnchorPullStats&)>;
  auto buildForNet(const ClockBuildRequest& request, const SourceSizing& size_source = {}) -> ClockBuildResult;
  void publishBoundaryWindows();
  auto logDriverPulls(const std::string& clock_name) const -> void;

  std::unordered_set<std::string> _hold_captures;
  struct LoadLibraryFacts
  {
    std::optional<double> capacitance;
    std::array<std::optional<double>, 2U> slew_limits;
    const LibertyElectricalPin* electrical = nullptr;
    const FastStaLibertyCell* receiver = nullptr;
  };
  std::map<std::pair<std::string, std::string>, LoadLibraryFacts> _library_facts;
  struct TimingSnapshot;
  std::shared_ptr<TimingSnapshot> _timing_snapshot;
  FastStaReceiverCellCache _receiver_cells;
  ScopedElectricalLimits _limits;
  ClusterPreparation* _preparation;
  DriverAnchorPullStats _driver_pulls;
  std::mutex _preparation_mutex;
  std::mutex* _preparation_lock;
  const FastStaClockPathLimits* _paths;
  std::map<std::string, std::vector<std::pair<const Pin*, BoundaryArrivalWindow>>> _pending_windows;
};

}  // namespace icts::clustering
