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

#include <algorithm>
#include <cmath>
#include <numeric>
#include <optional>
#include <string_view>
#include <tuple>

#include "MPModel.hpp"

namespace ifp::mp {
using Macros = std::vector<MPMacro>;
using Ids = std::vector<int>;
using Box = std::array<double, 4>;
using Coupling = MacroConnectivity::Coupling;
constexpr double kEps = 1e-6;

inline bool isPeripheral(const CellMaster& master)
{
  return master.get_pad() || master.get_pad_filler() || master.get_spacer() || master.get_corner();
}

inline bool outsideCore(const Instance& cell, const Core& core)
{
  const auto& body = cell.get_bounding_rect();
  return (cell.get_placed() || cell.get_fixed())
         && (body.get_ur_x() <= core.get_ll_x() || body.get_ll_x() >= core.get_ur_x() || body.get_ur_y() <= core.get_ll_y()
             || body.get_ll_y() >= core.get_ur_y());
}

inline Point orientPoint(Point local, double width, double height, PlacementOrientation orient)
{
  const auto [local_x, local_y] = local;
  switch (orient) {
    case PlacementOrientation::kS:
      return {width - local_x, height - local_y};
    case PlacementOrientation::kFS:
      return {local_x, height - local_y};
    case PlacementOrientation::kFN:
      return {width - local_x, local_y};
    case PlacementOrientation::kW:
      return {height - local_y, local_x};
    case PlacementOrientation::kE:
      return {local_y, width - local_x};
    case PlacementOrientation::kFW:
      return {local_y, local_x};
    case PlacementOrientation::kFE:
      return {height - local_y, width - local_x};
    default:
      return local;
  }
}

inline bool boxesOverlap(const Box& a, const Box& b)
{
  return a[0] < b[2] - kEps && b[0] < a[2] - kEps && a[1] < b[3] - kEps && b[1] < a[3] - kEps;
}

inline Box obstacleKeepout(const FixedObstacle& obs, double spacing, double own_margin)
{
  Box k{obs.body_um[0] - spacing, obs.body_um[1] - spacing, obs.body_um[2] + spacing, obs.body_um[3] + spacing};
  if (obs.has_halo) {
    const double m = std::min(spacing, own_margin);
    k[0] = std::min(k[0], obs.halo_um[0] - m);
    k[1] = std::min(k[1], obs.halo_um[1] - m);
    k[2] = std::max(k[2], obs.halo_um[2] + m);
    k[3] = std::max(k[3], obs.halo_um[3] + m);
  }
  return k;
}

inline std::vector<Box> obstacleKeepouts(const DrcAwareOptions& opts)
{
  const double own = std::max(opts.halo_um, opts.pin_halo_um);
  std::vector<Box> result;
  result.reserve(opts.fixed_obstacles.size());
  for (const auto& obs : opts.fixed_obstacles) {
    result.push_back(obstacleKeepout(obs, opts.spacing_um, own));
  }
  return result;
}

// Axis selects the span direction (0: X, 1: Y); band limits apply perpendicular to it.
inline std::vector<Point> freeSpans(const std::vector<Box>& blocked, int axis, double lo, double hi, double band_lo, double band_hi)
{
  std::vector<Point> cuts, spans;
  const int cross = 1 - axis;
  for (const auto& box : blocked) {
    if (box[cross] < band_hi - kEps && box[cross + 2] > band_lo + kEps && box[axis] < hi && box[axis + 2] > lo) {
      cuts.emplace_back(box[axis], box[axis + 2]);
    }
  }
  std::sort(cuts.begin(), cuts.end());
  for (auto [start, end] : cuts) {
    if (start > lo + kEps) {
      spans.emplace_back(lo, start);
    }
    lo = std::max(lo, end);
  }
  if (hi > lo + kEps) {
    spans.emplace_back(lo, hi);
  }
  return spans;
}

inline Point largestFreeSpan(const std::vector<Box>& blocked, int axis, double lo, double hi, double band_lo, double band_hi)
{
  Point best{lo, lo};
  for (auto span : freeSpans(blocked, axis, lo, hi, band_lo, band_hi)) {
    if (span.second - span.first > best.second - best.first) {
      best = span;
    }
  }
  return best;
}

struct InfeasiblePlacement : std::runtime_error
{
  using std::runtime_error::runtime_error;
};

inline double rounded(double value, double scale = 100)
{
  return std::nearbyint(value * scale) / scale;
}

inline double snap(double value)
{
  return rounded(value, 1000);
}

inline double snapUp(double value)
{
  return std::ceil(value * 1000 - 1e-9) / 1000;
}

inline double snapDn(double value)
{
  return std::floor(value * 1000 + 1e-9) / 1000;
}

inline double snapRowUp(double y, double yl, double row_h)
{
  return snap(yl + std::ceil((y - yl - 1e-9) / row_h) * row_h);
}

inline double snapRowDown(double y, double yl, double row_h)
{
  return snap(yl + std::floor((y - yl + 1e-9) / row_h) * row_h);
}

inline double snapRowNear(double y, double yl, double lo, double hi, double row_h)
{
  const double first = snapRowUp(lo, yl, row_h), last = snapRowDown(hi, yl, row_h);
  if (first > last) {
    return std::clamp(y, lo, std::max(lo, hi));
  }
  return std::clamp(snap(yl + std::round((y - yl) / row_h) * row_h), first, last);
}

inline double snapSiteNear(double x, double xl, double lo, double hi, double site_w)
{
  return snapRowNear(x, xl, lo, hi, site_w);
}

inline PlacementOrientation orientPinToward(std::string_view local_pin_side, std::string_view desired_dir)
{
  if ((local_pin_side == "bottom" && desired_dir == "top") || (local_pin_side == "top" && desired_dir == "bottom")) {
    return PlacementOrientation::kFS;
  }
  if ((local_pin_side == "left" && desired_dir == "right") || (local_pin_side == "right" && desired_dir == "left")) {
    return PlacementOrientation::kFN;
  }
  return PlacementOrientation::kN;
}

inline PlacementOrientation orientMacroInward(const MPMacro& macro, const Box& core, std::optional<bool> on_top_wall = {},
                                              std::optional<bool> on_right_wall = {})
{
  if (macro.pin_side == "bottom" || macro.pin_side == "top") {
    const bool top = on_top_wall.value_or(macro.cy() >= (core[1] + core[3]) / 2);
    return orientPinToward(macro.pin_side, top ? "bottom" : "top");
  }
  const bool right = on_right_wall.value_or(macro.cx() >= (core[0] + core[2]) / 2);
  return orientPinToward(macro.pin_side, right ? "left" : "right");
}

inline Ids sequence(int count)
{
  Ids indices(count);
  std::iota(indices.begin(), indices.end(), 0);
  return indices;
}

template <class Container, class Key>
void sortBy(Container& items, Key key)
{
  std::stable_sort(items.begin(), items.end(), [&](const auto& first, const auto& second) { return key(first) < key(second); });
}

template <class Container, class Key>
const auto& minimumBy(const Container& items, Key key)
{
  return *std::min_element(items.begin(), items.end(), [&](const auto& first, const auto& second) { return key(first) < key(second); });
}

struct Layout
{
  double width = 0, height = 0;
  std::map<int, Point> positions;
};

inline Point shapeScore(const Layout& layout)
{
  const double span = layout.width + layout.height;
  return {span * span / 4, layout.width * layout.height};
}

struct HierarchyGroup
{
  std::string module;
  std::vector<Ids> memories;
  Ids indices;
  double area = 0;
  Box bounds{};
  Point center{};
  bool clustered = false;
};

using Groups = std::vector<HierarchyGroup>;

struct PlacementPriors
{
  std::vector<Point> raw, relative;
  std::map<std::string, double> macro_y;

  explicit operator bool() const { return !raw.empty(); }
};

Box bounds(const Macros& macros, const Ids& ids);
Point center(const Macros& macros, const Ids& ids);
Groups hierarchyGroups(const Macros& macros);
Groups buildMacroGroups(const Macros& macros, const MacroConnectivity* connectivity);
Ids independentArray(const HierarchyGroup& group, const Macros& macros);
std::vector<Layout> shelfLayouts(std::vector<Layout> blocks, double spacing);
std::array<double, 3> escapeScore(const Layout& layout, const Macros& macros);
std::vector<Layout> groupLayout(const HierarchyGroup& group, const Macros& macros, double width, double height, double spacing);
bool checkGeometry(const Macros& macros, const Box& core, double spacing, const std::vector<Box>& keepouts = {});
void orientCrossingGroups(Macros& macros, const Groups& groups, const Box& core);
void finishPlacement(DrcAwareResult& result, const DrcAwareOptions& opts);
DrcAwareResult placeShelf(const Macros& macros, const DrcAwareOptions& opts);
Coupling effectiveShared(const MacroConnectivity* connectivity, bool include_dataflow = true);
double coupling(const Coupling& weights, const std::string& first, const std::string& second);
Point groupTimingScore(const Ids& ids, const Macros& macros, const MacroConnectivity* connectivity);
PlacementPriors extractPlacementPriors(const Macros& macros, const Groups& groups, const Box& core, const std::vector<std::pair<int, double>>& anchors = {});
void optimizeIntraGroupSlots(Macros& macros, const Groups& groups, const MacroConnectivity* connectivity, const PlacementPriors& priors);
void optimizeCornerGroupSlots(Macros& macros, const Groups& groups, Ids& assignment, const DrcAwareOptions& opts, const PlacementPriors& priors);

using Rows = std::vector<Ids>;
using Sides = std::array<Ids, 2>;

struct Wall
{
  double low = 0, high = 0;
  bool open_bottom = false, open_top = false;

  double available(double spacing) const { return std::max(0., high - low - (2 - open_bottom - open_top) * spacing); }
};

struct Block
{
  int group, bottom, top;
  Ids attached;
  bool attach_top = false;
};

using Blocks = std::vector<Block>;

struct BayShape
{
  int rows = 0, cols = 0;
  bool split = false;
};

struct ArrayPlan
{
  Sides edges;
  Ids overflow;
  std::string strategy;
};

struct ChannelCandidate
{
  Macros items;
  Ids order;
  bool reversed;
};

class ArrayPerimeter
{
 public:
  ArrayPerimeter(const Macros& macros, const DrcAwareOptions& options);
  ArrayPerimeter(const ArrayPerimeter&) = delete;
  ArrayPerimeter& operator=(const ArrayPerimeter&) = delete;
  DrcAwareResult place();

 private:
  const Macros& original;
  const DrcAwareOptions& opts;
  const double spacing, halo, xl, yl, xh, yh, width, height, avenue;
  const std::vector<Box> keepouts;
  Groups groups;
  Coupling shared;
  PlacementPriors priors;
  Ids arrays, others, subs;
  Rows banks, extras;
  DrcAwareResult result;
  Macros& items = result.macros;
  std::array<Wall, 2> walls;
  Ids placed;

  double weight(const Ids& first, const Ids& second) const;
  Point preference(const Ids& ids, bool horizontal) const;
  std::array<double, 3> gravity(const Ids& ids) const;
  Ids collect(const Ids& gids) const;
  int prefixDepth(int first, int second) const;
  Ids cluster(const std::map<int, double>& widths) const;
  Ids chain(Ids ids) const;
  Rows orderArrayIntoRows(int group, int cols, bool split) const;
  double deepArrayRowGap(int count, double bank_height) const;
  std::vector<double> pickEdgeArrayYs(int count, double bank_height, bool top, double gap) const;
  Point edgeXSpan(double band_lo, double band_hi) const;
  void trimWalls(double max_wall_w);
  void placeHorizontalBay(const Rows& rows, const std::vector<double>& coords, bool top, bool align_right, bool split, bool spread);
  bool chooseShapes(const Sides& edges, std::vector<BayShape>& shapes);
  bool tryBays(const ArrayPlan& plan);
  bool promoteWide(const Ids& targets, bool top, const Ids& opposing, Ids& spill, int& side);
  bool placeWallArray(int group, int side);
  Blocks buildBlocks(int group, const Ids& ids, int parent = -1, bool inward = false) const;
  double blockHeight(const Block& block) const { return items[block.bottom].h + (block.top < 0 ? 0 : spacing + items[block.top].h); }
  bool placeBlocks(const Blocks& blocks, int side);
  bool distribute(const Sides& edges);
  std::vector<ChannelCandidate> channelCandidates() const;
  std::optional<ChannelCandidate> selectChannelCandidate() const;
  bool selectDrcAwareDualArray();
};

}  // namespace ifp::mp
