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

#include <array>

#include "Config.hpp"
#include "Database.hpp"

namespace ifp::mp {

std::string localPinSide(const CellMaster& master);

struct AdaptiveHaloPlan
{
  double row_height_um = 1.4;
  double track_pitch_um = 0.2;
  std::vector<std::string> signal_layers;
  double nonpin_halo_um = 0;
  std::string regime = "spacious";
  double spacing_um = 0;
  double pin_halo_ref_um = 0;
  double nonpin_seam_max_um = 0;
  double min_halo_um = 0.0;
  double user_scale = 1.0;      // Requested halo divided by the automatic mean.
  double nonpin_auto_um = 0.0;  // Unscaled, congestion-adjusted non-pin halo.
  double edge_inset_um = 0.0;
};

AdaptiveHaloPlan deriveAdaptiveHaloAndSpacing(const Database& database, const Config& config);
std::map<int32_t, PlanarRect> computeDynamicMacroHalos(const Database& database, const Config& config, const AdaptiveHaloPlan& plan);
std::vector<MacroRoutingBlockage> computeSoleLayerBlockages(const Database& database, const Config& config);

using Point = std::pair<double, double>;

struct AnalyticalPriorOptions
{
  int max_fanout = 100;
  int target_coarse_nodes = 1200;
  double spread_alpha = 0.15;
  int n_orth_bins = 8;
  bool align_d2_to_io = true;
};

std::map<std::string, Point> solveAnalyticalMacroPrior(const Database& database, const AnalyticalPriorOptions& options = {});

struct MacroTimingDepth
{
  int in_depth = 0;
  int out_depth = 0;
  int comb_cone = 0;
};

struct BoundaryAnchor
{
  std::string name;
  Point xy_um;
  int depth = 0;
  double weight = 1;
};

struct MacroConnectivity
{
  using Coupling = std::map<std::pair<std::string, std::string>, double>;
  Coupling shared;
  Coupling bidirectional_shared;
  Coupling dataflow_shared;
  std::map<std::string, MacroTimingDepth> macro_timing_depth;
  std::map<std::string, std::vector<BoundaryAnchor>> boundary_anchors;
  std::array<double, 4> boundary_die_um{};
};

MacroConnectivity extractMacroConnectivity(const Database& database, int max_fanout = 100, int boundary_depth = 16);

struct MPMacro
{
  int instance_idx = -1;
  std::string name;
  std::string master_name;
  double x = 0, y = 0, w = 0, h = 0;
  PlacementOrientation orient = PlacementOrientation::kN;
  std::string pin_side;
  std::string group_hint;

  double cx() const { return x + w / 2; }
  double cy() const { return y + h / 2; }
  double area() const { return w * h; }
  void copySlot(const MPMacro& slot)
  {
    x = slot.x;
    y = slot.y;
    orient = slot.orient;
  }
};

struct FixedObstacle
{
  std::string name;
  std::array<double, 4> body_um{};  // [xl, yl, xh, yh]
  std::array<double, 4> halo_um{};  // Absolute bounds including the body.
  bool has_halo = false;
};

struct DrcAwareOptions
{
  double spacing_um = 30.0;
  double halo_um = 15.0;
  double pin_halo_um = -1.0;
  std::array<double, 4> core_um{};
  std::array<double, 4> die_um{};
  bool has_die = false;
  double row_height_um = 1.4;
  double site_width_um = 0.2;
  double edge_inset_um = 0.0;
  bool spacing_explicit = false;
  const MacroConnectivity* connectivity = nullptr;
  std::vector<FixedObstacle> fixed_obstacles;
};

struct DrcAwareResult
{
  std::vector<MPMacro> macros;
  std::string strategy;
  int array_count = 0;
  double used_spacing_um = 0.0;
  int row_aligned_count = 0;
};

DrcAwareResult placeDrcAwareCornerGroups(const std::vector<MPMacro>& macros, const DrcAwareOptions& opts);
DrcAwareResult placeDrcAware(const std::vector<MPMacro>& macros, const DrcAwareOptions& opts);

}  // namespace ifp::mp
