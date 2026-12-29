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
 * @file ClusterSynthesizer.hh
 * @brief Standalone bottom-up clock clustering and topology construction.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Point.hh"
#include "design/CellPlacement.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/model/ClockBuildResult.hh"
#include "synthesis/model/ClockLoad.hh"
#include "synthesis/model/StageTimingModel.hh"
#include "wire/ClockWireTechnology.hh"

namespace icts {
class Config;
class RouteEstimator;
class Wrapper;

namespace clustering {

struct SourceTiming
{
  Point<int> point;
  Polarity polarity = Polarity::kNonInverted;
  double cap_limit_pf = 0.0;
  // Driver input slew for a Liberty source cell, output slew for an input port.
  EdgeValues slew_ns{};
  std::optional<EdgeValues> input_limit_ns = std::nullopt;
  std::optional<EdgeValues> early_slew_ns = std::nullopt;
  std::optional<FastStaLibertyCell> liberty = std::nullopt;
  std::optional<std::vector<int32_t>> pin_layers = std::nullopt;
  ClockPinElectricalLimits electrical{};
  bool default_port_cap_budget = false;
  bool preserved_cell = false;
  bool feeds_parent_region = false;
  std::size_t enclosing_generated_depth = 0U;
};

struct ClusterPhysicalFacts
{
  ClockRouteSegmentRc route_rc;
  std::shared_ptr<const ClockWireOccupancyMap> occupancy;
  std::shared_ptr<const ClockWireTechnology> technology;
  ClockRouteObstructions obstructions;
  ClockRouteObstructions pin_access_obstructions;
  double minimum_route_pitch_dbu;
  std::shared_ptr<const RouteEstimator> routing;
  std::string statistics_dir{};
};

struct ClusterPreparation
{
  ClockPlacementCache& placement;
  std::shared_ptr<const ClusterPhysicalFacts>& physical;
  std::array<std::optional<std::vector<DriverMaster>>, 2U> masters;
  std::array<std::shared_ptr<const StageTimingModel>, 2U> timing;
  std::array<std::shared_ptr<const std::vector<Rect<int>>>, 2U> macro_escape_obstacles;
};

auto CollectMacroEscapeObstacles(const CellPlacementEnvironment& placement, const StageTimingModel& timing) -> std::vector<Rect<int>>;

struct ClusterSynthInput
{
  // The load list covers the source fanout to be handed off with this build.
  // Other loads that must remain on this net need to be included in the list.
  Net* root_net = nullptr;
  std::vector<ClockLoad> loads;
  SourceTiming source;
  std::vector<DriverMaster> masters;
  ClockRouteSegmentRc route_rc;
  std::shared_ptr<const ClockWireOccupancyMap> occupancy = nullptr;
  std::shared_ptr<const ClockWireTechnology> technology = nullptr;
  ClockRouteObstructions obstructions;
  ClockRouteObstructions pin_access_obstructions{};
  CellPlacementEnvironment placement;
  std::shared_ptr<const CellPlacementEnvironment> shared_placement;
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> prepared_placement;
  // Topology search uses trial anchors. Commit real sites only after both
  // adjacent nets are known, with the same fixed rows as the edit engine.
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> occupied_placement;
  std::shared_ptr<const std::vector<Rect<int>>> macro_escape_obstacles;
  std::shared_ptr<const StageTimingModel> timing;
  bool concise = false;
  bool defer_connections = false;
  bool report_failure = true;
  bool align_boundary_latency = true;
  bool single_gate_tier = false;
  // Given the late reference load, identify its timed early counterparts.
  // The original clock graph belongs to the builder's timing snapshot.
  std::function<std::vector<bool>(std::span<const ClockLoad>, std::size_t)> timed_early_loads;
  std::shared_ptr<const ClusterPhysicalFacts> physical;
  [[nodiscard]] auto routeObstructions() const -> const ClockRouteObstructions& { return physical ? physical->obstructions : obstructions; }
  [[nodiscard]] auto placementEnvironment() const -> const CellPlacementEnvironment& { return shared_placement ? *shared_placement : placement; }
  unsigned max_fanout = 0U;
  std::size_t root_ignore_fanout = 0U;
  double max_cap_pf = 0.0;
  double max_slew_ns = 0.0;
  // Unclipped design ceiling used to distinguish a clock target from an electrical limit.
  std::optional<double> design_slew_ns = std::nullopt;
  double target_skew_ns = 0.0;
  std::string object_name_prefix;
  double minimum_route_pitch_dbu = 1.0;
};

inline auto EffectiveRootMaxFanout(const ClusterSynthInput& input) -> unsigned
{
  return input.root_ignore_fanout < input.max_fanout ? input.max_fanout - static_cast<unsigned>(input.root_ignore_fanout) : 0U;
}

struct ClusterSynthMetrics
{
  double arrival_min_ns = 0.0;
  double arrival_max_ns = 0.0;
  double weighted_arrival_sum_ns = 0.0;
  double switching_energy_pj = 0.0;
  EdgeValues edge_arrival_min_ns{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
  EdgeValues edge_arrival_max_ns{-std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
  double intrinsic_source_delay_ns = 0.0;
  double source_slew_ns = 0.0;
  double source_cell_delay_min_ns = 0.0;
  double source_cell_delay_max_ns = 0.0;
  EdgeValues source_cell_late_delay_ns{};
  bool source_inverts = false;
  double routed_wirelength_um = 0.0;
  double source_wirelength_um = 0.0;
  double source_load_pf = 0.0;
  double pin_access_crossing_um = 0.0;
  std::size_t pin_access_crossed_nets = 0U;
  double buffer_area_um2 = 0.0;
  std::vector<std::size_t> leaf_fanouts;
  std::vector<std::size_t> internal_fanouts;
  // Inserted cell depth at each original input, in input order.
  std::vector<std::size_t> depths;
  std::size_t max_path_depth = 0U;
  std::size_t max_generated_depth = 0U;
  std::size_t terminal_count = 0U;
  std::size_t boundary_delay_stages = 0U;
  std::size_t checked_net_count = 0U;
  std::size_t nearest_queries = 0U;
  std::size_t candidates_scored = 0U;
  std::size_t ascent_rounds = 0U;
  std::size_t first_zeno_round = 0U;  // One-based, or zero if the guard never fired.
  std::size_t max_zeno_hops = 0U;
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
  std::size_t closure_protected_hubs = 0U;
  double closure_protected_wire_um = 0.0;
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

class ClusterSynthesizer
{
 public:
  ClusterSynthesizer() = delete;

  // Resolve design facts before invoking build. Downstream arrival and phase
  // for existing branches are supplied by the caller's clock analysis.
  static auto prepare(Wrapper& wrapper, const Config& config, Net& root_net, std::span<const ClockLoad> loads, const EdgeValues& source_slew_ns,
                      const std::string& object_name_prefix, const ScopedElectricalLimits& limits, std::string_view clock_name, bool use_slew_target,
                      ClusterPreparation* cache = nullptr, std::string* diagnostic = nullptr) -> std::optional<ClusterSynthInput>;

  static auto directClosure(const ClusterSynthInput& input, const RouteEstimator& routing) -> std::optional<ClusterSynthMetrics>;

  // On success the inserted nets own their terminal connections.
  // The caller connects root_input_pins to the root net.
  static auto build(const ClusterSynthInput& input, ClusterSynthMetrics* metrics = nullptr, DriverAnchorPullStats* clock_pulls = nullptr) -> ClockBuildResult;
};

}  // namespace clustering
}  // namespace icts
