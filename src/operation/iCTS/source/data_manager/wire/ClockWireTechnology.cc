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
#include "ClockWireTechnology.hh"

#include <algorithm>
#include <array>
#include <boost/polygon/polygon.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

namespace icts {
namespace {

namespace bp = boost::polygon;

constexpr int kLongAxisTiles = 32;

struct TileAxis
{
  int64_t low;
  int64_t high;
  int count;

  [[nodiscard]] auto scaled(int64_t coordinate) const -> long double
  {
    return (static_cast<long double>(coordinate) - low) * count / (static_cast<long double>(high) - low);
  }

  [[nodiscard]] auto range(int64_t first, int64_t last) const -> std::pair<int, int>
  {
    const auto start = std::clamp(scaled(first), 0.0L, static_cast<long double>(count));
    const auto end = std::clamp(scaled(last), 0.0L, static_cast<long double>(count));
    const int begin_bin = std::min(count - 1, static_cast<int>(start));
    return {begin_bin, std::max(begin_bin, static_cast<int>(std::ceil(end)) - 1)};
  }

  [[nodiscard]] auto tileOverlap(int64_t first, int64_t last, int tile) const -> long double
  {
    return std::max(0.0L, std::min(scaled(last), static_cast<long double>(tile + 1)) - std::max(scaled(first), static_cast<long double>(tile)));
  }

  [[nodiscard]] auto fraction(int64_t first, int64_t last, int tile) const -> long double
  {
    if (first == last) {
      return first >= low && first <= high ? 1.0L : 0.0L;
    }
    return tileOverlap(first, last, tile) / (scaled(last) - scaled(first));
  }
};

auto tileIndex(int column, int row, int columns) -> std::size_t
{
  return static_cast<std::size_t>(row) * static_cast<std::size_t>(columns) + static_cast<std::size_t>(column);
}

auto addLayerCapacity(std::span<ClockWireOccupancy> capacity, const TileAxis& x_axis, const TileAxis& y_axis, const ClockWireLayer& layer, double tracks_um,
                      std::span<const ClockWirePinMetal> obstructions) -> void
{
  bp::polygon_90_set_data<int64_t> obstruction_union;
  for (const auto& [id, rect] : obstructions) {
    if (id == layer.id && rect.xmin < rect.xmax && rect.ymin < rect.ymax) {
      obstruction_union.insert(bp::rectangle_data<int64_t>(rect.xmin, rect.ymin, rect.xmax, rect.ymax));
    }
  }
  // The union decomposes into non-overlapping rectangles. Their clipped tile
  // areas add directly, including when a tile edge falls between DBUs.
  std::vector<bp::rectangle_data<int64_t>> rects;
  obstruction_union.get_rectangles(rects);
  std::vector<long double> blocked_fraction(capacity.size());
  for (const auto& rect : rects) {
    const auto [min_column, max_column] = x_axis.range(bp::xl(rect), bp::xh(rect));
    const auto [min_row, max_row] = y_axis.range(bp::yl(rect), bp::yh(rect));
    for (int row = min_row; row <= max_row; ++row) {
      const auto height = y_axis.tileOverlap(bp::yl(rect), bp::yh(rect), row);
      for (int col = min_column; col <= max_column; ++col) {
        blocked_fraction[tileIndex(col, row, x_axis.count)] += height * x_axis.tileOverlap(bp::xl(rect), bp::xh(rect), col);
      }
    }
  }
  for (std::size_t i = 0; i < capacity.size(); ++i) {
    auto& tracks = layer.horizontal ? capacity[i].horizontal : capacity[i].vertical;
    tracks += tracks_um * static_cast<double>(std::max(0.0L, 1.0L - blocked_fraction[i]));
  }
}

using WireBoxes = std::span<const ClockWireRect>;
using SlabSet = bp::polygon_90_set_data<int64_t>;
using SlabRect = bp::rectangle_data<int64_t>;

auto validBox(const ClockWireRect& box) -> bool
{
  return box.xmin < box.xmax && box.ymin < box.ymax;
}

// Extreme coordinates use order-preserving ranks so the open-edge encoding
// and Boost's sweep coordinates stay within the signed range.
class SlabCoordinates
{
 public:
  explicit SlabCoordinates(std::span<const WireBoxes> layers)
  {
    constexpr auto limit = std::numeric_limits<int64_t>::max() / 8;
    const auto needs_ranks
        = [](const ClockWireRect& box) -> bool { return validBox(box) && (box.xmin < -limit || box.ymin < -limit || box.xmax > limit || box.ymax > limit); };
    if (std::ranges::none_of(layers, [&](WireBoxes boxes) -> bool { return std::ranges::any_of(boxes, needs_ranks); })) {
      return;
    }
    for (const auto boxes : layers) {
      for (const auto& box : boxes) {
        if (validBox(box)) {
          _coordinates.insert(_coordinates.end(), {box.xmin, box.ymin, box.xmax, box.ymax});
        }
      }
    }
    std::ranges::sort(_coordinates);
    const auto duplicates = std::ranges::unique(_coordinates);
    _coordinates.erase(duplicates.begin(), duplicates.end());
  }

  [[nodiscard]] auto encode(int64_t coordinate) const -> int64_t
  {
    return _coordinates.empty() ? coordinate : std::ranges::lower_bound(_coordinates, coordinate) - _coordinates.begin();
  }

  [[nodiscard]] auto decode(int64_t coordinate) const -> int64_t
  {
    return _coordinates.empty() ? coordinate : _coordinates[static_cast<std::size_t>(coordinate)];
  }

 private:
  std::vector<int64_t> _coordinates;
};

auto layerSlabSet(WireBoxes boxes, const SlabCoordinates& coordinates, bool across_x, bool open_transverse) -> SlabSet
{
  SlabSet result(across_x ? bp::VERTICAL : bp::HORIZONTAL);
  for (const auto& box : boxes) {
    if (!validBox(box)) {
      continue;
    }
    ClockWireRect encoded{coordinates.encode(box.xmin), coordinates.encode(box.ymin), coordinates.encode(box.xmax), coordinates.encode(box.ymax)};
    if (open_transverse) {
      // Separate touching transverse faces while retaining overlapping and
      // one-DBU intervals. Along the run axis, adjacent boxes may join.
      auto& low = across_x ? encoded.ymin : encoded.xmin;
      auto& high = across_x ? encoded.ymax : encoded.xmax;
      low = 4 * low + 1;
      high = 4 * high - 1;
    }
    result.insert(SlabRect(encoded.xmin, encoded.ymin, encoded.xmax, encoded.ymax));
  }
  return result;
}

auto intersectSlabs(std::span<const WireBoxes> layers, bool across_x, bool open_transverse) -> std::vector<ClockWireRect>
{
  using namespace boost::polygon::operators;
  if (layers.empty()) {
    return {};
  }
  const SlabCoordinates coordinates(layers);
  auto common = layerSlabSet(layers.front(), coordinates, across_x, open_transverse);
  for (const auto boxes : layers.subspan(1)) {
    if (common.empty()) {
      return {};
    }
    common &= layerSlabSet(boxes, coordinates, across_x, open_transverse);
  }

  std::vector<SlabRect> rects;
  common.get_rectangles(rects, across_x ? bp::VERTICAL : bp::HORIZONTAL);
  std::vector<ClockWireRect> slabs;
  slabs.reserve(rects.size());
  for (const auto& rect : rects) {
    ClockWireRect slab{bp::xl(rect), bp::yl(rect), bp::xh(rect), bp::yh(rect)};
    if (open_transverse) {
      auto& low = across_x ? slab.ymin : slab.xmin;
      auto& high = across_x ? slab.ymax : slab.xmax;
      low = (low - 1) / 4;
      high = (high + 1) / 4;
    }
    slabs.push_back({coordinates.decode(slab.xmin), coordinates.decode(slab.ymin), coordinates.decode(slab.xmax), coordinates.decode(slab.ymax)});
  }
  // Preserve sweep order: starting run coordinate, then transverse interval.
  std::ranges::sort(slabs, {}, [across_x](const ClockWireRect& slab) -> std::tuple<int64_t, int64_t, int64_t> {
    return across_x ? std::tuple{slab.xmin, slab.ymin, slab.ymax} : std::tuple{slab.ymin, slab.xmin, slab.xmax};
  });
  return slabs;
}

}  // namespace

auto BuildClockWireBlockedSlabs(std::span<const ClockWireRect> boxes, bool across_x) -> std::vector<ClockWireRect>
{
  return IntersectClockWireBlockedLayers(std::array{boxes}, across_x);
}

auto IntersectClockWireBlockedLayers(std::span<const std::span<const ClockWireRect>> layer_boxes, bool across_x) -> std::vector<ClockWireRect>
{
  return intersectSlabs(layer_boxes, across_x, true);
}

auto BuildClockViaBlockedSlabs(std::span<const ClockWireRect> boxes) -> std::vector<ClockWireRect>
{
  // Encode open via keepouts as half-open cells containing the integer
  // sites [lo + 1, hi) on both axes, then restore strict-interior bounds.
  std::vector<ClockWireRect> cells;
  cells.reserve(boxes.size());
  for (const auto& box : boxes) {
    if (validBox(box) && box.xmin + 1 < box.xmax && box.ymin + 1 < box.ymax) {
      cells.push_back({box.xmin + 1, box.ymin + 1, box.xmax, box.ymax});
    }
  }
  auto slabs = intersectSlabs(std::array{WireBoxes{cells}}, true, false);
  for (auto& slab : slabs) {
    --slab.xmin;
    --slab.ymin;
  }
  return slabs;
}

ClockWireOccupancyMap::ClockWireOccupancyMap(const ClockWireRect& die, int columns, int rows)
    : _die(die), _columns(columns), _rows(rows), _tiles(static_cast<std::size_t>(columns) * static_cast<std::size_t>(rows))
{
}

auto ClockWireOccupancyMap::build(const ClockWireRect& die, std::span<const ClockWireRect> signal_bounds, const ClockWireTechnology& technology,
                                  std::optional<uint32_t> signal_anchor_order, std::span<const ClockWirePinMetal> obstructions)
    -> std::optional<ClockWireOccupancyMap>
{
  if (technology.dbu_per_um <= 0 || die.xmin >= die.xmax || die.ymin >= die.ymax) {
    return std::nullopt;
  }
  const auto width = static_cast<double>(die.xmax - die.xmin) / technology.dbu_per_um;
  const auto height = static_cast<double>(die.ymax - die.ymin) / technology.dbu_per_um;
  const auto longest = std::max(width, height);
  const auto count = [longest](double span) -> int { return std::max(1, static_cast<int>(std::lround(kLongAxisTiles * span / longest))); };
  const TileAxis x_axis{die.xmin, die.xmax, count(width)};
  const TileAxis y_axis{die.ymin, die.ymax, count(height)};
  ClockWireOccupancyMap map(die, x_axis.count, y_axis.count);
  bool has_demand = false;
  for (const auto& bounds : signal_bounds) {
    const auto dx = static_cast<double>(bounds.xmax - bounds.xmin) / technology.dbu_per_um;
    const auto dy = static_cast<double>(bounds.ymax - bounds.ymin) / technology.dbu_per_um;
    if (dx < 0.0 || dy < 0.0 || (dx == 0.0 && dy == 0.0)) {
      continue;
    }
    const auto [min_column, max_column] = x_axis.range(bounds.xmin, bounds.xmax);
    const auto [min_row, max_row] = y_axis.range(bounds.ymin, bounds.ymax);
    for (int row = min_row; row <= max_row; ++row) {
      const auto y_fraction = y_axis.fraction(bounds.ymin, bounds.ymax, row);
      for (int column = min_column; column <= max_column; ++column) {
        const auto weight = static_cast<double>(y_fraction * x_axis.fraction(bounds.xmin, bounds.xmax, column));
        auto& tile = map._tiles[tileIndex(column, row, x_axis.count)];
        tile.horizontal += dx * weight;
        tile.vertical += dy * weight;
        has_demand = has_demand || weight > 0.0;
      }
    }
  }
  if (!has_demand) {
    return std::nullopt;
  }
  const double tile_area = (width / x_axis.count) * (height / y_axis.count);
  std::vector<ClockWireOccupancy> capacity(map._tiles.size());
  for (const auto& layer : technology.layers) {
    const bool in_stack = !technology.clock_stack_top_order || layer.order <= *technology.clock_stack_top_order || layer.macro_bypass_eligible;
    if (in_stack && layer.preferred_pitch_dbu > 0 && (!signal_anchor_order || layer.order >= *signal_anchor_order)) {
      const double tracks_um = tile_area * technology.dbu_per_um / layer.preferred_pitch_dbu;
      addLayerCapacity(capacity, x_axis, y_axis, layer, tracks_um, obstructions);
    }
  }
  const auto occupancy = [](double demand_um, double capacity_um) -> double {
    return demand_um >= capacity_um ? static_cast<double>(demand_um > 0.0) : demand_um / capacity_um;
  };
  for (std::size_t i = 0; i < map._tiles.size(); ++i) {
    auto& tile = map._tiles[i];
    tile.horizontal = occupancy(tile.horizontal, capacity[i].horizontal);
    tile.vertical = occupancy(tile.vertical, capacity[i].vertical);
  }
  return map;
}

auto ClockWireOccupancyMap::querySegmentOccupancy(const ClockWireRect& segment) const -> ClockWireOccupancy
{
  const TileAxis x_axis{_die.xmin, _die.xmax, _columns};
  const TileAxis y_axis{_die.ymin, _die.ymax, _rows};
  const auto [min_column, max_column] = x_axis.range(segment.xmin, segment.xmax);
  const auto [min_row, max_row] = y_axis.range(segment.ymin, segment.ymax);
  const auto make_fraction = [](const TileAxis& axis, int64_t low, int64_t high) {
    const auto first = axis.scaled(low);
    const auto last = axis.scaled(high);
    const bool point = low == high;
    const bool point_in_die = point && low >= axis.low && low <= axis.high;
    return [first, last, point, point_in_die](int tile) -> long double {
      if (point) {
        return point_in_die ? 1.0L : 0.0L;
      }
      return std::max(0.0L, std::min(last, static_cast<long double>(tile + 1)) - std::max(first, static_cast<long double>(tile))) / (last - first);
    };
  };
  const auto x_fraction = make_fraction(x_axis, segment.xmin, segment.xmax);
  const auto y_fraction = make_fraction(y_axis, segment.ymin, segment.ymax);
  // Clock capacitance reports depend on the original row-major, weighted
  // additions. Factor out coordinate scaling while preserving that order.
  ClockWireOccupancy result;
  for (int row = min_row; row <= max_row; ++row) {
    const auto y_weight = y_fraction(row);
    for (int column = min_column; column <= max_column; ++column) {
      const auto weight = static_cast<double>(y_weight * x_fraction(column));
      const auto& tile = _tiles[tileIndex(column, row, _columns)];
      result.horizontal += tile.horizontal * weight;
      result.vertical += tile.vertical * weight;
    }
  }
  return result;
}

auto DescribeClockWireCoupling(const ClockWireTechnology& technology, std::size_t index) -> ClockWireCouplingLayer
{
  const auto& layer = technology.layers.at(index);
  const auto spacing = layer.spacing_dbu.value_or(0);
  const auto height = layer.height_dbu.value_or(0);
  const auto thickness = layer.thickness_dbu.value_or(0);
  const auto sidewall = height > 0 && thickness > 0 && spacing > 0 ? layer.area_capacitance_pf_per_um2 * (static_cast<double>(height) / technology.dbu_per_um)
                                                                         * (static_cast<double>(thickness) / spacing)
                                                                   : layer.edge_capacitance_pf_per_um;
  return {.area_capacitance_pf_per_um2 = layer.area_capacitance_pf_per_um2,
          .edge_capacitance_pf_per_um = layer.edge_capacitance_pf_per_um,
          .sidewall_capacitance_pf_per_um = sidewall,
          .horizontal = layer.horizontal,
          .above_horizontal = index + 1 < technology.layers.size() ? std::optional{technology.layers[index + 1].horizontal} : std::nullopt};
}

auto MeasureClockWireCoupling(const ClockWireCouplingLayer& layer, const ClockWireOccupancy& occupancy, long double area_um2, long double perimeter_um)
    -> ClockWireCoupling
{
  const auto area_cap = static_cast<double>(area_um2 * layer.area_capacitance_pf_per_um2);
  // The base area capacitance already accounts for the bottom face.
  return {.vertical_pf = layer.above_horizontal ? occupancy.forDirection(*layer.above_horizontal) * area_cap : 0.0,
          .coplanar_pf = occupancy.forDirection(layer.horizontal) * static_cast<double>(perimeter_um * layer.sidewall_capacitance_pf_per_um)};
}

}  // namespace icts
