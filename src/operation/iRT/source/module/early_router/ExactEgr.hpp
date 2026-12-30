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

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "Utilization.hpp"

namespace irt {

constexpr int16_t kExactEgrTrackUnit = 2;  // 0.5-track fixed-point unit for bit-exact reversibility.

enum class ExactEgrNetStatus : int8_t
{
  kRouted = 0,
  kCoincident = 1,
  kFailed = 2,
  kUnrouted = 3,
  kExcluded = 4,
};

enum class ExactEgrObstacleClass : uint8_t
{
  kPdn = 0,
  kMacroObs = 1,
  kBlockage = 2,
  kPreroute = 3,
};

struct ExactEgrBBox
{
  int32_t xl = 0;
  int32_t yl = 0;
  int32_t xh = 0;
  int32_t yh = 0;
};

struct ExactEgrTrackGridSpec
{
  bool horizontal = false;  // true: Y tracks (horizontal wires), false: X tracks (vertical wires)
  int32_t start = 0;
  int32_t pitch = 0;
  int32_t count = 0;
};

struct ExactEgrLayerSpec
{
  std::string name;
  bool horizontal = false;
  int32_t pitch = 0;
  int32_t min_width = 0;
  int32_t spacing = 0;
  int32_t track_offset = 0;
  std::vector<ExactEgrTrackGridSpec> track_grids;
};

struct ExactEgrObstacleSpec
{
  int32_t layer = 0;  // 0-based index into all routing layers.
  int32_t xl = 0;
  int32_t yl = 0;
  int32_t xh = 0;
  int32_t yh = 0;
  ExactEgrObstacleClass obs_class = ExactEgrObstacleClass::kMacroObs;
};

struct ExactEgrCellSpec
{
  int32_t cell_id = 0;
  int32_t xl = 0;
  int32_t yl = 0;
  int32_t xh = 0;
  int32_t yh = 0;
  int16_t blockage_units = 0;  // Bottom-layer blockage in kExactEgrTrackUnit.
};

struct ExactEgrLayerRect
{
  int8_t layer = 0;
  int32_t xl = 0;
  int32_t yl = 0;
  int32_t xh = 0;
  int32_t yh = 0;
};

struct ExactEgrFixedVia
{
  int32_t x_dbu = 0;
  int32_t y_dbu = 0;
  int8_t bottom_layer = 0;
  int8_t top_layer = 0;
  ExactEgrBBox bottom_box;
  ExactEgrBBox top_box;
  bool has_boxes = false;
};

struct ExactEgrPinSpec
{
  std::string name;
  int32_t x_dbu = 0;
  int32_t y_dbu = 0;
  int8_t physical_layer = 0;
  bool is_driver = false;
  bool is_macro_pin = false;
  bool is_io_pin = false;
  std::vector<ExactEgrLayerRect> shapes{};  // Optional pin copper rects for prerouted nets.
  ExactEgrBBox access_box{};
  bool has_access_box = false;
};

struct ExactEgrNetSpec
{
  int32_t net_id = -1;
  std::string name;
  bool is_clock = false;
  bool has_fixed_preroute = false;
  bool is_fixed_routed = false;
  bool is_complete_preroute = false;
  bool has_unsupported_fixed_geometry = false;
  bool has_approximate_fixed_geometry = false;
  uint8_t track_demand_units = static_cast<uint8_t>(kExactEgrTrackUnit);  // 2 = 1x width, 4 = 2x NDR.
  int8_t min_layer = -1;                                                  // -1 uses session default.
  int8_t max_layer = -1;                                                  // -1 uses session default.
  float criticality = 0.0f;                                               // [0, 1] timing criticality.
  std::vector<ExactEgrPinSpec> pins;
  std::vector<ExactEgrLayerRect> fixed_metal_rects;
  std::vector<ExactEgrFixedVia> fixed_vias;
};

struct ExactEgrDesignSpec
{
  int32_t micron_dbu = 1000;
  ExactEgrBBox die;
  int32_t row_ll_x = 0;
  int32_t row_ll_y = 0;
  int32_t row_height = 0;
  std::vector<ExactEgrLayerSpec> layers;  // All routing layers in bottom-to-top order.
  std::vector<ExactEgrObstacleSpec> static_obstacles;
  std::vector<ExactEgrCellSpec> cells;
  std::vector<ExactEgrNetSpec> nets;
};

struct ExactEgrConfig
{
  int32_t gcell_row_mult = 2;
  std::string bottom_routing_layer;
  std::string top_routing_layer;
  bool skip_bottom_layer = true;
  bool route_clock_nets = true;
  bool respect_routed_wires = false;
  int32_t num_threads = 0;
  int32_t parallel_min_nets = 64;
  int32_t wave_batch_size = 2048;

  // Topology & detour guardrails.
  int32_t flute_accuracy = 3;
  int32_t giant_net_threshold = 100;
  int32_t max_routable_signal_fanout = 4096;  // 0 disables automatic exclusion of ultra-high-fanout signal nets.
  int32_t reroute_rounds = 2;
  int32_t max_detour_offset = 4;
  double max_detour_length_ratio = 0.25;
  int32_t macro_astar_margin = 16;
  int32_t max_straight_split_gcells = 24;

  // Supply and congestion cost parameters.
  static constexpr double kDefaultUnitWireCost = 1.0;
  static constexpr double kDefaultCostWeight = 10.0;
  static constexpr double kDefaultCongestionHotspotRatio = 0.90;
  static constexpr double kDefaultViaBaseCost = 4.0;
  static constexpr int16_t kDefaultViaDemandUnits = 1;  // 0.5 track in kExactEgrTrackUnit.
  static constexpr double kDefaultLayerBalanceWeight = 8.0;
  static constexpr double kDefaultLayerBalanceStartUtil = 0.55;
  static constexpr double kDefaultLayerBalanceFullUtil = 0.80;
  static constexpr double kDefaultClockLayerBalanceWeight = 5.0;
  static constexpr double kDefaultClockUpperTargetUtil = 0.75;
  static constexpr int32_t kDefaultClockBalanceMinGcells = 4;

  double global_supply_scale = 0.90;
  bool enable_pin_access_blockage = true;  // Static initial pin-to-track blockage projection.
  double bottom_layer_reserve_ratio = 0.0;
  double unit_wire_cost = kDefaultUnitWireCost;
  double cost_weight = kDefaultCostWeight;
  double congestion_hotspot_ratio = kDefaultCongestionHotspotRatio;
  double via_base_cost = kDefaultViaBaseCost;
  int16_t via_demand_units = kDefaultViaDemandUnits;  // 0 disables via demand.
  bool enable_layer_balance = true;
  double layer_balance_weight = kDefaultLayerBalanceWeight;
  double layer_balance_start_util = kDefaultLayerBalanceStartUtil;
  double layer_balance_full_util = kDefaultLayerBalanceFullUtil;
  double clock_layer_balance_weight = kDefaultClockLayerBalanceWeight;
  double clock_upper_target_util = kDefaultClockUpperTargetUtil;
  int32_t clock_balance_min_gcells = kDefaultClockBalanceMinGcells;
  double criticality_upper_layer_bonus = 0.0;  // Upper-layer cost bonus for timing-critical nets.
  std::vector<double> layer_pref;              // Per-active-layer cost bias.

  // Maximum length of a local wrong-way jog in bottom active track pitches. Nonpositive disables it.
  double max_bottom_layer_wrong_way_pitches = 2.0;
};

// Choose the pin routing layer minimizing vertical via distance to [bot_layer, top_layer].
// Inside the active range: prefer the lowest layer; below: highest; above: lowest.
inline bool isBetterPinRoutingLayer(int32_t cand, int32_t best, int32_t bot_layer, int32_t top_layer)
{
  if (best < 0) {
    return true;
  }
  auto distToRange = [&](int32_t layer) -> int32_t {
    if (layer < bot_layer) {
      return bot_layer - layer;
    }
    if (layer > top_layer) {
      return layer - top_layer;
    }
    return 0;
  };
  const int32_t dc = distToRange(cand);
  const int32_t db = distToRange(best);
  if (dc != db) {
    return dc < db;
  }
  return (cand < bot_layer) ? (cand > best) : (cand < best);
}

struct ExactEgrBuildOptions
{
  std::vector<int32_t> excluded_net_ids;
  std::vector<std::string> excluded_net_names;
  std::unordered_map<int32_t, float> net_criticality;
  std::unordered_map<int32_t, uint8_t> net_track_demand_units;
  std::unordered_map<int32_t, int8_t> net_min_layer;
  std::unordered_map<int32_t, int8_t> net_max_layer;
};

struct ExactEgrNetUpdate
{
  int32_t net_id = -1;
  std::string name;
  bool is_clock = false;
  bool is_excluded = false;
  uint8_t track_demand_units = static_cast<uint8_t>(kExactEgrTrackUnit);
  int8_t min_layer = -1;
  int8_t max_layer = -1;
  float criticality = 0.0f;
  std::vector<ExactEgrPinSpec> pins;
};

struct ExactEgrCellDelta
{
  int32_t cell_id = 0;
  bool has_old = false;
  ExactEgrBBox old_box;
  int16_t old_blockage_units = 0;
  bool has_new = false;
  ExactEgrBBox new_box;
  int16_t new_blockage_units = 0;
};

struct ExactEgrRouteVertex
{
  int32_t x_dbu = 0;
  int32_t y_dbu = 0;
  int8_t layer = 0;
};

struct ExactEgrRouteEdge
{
  int32_t from = 0;
  int32_t to = 0;
  int8_t kind = 0;  // 0 = wire, 1 = adjacent-layer via.
};

struct ExactEgrRoutePin
{
  std::string name;
  int32_t x_dbu = 0;
  int32_t y_dbu = 0;
  int16_t gx = 0;
  int16_t gy = 0;
  int8_t physical_layer = 0;
  int8_t access_layer = 0;
  int32_t vertex_idx = -1;
  bool is_driver = false;
};

struct ExactEgrGridSeg
{
  uint16_t gx1 = 0;
  uint16_t gy1 = 0;
  uint16_t gx2 = 0;
  uint16_t gy2 = 0;
  int8_t active_layer = 0;
  uint8_t is_horizontal = 0;
};

struct ExactEgrGridVia
{
  uint16_t gx = 0;
  uint16_t gy = 0;
  int8_t active_layer = 0;  // Pass-through active layer pierced by a stacked via.
};

struct ExactEgrNetRoute
{
  int32_t net_id = -1;
  std::string name;
  ExactEgrNetStatus status = ExactEgrNetStatus::kUnrouted;
  bool is_clock = false;
  bool is_giant = false;
  uint8_t track_demand_units = static_cast<uint8_t>(kExactEgrTrackUnit);
  uint64_t dirty_epoch = 0;
  std::vector<ExactEgrRouteVertex> vertices;
  std::vector<ExactEgrRouteEdge> edges;
  std::vector<ExactEgrRoutePin> pins;
  std::vector<ExactEgrGridSeg> grid_segs;
  std::vector<ExactEgrGridVia> grid_vias;
};

struct ExactEgrNetRouteView
{
  int32_t net_id = -1;
  std::string name;
  ExactEgrNetStatus status = ExactEgrNetStatus::kUnrouted;
  bool is_clock = false;
  bool is_giant = false;
  uint64_t dirty_epoch = 0;
  const ExactEgrRouteVertex* vertices = nullptr;
  int32_t num_vertices = 0;
  const ExactEgrRouteEdge* edges = nullptr;
  int32_t num_edges = 0;
  std::vector<ExactEgrRoutePin> pins;
};

struct ExactEgrSummary
{
  int32_t nx = 0;
  int32_t ny = 0;
  int32_t num_all_layers = 0;
  int32_t num_active_layers = 0;
  int32_t bottom_active_layer = 0;
  int32_t top_active_layer = 0;
  int32_t total_nets = 0;
  int32_t routed_nets = 0;
  int32_t single_gcell_nets = 0;
  int32_t clock_nets_routed = 0;
  int32_t clock_nets_prerouted = 0;
  int32_t excluded_nets = 0;
  int32_t complete_preroute_nets = 0;
  int32_t partial_preroute_nets = 0;
  double partial_fixed_tree_wl_um = 0.0;
  double partial_gap_wl_um = 0.0;
  int64_t partial_fixed_tree_vias = 0;
  int64_t partial_gap_vias = 0;
  int32_t approximate_fixed_geometry_nets = 0;
  int32_t unsupported_fixed_geometry_nets = 0;
  int32_t giant_signal_nets = 0;
  int32_t high_fanout_warning_nets = 0;
  int32_t max_signal_fanout = 0;
  int32_t overflow_edges = 0;
  int32_t overflow_nets = 0;
  double total_overflow_tracks = 0.0;
  double max_edge_util = 0.0;
  double total_wirelength_um = 0.0;
  std::vector<double> layer_wirelength_um;  // Size num_all_layers.
  int64_t total_vias = 0;
  std::vector<int64_t> cut_via_counts;  // Wire-to-wire vias per cut layer, size max(0, num_all_layers - 1).
  int64_t pin_access_vias = 0;
  std::vector<int64_t> access_cut_via_counts;  // Pin physical->access vias per cut layer.
  double init_ms = 0.0;
  double build_ms = 0.0;
  double route2d_ms = 0.0;
  double layer3d_ms = 0.0;
  double geom_ms = 0.0;
};

struct ExactEgrApplyStats
{
  uint64_t new_epoch = 0;
  int32_t removed_nets = 0;
  int32_t upserted_nets = 0;
  int32_t same_gcell_fastpath_hits = 0;
  int32_t rerouted_nets = 0;
  int32_t cell_deltas_applied = 0;
  bool used_parallel = false;
  double elapsed_ms = 0.0;
};

struct ExactEgrCongestionLayerView
{
  int32_t full_layer_idx = 0;
  std::string layer_name;
  bool horizontal = false;
  int32_t dim_x = 0;  // H: nx - 1, V: nx
  int32_t dim_y = 0;  // H: ny,     V: ny - 1
  std::vector<float> util;
  std::vector<float> overflow_tracks;
  std::vector<float> usable_tracks;
  std::vector<float> usage_tracks;
};

struct ExactEgrCongestionView
{
  int32_t nx = 0;
  int32_t ny = 0;
  int32_t overflow_edges = 0;
  double total_overflow_tracks = 0.0;
  double max_util = 0.0;
  std::vector<ExactEgrCongestionLayerView> layers;
};

struct ExactEgrRepairStats
{
  uint64_t new_epoch = 0;
  int32_t candidate_nets = 0;
  int32_t rerouted_nets = 0;
  double overflow_before = 0.0;
  double overflow_after = 0.0;
  double elapsed_ms = 0.0;
};

struct ExactEgrGridInfo
{
  int32_t micron_dbu = 1000;
  int32_t nx = 0;
  int32_t ny = 0;
  int32_t row_height = 0;
  int32_t gcell_row_mult = 2;
  int32_t bottom_active_layer = 0;
  int32_t top_active_layer = 0;
  std::vector<int32_t> x_edges;
  std::vector<int32_t> y_edges;
  std::vector<std::string> all_layer_names;
  std::vector<bool> all_layer_horizontal;
};

class ExactEgrSession;

// Lightweight borrowed view, valid only while the owning ExactEgrSession is alive and unmutated.
// Queries after a grid mutation throw std::logic_error. Create a new sampler after each mutation.
// Builds exact SelfUsageDelta once for exclude_net_id (>= 0) so multi-segment nets avoid O(N^2).
class ExactEgrUtilizationSampler
{
 public:
  ~ExactEgrUtilizationSampler();
  ExactEgrUtilizationSampler(const ExactEgrUtilizationSampler&) = delete;
  ExactEgrUtilizationSampler& operator=(const ExactEgrUtilizationSampler&) = delete;
  ExactEgrUtilizationSampler(ExactEgrUtilizationSampler&&) noexcept;
  ExactEgrUtilizationSampler& operator=(ExactEgrUtilizationSampler&&) noexcept;

  // Diagnostic point sample (zero length) or length-weighted mean over the in-grid segment.
  // Physical RC integration is nonlinear and must use visitSegment() for each GCell contribution.
  [[nodiscard]] ieda::routing::Utilization sampleSegment(int32_t full_layer_idx, int32_t x1_dbu, int32_t y1_dbu, int32_t x2_dbu, int32_t y2_dbu) const;

  // Piecewise physical-length traversal: invokes fn(double length_um, ieda::routing::Utilization u)
  // for each positive-length GCell overlap along the Manhattan segment.
  template <typename Fn>
  void visitSegment(int32_t full_layer_idx, int32_t x1_dbu, int32_t y1_dbu, int32_t x2_dbu, int32_t y2_dbu, Fn&& fn) const
  {
    auto adapter = [&fn](double len_um, ieda::routing::Utilization u) { fn(len_um, u); };
    auto trampoline = [](void* ctx, double len_um, ieda::routing::Utilization u) { (*static_cast<decltype(adapter)*>(ctx))(len_um, u); };
    visitSegmentRaw(full_layer_idx, x1_dbu, y1_dbu, x2_dbu, y2_dbu, trampoline, &adapter);
  }

 private:
  friend class ExactEgrSession;
  struct Impl;
  explicit ExactEgrUtilizationSampler(std::unique_ptr<Impl> impl) noexcept;
  void visitSegmentRaw(int32_t full_layer_idx, int32_t x1_dbu, int32_t y1_dbu, int32_t x2_dbu, int32_t y2_dbu,
                       void (*cb)(void*, double, ieda::routing::Utilization), void* ctx) const;
  std::unique_ptr<Impl> _impl;
};

class ExactEgrSession
{
 public:
  ExactEgrSession();
  ~ExactEgrSession();
  ExactEgrSession(const ExactEgrSession&) = delete;
  ExactEgrSession& operator=(const ExactEgrSession&) = delete;
  ExactEgrSession(ExactEgrSession&&) noexcept;
  ExactEgrSession& operator=(ExactEgrSession&&) noexcept;

  // Construct a session from the active iDB design or an explicit design specification.
  static ExactEgrDesignSpec extractSpecFromIdb(const ExactEgrConfig& cfg = {});
  static std::unique_ptr<ExactEgrSession> fromIdb(const ExactEgrConfig& cfg = {});
  static std::unique_ptr<ExactEgrSession> fromSpec(const ExactEgrDesignSpec& spec, const ExactEgrConfig& cfg = {});

  // Run initial 3D global routing.
  ExactEgrSummary buildInitial(const ExactEgrBuildOptions& opts = {});

  // Apply incremental net and cell blockage updates.
  ExactEgrApplyStats applyChanges(const std::vector<int32_t>& remove_net_ids, const std::vector<ExactEgrNetUpdate>& upsert_nets,
                                  const std::vector<ExactEgrCellDelta>* cell_deltas = nullptr);

  // Thread-safe read-only candidate trial routing.
  std::vector<ExactEgrNetRoute> trialRouteNets(const std::vector<ExactEgrNetUpdate>& candidates) const;

  ExactEgrNetRouteView getNetRoute(int32_t net_id) const;
  std::vector<int32_t> dirtyNetIds(uint64_t since_epoch) const;
  uint64_t currentEpoch() const;
  int32_t numNets() const;
  const ExactEgrGridInfo& gridInfo() const;

  // Query per-layer edge utilization and overflow within an optional ROI.
  ExactEgrCongestionView queryCongestion(const ExactEgrBBox* roi = nullptr) const;

  // Zero-copy read-only utilization sampling for PreRoute RC estimation.
  [[nodiscard]] ExactEgrUtilizationSampler makeUtilizationSampler(int32_t exclude_net_id = -1) const;
  [[nodiscard]] ieda::routing::Utilization sampleSegmentUtilization(int32_t full_layer_idx, int32_t x1_dbu, int32_t y1_dbu, int32_t x2_dbu, int32_t y2_dbu,
                                                                    int32_t exclude_net_id = -1) const;

  // Reroute overflowing nets intersecting the given ROI.
  // If `pre_repair_routes_out` is non-null, appends each candidate net's pre-repair route
  // before mutating it so transaction callers can journal collateral rollback state.
  ExactEgrRepairStats repairLocalOverflow(const ExactEgrBBox& roi, int32_t max_nets = 256,
                                          std::vector<ExactEgrNetRoute>* pre_repair_routes_out = nullptr);

  // Recompute grid usage from committed routes and verify zero drift.
  bool verifyUsageZeroDrift(int64_t* max_abs_diff = nullptr, int32_t* negative_edges = nullptr) const;

  std::vector<int16_t> usageSnapshot() const;

  // Export full internal route record for exact rollback snapshots.
  ExactEgrNetRoute exportNetRoute(int32_t net_id) const;

  // Bit-exact restore of saved routes and removal of nets created after snapshot.
  bool restoreNetRoutes(const std::vector<ExactEgrNetRoute>& saved_routes,
                        const std::vector<int32_t>& remove_net_ids);

  // Fast read-only congestion and demand checksum queries.
  double totalOverflowTracks() const;
  float cellOverflowAt(int32_t x_dbu, int32_t y_dbu) const;
  uint64_t usageChecksum() const;

 private:
  friend class ExactEgrUtilizationSampler;
  struct Impl;
  std::unique_ptr<Impl> _impl;
};

}  // namespace irt
