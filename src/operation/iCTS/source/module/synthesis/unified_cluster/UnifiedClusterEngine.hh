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
 * @file UnifiedClusterEngine.hh
 * @brief Standalone bottom-up clock clustering and topology construction.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "CellPlacement.hh"
#include "Point.hh"
#include "TierTimingModel.hh"
#include "TimedClockLoad.hh"
#include "synthesis/topology/Topology.hh"
#include "wire/ClockWireTechnology.hh"

namespace icts {
class Config;
class Wrapper;

namespace unified_cluster {

struct SourceTiming
{
  Point<int> point;
  Polarity polarity = Polarity::kNonInverted;
  double cap_limit_pf = 0.0;
  // Driver input slew for a Liberty source cell, output slew for an input port.
  EdgeValues slew_ns{};
  std::optional<EdgeValues> early_slew_ns = std::nullopt;
  std::optional<FastStaLibertyCell> liberty = std::nullopt;
  std::optional<std::vector<int32_t>> pin_layers = std::nullopt;
  ClockPinElectricalLimits electrical{};
};

struct UnifiedClusterInput
{
  // The load list covers the source fanout to be handed off with this build.
  // Other loads that must remain on this net need to be included in the list.
  Net* root_net = nullptr;
  std::vector<TimedClockLoad> loads;
  SourceTiming source;
  std::vector<DriverMaster> masters;
  ClockRouteSegmentRc route_rc;
  std::shared_ptr<const ClockWireOccupancyMap> occupancy = nullptr;
  std::shared_ptr<const ClockWireTechnology> technology = nullptr;
  ClockRouteObstructions obstructions;
  ClockRouteObstructions pin_access_obstructions{};
  CellPlacementEnvironment placement;
  unsigned max_fanout = 0U;
  std::size_t root_ignore_fanout = 0U;
  double max_cap_pf = 0.0;
  double max_slew_ns = 0.0;
  double target_skew_ns = 0.0;
  std::string object_name_prefix;
  double minimum_route_pitch_dbu = 1.0;
};

inline auto EffectiveRootMaxFanout(const UnifiedClusterInput& input) -> unsigned
{
  return input.root_ignore_fanout < input.max_fanout ? input.max_fanout - static_cast<unsigned>(input.root_ignore_fanout) : 0U;
}

struct UnifiedClusterMetrics
{
  double arrival_min_ns = 0.0;
  double arrival_max_ns = 0.0;
  EdgeValues edge_arrival_min_ns{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
  EdgeValues edge_arrival_max_ns{-std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
  double intrinsic_source_delay_ns = 0.0;
  double source_cell_delay_min_ns = 0.0;
  double source_cell_delay_max_ns = 0.0;
  double routed_wirelength_um = 0.0;
  double buffer_area_um2 = 0.0;
  std::vector<std::size_t> leaf_fanouts;
  std::vector<std::size_t> internal_fanouts;
  // Inserted cell depth at each original input, in input order.
  std::vector<std::size_t> depths;
  std::size_t terminal_count = 0U;
  std::size_t checked_net_count = 0U;
  std::size_t nearest_queries = 0U;
  std::size_t candidates_scored = 0U;
  bool used_final_buffer_level = false;

  [[nodiscard]] auto skewNs() const -> double
  {
    double best = -1.0;
    for (std::size_t edge = 0U; edge < edge_arrival_min_ns.size(); ++edge) {
      if (std::isfinite(edge_arrival_min_ns[edge]) && std::isfinite(edge_arrival_max_ns[edge])) {
        best = std::max({best, 0.0, edge_arrival_max_ns[edge] - edge_arrival_min_ns[edge]});
      }
    }
    if (best >= 0.0) {
      return best;
    }
    return std::max(0.0, arrival_max_ns - arrival_min_ns);
  }
};

struct DriverAnchorPullStats
{
  struct Counts
  {
    std::size_t offered = 0U;
    std::size_t accepted = 0U;
  };

  Counts leaf{};
  Counts trunk{};
  std::size_t no_legal_pose_or_larger_master = 0U;
  std::size_t leg_not_shorter = 0U;
  std::size_t partial_accepted = 0U;
  std::size_t hub_arrival_later = 0U;
  std::size_t hub_skew_wider = 0U;
  std::size_t hub_recentered = 0U;
  std::size_t not_pareto = 0U;
  std::size_t closure_guarded_hubs = 0U;
  double closure_guarded_wire_um = 0.0;
  double trunk_hub_wire_um = 0.0;

  auto operator+=(const DriverAnchorPullStats& other) -> DriverAnchorPullStats&
  {
    leaf.offered += other.leaf.offered;
    leaf.accepted += other.leaf.accepted;
    trunk.offered += other.trunk.offered;
    trunk.accepted += other.trunk.accepted;
    no_legal_pose_or_larger_master += other.no_legal_pose_or_larger_master;
    leg_not_shorter += other.leg_not_shorter;
    partial_accepted += other.partial_accepted;
    hub_arrival_later += other.hub_arrival_later;
    hub_skew_wider += other.hub_skew_wider;
    hub_recentered += other.hub_recentered;
    not_pareto += other.not_pareto;
    trunk_hub_wire_um += other.trunk_hub_wire_um;
    return *this;
  }
};

class UnifiedClusterEngine
{
 public:
  UnifiedClusterEngine() = delete;

  // Resolve design facts before invoking build. Downstream arrival and phase
  // for pre-existing subtrees are supplied by the caller's clock analysis.
  static auto prepare(Wrapper& wrapper, const Config& config, Net& root_net, std::span<const TimedClockLoad> loads, const EdgeValues& source_slew_ns,
                      const std::string& object_name_prefix, const ScopedElectricalLimits& limits, std::string_view clock_name, bool use_slew_target)
      -> std::optional<UnifiedClusterInput>;

  // On success the inserted nets own their terminal connections.
  // The caller connects root_input_pins to the root net.
  static auto build(const UnifiedClusterInput& input, UnifiedClusterMetrics* metrics = nullptr, DriverAnchorPullStats* clock_pulls = nullptr)
      -> Topology::Build;
};

}  // namespace unified_cluster
}  // namespace icts
