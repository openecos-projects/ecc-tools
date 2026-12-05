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
/** @file ClockEvalState.hh @brief Bind unpublished synthesis geometry to a Tier-2 checkpoint. */
#pragma once

#include <array>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ClockTreeModel.hh"
#include "FastSTA.hh"
#include "FastSTALiberty.hh"

namespace icts {
class Clock;
class Design;
class ClockLayout;
class Config;
class Net;
class Wrapper;
}  // namespace icts

namespace icts::optimization {

struct Electrical
{
  std::size_t cap = 0;
  std::size_t slew = 0;
  std::size_t fanout = 0;
  std::vector<NodeId> violating_nodes;

  [[nodiscard]] auto total() const -> std::size_t { return cap + slew + fanout; }
};

struct ClockEvalState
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
  std::vector<ClockPathBudget> clock_paths;
};

auto AcceptAreaBudgetedDelayReduction(const ClockEvalState& before, const ClockEvalState& after, double area_ceiling) -> bool;
auto ExceedsSkewTarget(const TimingWindow& endpoints, double target_ns) -> bool;
auto AcceptSkewBalance(const ClockEvalState& before, const ClockEvalState& after) -> bool;
auto AcceptAreaRecovery(const ClockEvalState& before, const ClockEvalState& after, double delay_baseline_ns) -> bool;
auto AcceptFinalAreaRecovery(const ClockEvalState& before, const ClockEvalState& after, double target_ns) -> bool;
auto ExcludeRefinementCulprits(std::vector<ClockTreeEdit>& edits, const ClockEvalState& before, const ClockEvalState& after, double allowed_latest_ns,
                               double allowed_skew_ns) -> void;

struct ClockOptContext
{
  std::unique_ptr<icts::RouteEstimator> routing;
  std::vector<icts::DriverMaster> masters;
  std::unordered_map<std::string, FastStaLibertyCell> fixed_cells;
  FastStaReceiverCellCache receiver_cells;
  ScopedElectricalLimits electrical_limits;
  std::unordered_set<std::string> balancing_cells;
  ClockOptEnv environment;
  std::optional<icts::StageTimingModel> timing;
  std::unordered_map<std::string, double> unbuffered_port_cap_ceilings;
  std::map<std::pair<std::string, std::string>, FastStaClockPathLimits> path_limits;
};

struct DesignNetOwnership
{
  std::unordered_map<const Net*, std::size_t> net_owners;
  std::unordered_set<const Net*> source_nets;
};

auto BuildDesignNetOwnership(const Design& design) -> DesignNetOwnership;
auto ClockSlewLimitByEdge(const Config& config, const SdcClockData& constraints, const std::string& clock_name) -> std::array<double, 2>;

auto RejectUnavailableCheckpoint(const std::vector<ClockEvalState>& retained, ClockOptContext& facts, std::unordered_set<std::string> old_balancing,
                                 std::string_view checkpoint_name) -> std::optional<std::string>;

auto EvaluateClockState(const Design& design, const Clock& clock, Wrapper& wrapper, ClockOptContext& facts, const FastSTA& sta, FastStaContextId timing,
                        double slew_target_ns, const std::array<double, 2>& hard_slew_limit_by_edge_ns, const DesignNetOwnership* ownership = nullptr)
    -> std::optional<ClockEvalState>;
auto ApplyClockTreeEdits(Design& design, ClockLayout& layout, std::size_t clock_index, unsigned checkpoint, const ClockTreeModel& tree,
                         std::unordered_set<std::string>& inserted_balancing) -> bool;

}  // namespace icts::optimization
