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
/** @file DraftSnapshot.hh @brief Bind unpublished synthesis geometry to a Tier-2 checkpoint. */
#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "FastSTA.hh"
#include "LocalTree.hh"
#include "data_manager/adapter/fast_sta/liberty/FastSTALiberty.hh"

namespace icts {
class Clock;
class Design;
class ClockLayout;
class Config;
class Net;
class Wrapper;
}  // namespace icts

namespace icts::unified_opt {

struct Electrical
{
  std::size_t cap = 0;
  std::size_t slew = 0;
  std::size_t fanout = 0;
  std::vector<NodeId> violating_nodes;

  [[nodiscard]] auto total() const -> std::size_t { return cap + slew + fanout; }
};

struct ClockSnapshot
{
  std::vector<Branch> branches;
  TimingWindow endpoints;
  Electrical violations;
  std::optional<std::vector<std::string>> external_pad_cap_violations = std::nullopt;
  double late_rise_sum_ns = 0.0;
  std::size_t late_rise_sinks = 0;
  std::size_t buffers = 0;
  double area_um2 = 0.0;
  double slew_target_ns = 0.0;
  std::array<double, 2> slew_limit_by_edge_ns{0.0, 0.0};
  std::string clock_name = {};
};

auto AcceptSecondDelayReduction(const ClockSnapshot& before, const ClockSnapshot& after, double area_ceiling) -> bool;
auto NeedsSecondCycle(const TimingWindow& endpoints, double target_ns) -> bool;
auto AcceptSkewBalance(const ClockSnapshot& before, const ClockSnapshot& after) -> bool;
auto AcceptAreaRecovery(const ClockSnapshot& before, const ClockSnapshot& after, double delay_baseline_ns) -> bool;
auto AcceptFinalAreaRecovery(const ClockSnapshot& before, const ClockSnapshot& after, double target_ns) -> bool;
auto ExcludeRefinementCulprits(std::vector<RecordedEdit>& edits, const ClockSnapshot& before, const ClockSnapshot& after, double allowed_latest_ns,
                               double allowed_skew_ns) -> void;

struct PlacementAndTiming
{
  std::unique_ptr<unified_cluster::ClusterRouting> routing;
  std::vector<unified_cluster::DriverMaster> masters;
  std::unordered_map<std::string, FastStaLibertyCell> fixed_cells;
  FastStaReceiverCellCache receiver_cells;
  ScopedElectricalLimits electrical_limits;
  std::unordered_set<std::string> balancing_cells;
  LocalEnvironment environment;
  std::optional<unified_cluster::TierTimingModel> timing;
};

struct DesignNetOwnership
{
  std::unordered_map<const Net*, std::size_t> net_owners;
  std::unordered_set<const Net*> source_nets;
};

auto BuildDesignNetOwnership(const Design& design) -> DesignNetOwnership;
auto ClockSlewLimitByEdge(const Config& config, const SdcClockData& constraints, const std::string& clock_name) -> std::array<double, 2>;

auto RejectUnavailableCheckpoint(const std::vector<ClockSnapshot>& retained, PlacementAndTiming& facts, std::unordered_set<std::string> old_balancing,
                                 std::string_view pass) -> std::optional<std::string>;

auto ReadClockSnapshot(const Design& design, const Clock& clock, Wrapper& wrapper, PlacementAndTiming& facts, const FastSTA& sta, FastStaContextId timing,
                       double slew_target_ns, const std::array<double, 2>& hard_slew_limit_by_edge_ns, const DesignNetOwnership* ownership = nullptr)
    -> std::optional<ClockSnapshot>;
auto ApplyLocalTree(Design& design, ClockLayout& layout, std::size_t clock_index, unsigned checkpoint, const LocalTree& tree,
                    std::unordered_set<std::string>& inserted_balancing) -> bool;

}  // namespace icts::unified_opt
