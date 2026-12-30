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
#include <array>
#include <cmath>
#include <memory>
#include <numeric>
#include <optional>
#include <string_view>
#include <tuple>

#include "Config.hpp"
#include "Database.hpp"

namespace ifp::mp {

using Point = std::pair<double, double>;
using Ids = std::vector<int>;
using Box = std::array<double, 4>;
using Rows = std::vector<Ids>;
using Sides = std::array<Ids, 2>;
constexpr double kEps = 1e-6;
constexpr double kUsableTrackFraction = 0.50;

struct RoutingLayerInfo
{
  std::string name;
  Direction direction;
  double pitch_um = 0.0;
  double wire_width_um = 0.0;
  double resistance_per_sq = 0.0;
  double capacitance_per_sq_um = 0.0;
  double edge_capacitance_per_um = 0.0;
};

struct RoutingProfile
{
  std::vector<RoutingLayerInfo> interval_layers;
  std::vector<RoutingLayerInfo> capacity_layers;
  std::vector<std::string> unknown_h_layers;
  std::vector<std::string> unknown_v_layers;
  double track_pitch_um = 0.0;
  bool unknown_h = false, unknown_v = false;
};

struct AdaptiveHaloPlan
{
  double row_height_um = 0.0;
  double track_pitch_um = 0.0;
  std::vector<std::string> signal_layers;
  RoutingProfile routing;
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

struct MacroTimingDepth
{
  int in_depth = 0;
  int out_depth = 0;
};

enum class AnchorKind
{
  kPort,
  kFixedPad,
  kFixedMacro
};
using AnchorKey = std::pair<AnchorKind, std::string>;

struct BoundaryAnchor
{
  std::string name;
  Point xy_um;
  int depth = 0;
  double weight = 1;
  AnchorKind kind = AnchorKind::kPort;

  AnchorKey key() const { return {kind, name}; }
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

using Coupling = MacroConnectivity::Coupling;

struct MPMacro
{
  int instance_idx = -1;
  std::string name;
  std::string master_name;
  double x = 0, y = 0, w = 0, h = 0;
  PlacementOrientation orient = PlacementOrientation::kN;
  std::string pin_side;
  std::string group_hint;
  int pin_count = 0;
  double over_h_tracks_per_um = 0.0;
  double over_v_tracks_per_um = 0.0;
  bool unknown_over_h = false;
  bool unknown_over_v = false;
  bool sym_x = true;
  bool sym_y = true;
  bool sym_r90 = false;

  double cx() const { return x + w / 2; }
  double cy() const { return y + h / 2; }
  double area() const { return w * h; }
  void copySlot(const MPMacro& slot);
};

inline bool isOrientationAllowed(const MPMacro& macro, PlacementOrientation orient)
{
  switch (orient) {
    case PlacementOrientation::kN:
      return true;
    case PlacementOrientation::kFN:
      return macro.sym_y;
    case PlacementOrientation::kFS:
      return macro.sym_x;
    case PlacementOrientation::kS:
      return (macro.sym_x && macro.sym_y) || macro.sym_r90;
    case PlacementOrientation::kW:
    case PlacementOrientation::kE:
      return macro.sym_r90;
    case PlacementOrientation::kFW:
    case PlacementOrientation::kFE:
      return macro.sym_r90 && (macro.sym_x || macro.sym_y);
    default:
      return false;
  }
}

inline void MPMacro::copySlot(const MPMacro& slot)
{
  x = slot.x;
  y = slot.y;
  orient = isOrientationAllowed(*this, slot.orient) ? slot.orient : PlacementOrientation::kN;
}

using Macros = std::vector<MPMacro>;

struct FixedObstacle
{
  std::string name;
  Box body_um{};  // [xl, yl, xh, yh]
  Box halo_um{};  // Absolute bounds including the body.
  bool has_halo = false;
};

struct PlacementGrid
{
  int32_t dbu_per_um = 0;
  int32_t manufacturing_grid_dbu = 1;
};

struct BufferAccessContext;

struct BufferAccessMetrics
{
  double max_distance_um = 0.0;
  double p95_distance_um = 0.0;
  double excess = 0.0;
  int worst_macro_index = -1;
  int violating_count = 0;
  int band_count = 0;
  bool has_capacity = true;
};

struct DrcAwareOptions
{
  double spacing_um = -1.0;
  double halo_um = -1.0;
  double pin_halo_um = -1.0;
  Box core_um{};
  Box die_um{};
  bool has_die = false;
  double row_height_um = 0.0;
  double site_width_um = 0.0;
  double edge_inset_um = 0.0;
  std::optional<double> h_tracks_per_um, v_tracks_per_um;
  std::optional<double> buffer_reach_um;
  PlacementGrid grid;
  bool spacing_explicit = false;
  const MacroConnectivity* connectivity = nullptr;
  const BufferAccessContext* buffer_access = nullptr;
  std::vector<FixedObstacle> fixed_obstacles;
};

struct DrcAwareResult
{
  Macros macros;
  std::string strategy;
  int array_count = 0;
  double used_spacing_um = 0.0;
  int row_aligned_count = 0;
  std::vector<std::array<int32_t, 2>> coordinates_dbu;
};

struct InfeasiblePlacement : std::runtime_error
{
  using std::runtime_error::runtime_error;
};

inline bool isPeripheral(const CellMaster& master)
{
  return master.get_pad() || master.get_pad_filler() || master.get_spacer() || master.get_corner();
}

inline bool isMovableStdcell(const Instance& cell, const CellMaster& master)
{
  return cell.is_utilization_cell() && !cell.is_delete_instance() && !cell.get_macro() && !cell.get_fixed() && !cell.get_cover() && !master.get_block()
         && !isPeripheral(master);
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

inline double rounded(double value, double scale = 100)
{
  return std::nearbyint(value * scale) / scale;
}

inline double sizeKey(double value, const DrcAwareOptions& opts)
{
  // All 32-bit integer DBU sizes are exactly representable in double.
  return std::round(value * opts.grid.dbu_per_um);
}

inline double snapRowUp(double y, double yl, double row_h)
{
  return yl + std::ceil((y - yl - 1e-9) / row_h) * row_h;
}

inline double snapRowDown(double y, double yl, double row_h)
{
  return yl + std::floor((y - yl + 1e-9) / row_h) * row_h;
}

inline double snapRowNear(double y, double yl, double lo, double hi, double row_h)
{
  const double first = snapRowUp(lo, yl, row_h), last = snapRowDown(hi, yl, row_h);
  if (first > last) {
    return std::clamp(y, lo, std::max(lo, hi));
  }
  return std::clamp(yl + std::round((y - yl) / row_h) * row_h, first, last);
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
  const bool top = on_top_wall.value_or(macro.cy() >= (core[1] + core[3]) / 2);
  const bool right = on_right_wall.value_or(macro.cx() >= (core[0] + core[2]) / 2);
  const bool vertical = macro.pin_side == "bottom" || macro.pin_side == "top";
  const auto orient = orientPinToward(macro.pin_side, vertical ? (top ? "bottom" : "top") : (right ? "left" : "right"));
  if (isOrientationAllowed(macro, orient)) {
    return orient;
  }
  return isOrientationAllowed(macro, PlacementOrientation::kS) ? PlacementOrientation::kS : PlacementOrientation::kN;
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

struct EscapeMetrics
{
  double weighted_obs = 0, worst_obs = 0, height = 0;

  std::array<double, 3> rank() const { return {weighted_obs, worst_obs, height}; }
};

struct HierarchyGroup
{
  std::string module;
  std::vector<Ids> memories;
  Ids indices;
  double area = 0;
  double pins = 0.0;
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

std::string localPinSide(const CellMaster& master);
AdaptiveHaloPlan deriveAdaptiveHaloAndSpacing(const Database& database, const Config& config, const Core* sizing_core = nullptr);
void configureMacroSpacing(DrcAwareOptions& opts, const AdaptiveHaloPlan& plan, const Config& config);
int32_t minPGChannelWidth(const Database& database, const Config& config);
std::map<int32_t, PlanarRect> computeDynamicMacroHalos(const Database& database, const Config& config, const AdaptiveHaloPlan& plan);
std::vector<MacroRoutingBlockage> computeSoleLayerBlockages(const Database& database, const Config& config);
void populateMacroRoutingCapacities(const Database& database, const Config& config, const AdaptiveHaloPlan& plan, Macros& macros, DrcAwareOptions& opts);
std::shared_ptr<const BufferAccessContext> buildBufferAccessContext(const Database& database, const Config& config, const AdaptiveHaloPlan& plan,
                                                                    int32_t min_pg_channel_width_dbu, const Core* sizing_core = nullptr);
std::optional<double> resolveBufferReach(const Config& config, const AdaptiveHaloPlan& plan, std::string* source = nullptr);
BufferAccessMetrics evaluateBufferAccess(const Macros& placed, const BufferAccessContext& context, double reach_um, bool include_fixed = true);
BufferAccessMetrics evaluateBufferAccessOnRows(const Macros& placed, const std::vector<Row>& usable_rows, const Database& database,
                                               const BufferAccessContext& context, double reach_um, bool include_fixed = true);
BufferAccessMetrics evaluateCornerBufferAccess(const Layout& layout, const Macros& macros, const BufferAccessContext& context, Point anchor_origin_um,
                                               double reach_um);
MacroConnectivity prepareMacroPlacement(const Database& database, Macros& macros, const Box& core, double& solve_seconds);

DrcAwareResult placeDrcAwareCornerGroups(const Macros& macros, const DrcAwareOptions& opts);
DrcAwareResult placeDrcAware(const Macros& macros, const DrcAwareOptions& opts);
DrcAwareResult placeShelf(const Macros& macros, const DrcAwareOptions& opts);

Box bounds(const Macros& macros, const Ids& ids);
Point center(const Macros& macros, const Ids& ids);
Groups buildMacroGroups(const Macros& macros, const MacroConnectivity* connectivity);
Ids independentArray(const HierarchyGroup& group, const Macros& macros);
EscapeMetrics escapeScore(const Layout& layout, const Macros& macros);
std::vector<Layout> groupLayout(const HierarchyGroup& group, const Macros& macros, double width, double height, double spacing,
                                std::optional<double> h_tracks = std::nullopt, std::optional<double> v_tracks = std::nullopt,
                                const BufferAccessContext* buffer_access = nullptr, Point anchor_origin_um = {},
                                std::optional<double> buffer_reach_um = std::nullopt);
bool checkGeometry(const Macros& macros, const Box& core, double spacing, const std::vector<Box>& keepouts = {});
void validatePlacementInputs(const Macros& macros, const DrcAwareOptions& opts);
void finishPlacement(DrcAwareResult& result, const DrcAwareOptions& opts);
Coupling effectiveShared(const MacroConnectivity* connectivity, bool include_dataflow = true);
double coupling(const Coupling& weights, const std::string& first, const std::string& second);
PlacementPriors extractPlacementPriors(const Macros& macros, const Groups& groups, const Box& core, const std::vector<std::pair<int, double>>& anchors = {});
void optimizeIntraGroupSlots(Macros& macros, const Groups& groups, const DrcAwareOptions& opts, const PlacementPriors& priors);
void optimizeCornerGroupSlots(Macros& macros, const Groups& groups, Ids& assignment, const DrcAwareOptions& opts, const PlacementPriors& priors);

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

struct ArrayPitch
{
  double size, gap;
  int interval;
  double channel;
  int edge_limit;

  double gapBefore(int index) const { return index && index % interval == 0 ? channel : gap; }
  double gaps(int index, int count) const
  {
    int avenues = index / interval;
    // Outermost rows can only reach the next live band from one direction.
    if (edge_limit < interval) {
      const int tail = (count - 1) % interval + 1;
      avenues += index >= edge_limit;
      avenues += count > interval && tail > edge_limit && index >= count - edge_limit;
    }
    return index * gap + avenues * (channel - gap);
  }
  double offset(int index, int count) const { return index * size + gaps(index, count); }
  double span(int count) const { return offset(count - 1, count) + size; }
  ArrayPitch aligned(double pitch) const
  {
    auto align = [&](double space) { return snapRowUp(size + space, 0, pitch) - size; };
    return {size, align(gap), interval, align(channel), edge_limit};
  }
};

struct ArrayChannels
{
  double reach = 0;
  double gap_x = 0, gap_y = 0;

  ArrayPitch pitch(double size, double spacing, bool vertical) const
  {
    auto banks = [&](double distance) {
      const double count = std::floor(distance / std::max(1e-3, size + spacing));
      return reach > 0 ? static_cast<int>(std::clamp(count, 1.0, double(INT_MAX))) : INT_MAX;
    };
    const int interval = banks(1.5 * reach);
    return {size, spacing, interval, std::max(spacing, vertical ? gap_y : gap_x), vertical ? banks(reach) : interval};
  }
};

ArrayChannels arrayChannels(const DrcAwareOptions& opts);
Layout macroShelf(const std::vector<Point>& sizes, double limit, bool vertical, double spacing, const ArrayChannels& channels);

struct BayShape
{
  int rows = 0, cols = 0;
  bool split = false;
};

struct ArrayPlan
{
  struct Bay
  {
    int group = -1;
    Ids ids;
  };
  std::array<std::vector<Bay>, 2> bays;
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
  DrcAwareResult place(bool allow_unbuffered = true);

 private:
  const Macros& original;
  const DrcAwareOptions& opts;
  const double spacing, halo, xl, yl, xh, yh, width, height, avenue;
  const ArrayChannels channels;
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

  struct BayEval
  {
    double escape_ratio = 0.0;
    bool split_eligible = false;
  };

  double weight(const Ids& first, const Ids& second) const;
  Point preference(const Ids& ids, bool horizontal) const;
  std::array<double, 3> gravity(const Ids& ids) const;
  Ids collect(const Ids& gids) const;
  int prefixDepth(int first, int second) const;
  Ids chain(Ids ids) const;
  Rows orderArrayIntoRows(const Ids& ids, int cols, bool split) const;
  double deepArrayRowGap(int count, double bank_height, bool opposite_free = false) const;
  std::vector<double> pickEdgeArrayYs(int count, double bank_height, bool top, double gap) const;
  Point edgeXSpan(double band_lo, double band_hi) const;
  void trimWalls(double max_wall_w);
  void placeHorizontalBay(const Rows& rows, const std::vector<double>& coords, bool top, bool align_right, bool split, bool spread);
  bool chooseShapes(const ArrayPlan& plan, std::array<std::vector<BayShape>, 2>& shapes);
  bool tryBays(const ArrayPlan& plan, BayEval* eval = nullptr);
  bool tryShelf(const Layout& layout, double x, double y);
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
