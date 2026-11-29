// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <stdexcept>
#include <unordered_map>

#include "PlaceSession.h"
#include "RTInterface.hpp"
#include "adapters/irt/RTInterfaceEccdb.h"
#include "geometry/PhysicalDesignService.h"
#include "session/ChipSession.h"

namespace eccdb {
namespace {

class RoutingRun
{
 public:
  explicit RoutingRun(DatabaseContext& db)
  {
    auto pattern = (std::filesystem::temp_directory_path() / "eccdb-egr-XXXXXX").string();
    const auto* directory = ::mkdtemp(pattern.data());
    if (!directory)
      throw std::runtime_error("cannot create early-router scratch directory");
    path = directory;
    try {
      adapters::bindRtSource(RTI, &db);
    } catch (...) {
      std::filesystem::remove_all(path);
      throw;
    }
  }

  ~RoutingRun()
  {
    RTI.abortRT();
    adapters::bindRtSource(RTI, static_cast<DatabaseContext*>(nullptr));
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }

  std::string path;
};

double overlap(double low, double high, double other_low, double other_high)
{
  return std::max(0.0, std::min(high, other_high) - std::max(low, other_low));
}

}  // namespace

void PlaceSession::buildRoutability(PlaceTable& t)
{
  const PhysicalDesignService physical(_db->context());
  const Rect core = physical.coreBounds();
  const int nx = _options.grid_x, ny = _options.grid_y;
  if (nx <= 0 || ny <= 0 || !core.hasArea())
    throw std::invalid_argument("invalid placement routing grid");
  const double dx = std::ceil(static_cast<double>(core.width()) / nx);
  const double dy = std::ceil(static_cast<double>(core.height()) / ny);

  auto& horizontal = t.column<float>("unit_horizontal_capacities");
  auto& vertical = t.column<float>("unit_vertical_capacities");
  auto& widths = t.column<int32_t>("min_wire_widths");
  auto& spacings = t.column<int32_t>("min_wire_spacings");
  std::unordered_map<uint32_t, std::size_t> layer_index;
  std::vector<std::vector<std::pair<DesignAxis, uint32_t>>> tracks;
  physical.forEachRoutingLayer([&](auto layer, auto, auto, const auto&, const TechRoutingLayer& rule) {
    layer_index.emplace(layer.packed(), widths.size());
    const auto width = rule.min_width > 0 ? rule.min_width : rule.width;
    widths.push_back(width);
    spacings.push_back(physical.routingSpacing(layer, width));
    int64_t tracks_x = 0, tracks_y = 0;
    auto& layer_tracks = tracks.emplace_back();
    physical.forEachTrackGrid(layer, [&](auto, const DesignTrackGrid& grid) {
      layer_tracks.emplace_back(grid.axis, grid.track_count);
      (grid.axis == DesignAxis::kX ? tracks_x : tracks_y) += grid.track_count;
    });
    horizontal.push_back(tracks_y / (ny * dy));
    vertical.push_back(tracks_x / (nx * dx));
  });
  if (layer_index.empty())
    return;

  auto& demand_h = t.column<float>("initial_horizontal_demand_map", {static_cast<std::size_t>(nx), static_cast<std::size_t>(ny)});
  auto& demand_v = t.column<float>("initial_vertical_demand_map", {static_cast<std::size_t>(nx), static_cast<std::size_t>(ny)});
  demand_h.resize(layer_index.size() * nx * ny);
  demand_v.resize(demand_h.size());
  const PhysicalGeometryVisitor visitor{.rectangle = [&](const PhysicalLayerRect& shape) {
    const auto layer = layer_index.find(shape.layer.packed());
    if (layer == layer_index.end())
      return;
    const auto& r = shape.rectangle;
    const auto x0 = std::clamp(static_cast<int>(std::floor((r.ll_x - core.ll_x) / dx)), 0, nx);
    const auto x1 = std::clamp(static_cast<int>(std::ceil((r.ur_x - core.ll_x) / dx)), 0, nx);
    const auto y0 = std::clamp(static_cast<int>(std::floor((r.ll_y - core.ll_y) / dy)), 0, ny);
    const auto y1 = std::clamp(static_cast<int>(std::ceil((r.ur_y - core.ll_y) / dy)), 0, ny);
    for (int x = x0; x < x1; ++x) {
      const double ox = overlap(r.ll_x, r.ur_x, core.ll_x + x * dx, core.ll_x + (x + 1) * dx);
      for (int y = y0; y < y1; ++y) {
        const double oy = overlap(r.ll_y, r.ur_y, core.ll_y + y * dy, core.ll_y + (y + 1) * dy);
        const auto index = (layer->second * nx + x) * ny + y;
        const double fraction = ox * oy / (dx * dy);
        for (const auto& [axis, count] : tracks[layer->second])
          (axis == DesignAxis::kX ? demand_v : demand_h)[index] += std::ceil(fraction * count);
      }
    }
  }};
  const auto movable = std::get<int32_t>(t.scalars.at("num_nodes")) - std::get<int32_t>(t.scalars.at("num_terminals"))
                       - std::get<int32_t>(t.scalars.at("num_terminal_NIs"));
  for (std::size_t node = movable; node < _node_to_instance.size(); ++node)
    if (_node_to_instance[node])
      physical.forEachPlacedMasterObstructionGeometry(_node_to_instance[node], visitor);
  physical.forEachRoutingBlockage([&](auto id, const auto&) { physical.forEachRoutingBlockageGeometry(id, visitor); });

  const auto bins = static_cast<std::size_t>(nx) * ny;
  for (std::size_t layer = 0; layer < tracks.size(); ++layer)
    for (const auto& [axis, count] : tracks[layer]) {
      auto& demand = axis == DesignAxis::kX ? demand_v : demand_h;
      const auto first = demand.begin() + layer * bins;
      std::transform(first, first + bins, first, [count](float value) { return std::min(value, static_cast<float>(count)); });
    }

  t.scalars["num_routing_grids_x"] = nx;
  t.scalars["num_routing_grids_y"] = ny;
  t.scalars["routing_grid_xh"] = core.ll_x + nx * dx;
  t.scalars["routing_grid_yh"] = core.ll_y + ny * dy;
}

std::shared_ptr<PlaceTable> PlaceSession::computeEgrCongestion(int nx, int ny, const std::string& method, const std::string& stage,
                                                               const std::string& resolve)
{
  if (nx <= 0 || ny <= 0 || (method != "sum" && method != "max"))
    throw std::invalid_argument("invalid early-route grid or aggregation method");
  if (stage != "egr2D" && stage != "egr3D" && stage != "edr")
    throw std::invalid_argument("early-route stage must be egr2D, egr3D or edr");
  if (resolve != "low" && resolve != "high")
    throw std::invalid_argument("invalid congestion resolution");
  static std::mutex router_mutex;
  std::scoped_lock lock(_mutex, router_mutex);
  const auto guard = _db->context().freezeReads();
  const PhysicalDesignService physical(_db->context());
  physical.forEachRegularNet([&](auto id, const DesignNet& net) {
    if (net.use == DesignSignalUse::kPower || net.use == DesignSignalUse::kGround || net.use == DesignSignalUse::kAnalog)
      return;
    physical.forEachNetPin(id, {.instance_pin = [&](auto, const auto& term, const auto& instance, const auto&) {
                             if (!physical.isPlaced(term.instance))
                               throw std::invalid_argument("early routing requires placed instance " + instance.name);
                           }});
  });
  RoutingRun run(_db->context());
  RTI.initRT({{"-temp_directory_path", run.path},
              {"-thread_number", _options.threads},
              {"-output_inter_result", 0},
              {"-enable_notification", 0},
              {"-enable_timing", 0}});
  RTI.runERT({{"-stage", stage}, {"-resolve_congestion", resolve}});
  const auto& source = RTI.exportEarlyRouteCongestionGrid();
  if (source.gcell_x <= 0 || source.gcell_y <= 0)
    throw std::runtime_error("early router returned an empty congestion grid");
  const auto [xl, yl, xh, yh] = source.die_bounds;
  const double dx = static_cast<double>(xh - xl) / nx, dy = static_cast<double>(yh - yl) / ny;
  if (dx <= 0 || dy <= 0)
    throw std::runtime_error("invalid early-route die bounds");
  auto result = std::make_shared<PlaceTable>();
  auto& map = result->column<float>("congestion", {static_cast<std::size_t>(nx)});
  map.resize(static_cast<std::size_t>(nx) * ny);
  std::vector<double> supply(map.size()), demand(map.size());
  for (int y = 0; y < source.gcell_y; ++y) {
    const double sy0 = source.y_boundaries[y], sy1 = source.y_boundaries[y + 1];
    for (int x = 0; x < source.gcell_x; ++x) {
      const double sx0 = source.x_boundaries[x], sx1 = source.x_boundaries[x + 1];
      const double area = (sx1 - sx0) * (sy1 - sy0);
      if (area <= 0)
        continue;
      const auto index = static_cast<std::size_t>(y) * source.gcell_x + x;
      const auto x0 = std::max(0, static_cast<int>(std::floor((sx0 - xl) / dx)));
      const auto x1 = std::min(nx, static_cast<int>(std::ceil((sx1 - xl) / dx)));
      const auto y0 = std::max(0, static_cast<int>(std::floor((sy0 - yl) / dy)));
      const auto y1 = std::min(ny, static_cast<int>(std::ceil((sy1 - yl) / dy)));
      for (int j = y0; j < y1; ++j) {
        for (int i = x0; i < x1; ++i) {
          const auto out = static_cast<std::size_t>(j) * nx + i;
          const auto fraction
              = overlap(sx0, sx1, xl + i * dx, xl + (i + 1) * dx) * overlap(sy0, sy1, yl + j * dy, yl + (j + 1) * dy) / area;
          if (fraction == 0)
            continue;
          if (method == "max") {
            const float ratio = source.supply[index] ? static_cast<float>(source.demand[index]) / source.supply[index]
                                                     : std::min(5.0f, 1.0f + 0.5f * source.demand[index]);
            map[out] = std::max(map[out], ratio);
          } else {
            supply[out] += fraction * source.supply[index];
            demand[out] += fraction * source.demand[index];
          }
        }
      }
    }
  }
  if (method == "sum")
    for (std::size_t i = 0; i < map.size(); ++i)
      map[i] = supply[i] > 0 ? demand[i] / supply[i] : std::min(5.0, 1.0 + 0.5 * demand[i]);
  return result;
}

}  // namespace eccdb
