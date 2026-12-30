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
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace icts {

// Owned LEF facts. Indices refer to physical routing-layer order, not IDB objects.
struct ClockWireRect
{
  int64_t xmin = 0;
  int64_t ymin = 0;
  int64_t xmax = 0;
  int64_t ymax = 0;

  auto operator==(const ClockWireRect&) const -> bool = default;
};

// Sweep along x for horizontal travel and y for vertical travel.
// Touching transverse edges remain legal wire tracks.
auto BuildClockWireBlockedSlabs(std::span<const ClockWireRect> boxes, bool across_x) -> std::vector<ClockWireRect>;

// Intersect the per-layer unions with the same transverse-edge semantics.
auto IntersectClockWireBlockedLayers(std::span<const std::span<const ClockWireRect>> layer_boxes, bool across_x) -> std::vector<ClockWireRect>;

// Preserve strict-interior membership of integer via sites on both axes.
auto BuildClockViaBlockedSlabs(std::span<const ClockWireRect> boxes) -> std::vector<ClockWireRect>;

struct ClockWirePinMetal
{
  int32_t layer_id = -1;
  ClockWireRect rect;
};

struct ClockWireFixedMetal
{
  std::string pin_name;
  std::string net_name;
  ClockWirePinMetal metal;
  std::string inst_name;
  // Only immutable placement objects constrain provisional CTS pin access.
  // Movable core-cell metal remains available for its own terminal geometry.
  bool hard_obstacle = true;
};

// The regions a clock wire of one direction cannot cross, one list per direction.
struct ClockRouteObstructions
{
  std::vector<ClockWireRect> vertical_blocked;
  std::vector<ClockWireRect> horizontal_blocked;
  std::vector<ClockWireRect> via_blocked;
  // Physical-only channel obstacles (same metal OBS, saturated bypass keepouts,
  // and ROUTEHALO, omitting placement-HALO channel pinching). Populated only
  // when placement-HALO pinching closed at least one additional channel.
  std::vector<ClockWireRect> physical_vertical_blocked;
  std::vector<ClockWireRect> physical_horizontal_blocked;
  bool has_placement_halo_pinch = false;
};

struct ClockWireTrack
{
  bool vertical = false;
  int64_t start_dbu = 0;
  int64_t pitch_dbu = 0;
  std::optional<int64_t> count;
};

struct ClockWireLayer
{
  std::string name;
  int32_t id = -1;
  uint32_t order = 0;
  bool horizontal = false;
  int32_t width_dbu = 0;
  double sheet_resistance_ohm = 0.0;
  double area_capacitance_pf_per_um2 = 0.0;
  double edge_capacitance_pf_per_um = 0.0;
  std::optional<double> sidewall_capacitance_pf_per_um = std::nullopt;
  std::optional<int32_t> spacing_dbu;
  std::optional<int32_t> thickness_dbu;
  std::optional<int32_t> height_dbu;
  std::vector<ClockWireTrack> tracks;
  bool macro_bypass_eligible = true;
  int32_t preferred_pitch_dbu = 0;
  bool clock_configured = false;
};

struct ClockWireVia
{
  std::string name;
  double resistance_ohm = 0.0;
  std::vector<ClockWireRect> bottom_metal;
  std::vector<ClockWireRect> top_metal;
  double capacitance_pf = 0.0;
};

struct ClockWireTechnology
{
  int32_t dbu_per_um = 0;
  std::size_t horizontal_layer = 0;
  std::size_t vertical_layer = 0;
  std::vector<ClockWireLayer> layers;
  // Entry i joins routing layers i and i+1; absence is not a zero-ohm via.
  std::vector<std::optional<ClockWireVia>> vias;
  std::optional<uint32_t> clock_stack_top_order = std::nullopt;
};

struct ClockWireOccupancy
{
  double horizontal = 0.0;
  double vertical = 0.0;

  [[nodiscard]] auto forDirection(bool is_horizontal) const -> double { return is_horizontal ? horizontal : vertical; }
};

class ClockWireOccupancyMap
{
 public:
  static auto build(const ClockWireRect& die, std::span<const ClockWireRect> signal_bounds, const ClockWireTechnology& technology,
                    std::optional<uint32_t> signal_anchor_order = std::nullopt, std::span<const ClockWirePinMetal> obstructions = {}, int workers = 1)
      -> std::optional<ClockWireOccupancyMap>;
  [[nodiscard]] auto querySegmentOccupancy(const ClockWireRect& segment) const -> ClockWireOccupancy;

 private:
  ClockWireOccupancyMap(const ClockWireRect& die, int columns, int rows);

  ClockWireRect _die;
  int _columns;
  int _rows;
  std::vector<ClockWireOccupancy> _tiles;
};

struct ClockWireCouplingLayer
{
  double area_capacitance_pf_per_um2 = 0.0;
  double edge_capacitance_pf_per_um = 0.0;
  double sidewall_capacitance_pf_per_um = 0.0;
  bool horizontal = false;
  std::optional<bool> above_horizontal;

  auto operator==(const ClockWireCouplingLayer&) const -> bool = default;
};

struct ClockWireCoupling
{
  double vertical_pf;
  double coplanar_pf;

  [[nodiscard]] auto physicalPf() const -> double { return vertical_pf + coplanar_pf; }
};

auto DescribeClockWireCoupling(const ClockWireTechnology& technology, std::size_t index) -> ClockWireCouplingLayer;
auto MeasureClockWireCoupling(const ClockWireCouplingLayer& layer, const ClockWireOccupancy& occupancy, long double area_um2, long double perimeter_um)
    -> ClockWireCoupling;

}  // namespace icts
