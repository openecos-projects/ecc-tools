#include <fstream>
#include <iomanip>
#include <limits>
#include <optional>
#include <unordered_set>

#include "DataManager.hpp"
#include "GlobalRouter.hpp"
#include "GridMap.hpp"
#include "ReplayCapture.h"
#include "ReplayShapeDiff.hpp"
#include "Utility.hpp"

namespace irt {
nlohmann::json GlobalRouter::regionOverflow(const std::array<int32_t, 4>& bbox) const
{
  auto& db = RTDM.getDatabase();
  auto& axis = db.get_gcell_axis();
  int64_t chip_edges = 0, region_edges = 0;
  double chip_overflow = 0, peak = 0;
  std::vector<std::string> layers;
  for (int layer = grid_graph_.getBottomLayerIdx(); layer <= grid_graph_.getTopLayerIdx(); ++layer) {
    const auto& edges = grid_graph_.getEdgeMap(layer);
    bool affected = false;
    for (int x = 0; x < edges.get_x_size(); ++x) {
      for (int y = 0; y < edges.get_y_size(); ++y) {
        if (!grid_graph_.hasWireEdge({x, y, layer}))
          continue;
        const double overflow = edges[x][y].getOverflow();
        if (overflow <= GRParams::kEpsilon)
          continue;
        ++chip_edges;
        chip_overflow += overflow;
        const auto rect = RTUTIL.getRealRectByGCell(PlanarCoord(x, y), axis);
        if (rect.get_ll_x() >= bbox[2] || rect.get_ur_x() <= bbox[0] || rect.get_ll_y() >= bbox[3] || rect.get_ur_y() <= bbox[1])
          continue;
        ++region_edges;
        peak = std::max(peak, overflow);
        affected = true;
      }
    }
    if (affected)
      layers.push_back(db.get_routing_layer_list().at(layer).get_layer_name());
  }
  return {{"stage", "global_routing"},
          {"bbox_dbu", bbox},
          {"dbu_per_um", db.get_micron_dbu()},
          {"units", "tracks"},
          {"region_overflow_edges", region_edges},
          {"region_max_overflow", peak},
          {"affected_layers", layers},
          {"chip_overflow_edges", chip_edges},
          {"chip_total_overflow", chip_overflow}};
}

void GlobalRouter::exportOverflowMaps(const std::filesystem::path& output_dir) const
{
  std::filesystem::create_directories(output_dir);
  const auto write_csv = [&](const std::string& name, const GridMap<double>& values) {
    std::ofstream file(output_dir / name);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file << std::setprecision(std::numeric_limits<double>::max_digits10);
    for (int32_t y = values.get_y_size() - 1; y >= 0; --y) {
      for (int32_t x = 0; x < values.get_x_size(); ++x) {
        if (x != 0) {
          file << ',';
        }
        file << values[x][y];
      }
      file << '\n';
    }
    file.close();
  };

  auto& layers = RTDM.getDatabase().get_routing_layer_list();
  std::optional<GridMap<double>> h_sum, v_sum;
  for (int32_t layer = grid_graph_.getBottomLayerIdx(); layer <= grid_graph_.getTopLayerIdx(); ++layer) {
    const auto& edges = grid_graph_.getEdgeMap(layer);
    auto& sum = grid_graph_.isHorizontalLayer(layer) ? h_sum : v_sum;
    if (!sum) {
      sum.emplace(edges.get_x_size(), edges.get_y_size(), 0.0);
    }
    GridMap<double> values(edges.get_x_size(), edges.get_y_size());
    for (int32_t x = 0; x < edges.get_x_size(); ++x) {
      for (int32_t y = 0; y < edges.get_y_size(); ++y) {
        const double overflow = edges[x][y].getOverflow();
        values[x][y] = overflow > GRParams::kEpsilon ? overflow : 0.0;
        (*sum)[x][y] += values[x][y];
      }
    }
    write_csv("overflow_map_" + layers.at(layer).get_layer_name() + ".csv", values);
  }
  if (h_sum) {
    write_csv("h_overflow_map.csv", *h_sum);
  }
  if (v_sum) {
    write_csv("v_overflow_map.csv", *v_sum);
  }
}

namespace {
using namespace replay;

struct GridKey
{
  int32_t layer, x, y;
  auto operator<=>(const GridKey&) const = default;
  std::string key() const { return "congestion:" + std::to_string(layer) + ":" + std::to_string(x) + ":" + std::to_string(y); }
};
struct CongestionCell
{
  double demand, supply, overflow;
  bool operator==(const CongestionCell&) const = default;
};
using VisibleCells = std::vector<std::pair<GridKey, CongestionCell>>;
struct GlobalCache
{
  NetCache nets;
  VisibleCells cells;
};

uint64_t computeGuideDigest(std::string_view name, const GRTree& tree)
{
  ShapeHash hash;
  hash.addString(name);
  hash.addUint(tree.wire_list.size());
  for (const auto& wire : tree.wire_list) {
    hashCoord(hash, wire.first);
    hashCoord(hash, wire.second);
  }
  hash.addUint(tree.via_list.size());
  for (const auto& via : tree.via_list) {
    hash.addInt(via.coord.get_x());
    hash.addInt(via.coord.get_y());
    hash.addInt(via.bottom_layer_idx);
    hash.addInt(via.top_layer_idx);
  }
  return hash.finish();
}

void diffGuides(const std::vector<GRNet>& nets, const NetCache& cache, Changes& changes)
{
  struct Guide
  {
    CompactShapeId id;
    LayerCoord first, second;
  };
  auto& db = RTDM.getDatabase();
  auto& axis = db.get_gcell_axis();
  std::vector<Guide> guides;
  std::unordered_set<int32_t> seen;
  seen.reserve(nets.size());
  for (const auto& net : nets) {
    const auto index = net.get_origin_net()->get_net_idx();
    seen.insert(index);
    const auto& name = net.get_origin_net()->get_net_name();
    const auto& tree = net.get_tree();
    const auto digest = computeGuideDigest(name, tree);
    const auto old = cache.find(index);
    if (old != cache.end() && old->second.raw_digest == digest)
      continue;

    guides.clear();
    ShapeHash identity;
    identity.addInt(index);
    identity.addString(name);
    auto put = [&](const LayerCoord& first, const LayerCoord& second) {
      auto hash = identity;
      hashCoord(hash, first);
      hashCoord(hash, second);
      guides.push_back({{hash.finish(), 0, Kind::kGuide}, first, second});
    };
    for (const auto& wire : tree.wire_list)
      put(wire.first, wire.second);
    for (const auto& via : tree.via_list)
      put(LayerCoord(via.coord, via.bottom_layer_idx), LayerCoord(via.coord, via.top_layer_idx));

    const auto render = [&](const Guide& guide) {
      const auto first = RTUTIL.getRealRectByGCell(guide.first.get_planar_coord(), axis).getMidPoint();
      const auto second = RTUTIL.getRealRectByGCell(guide.second.get_planar_coord(), axis).getMidPoint();
      const auto x1 = first.get_x(), y1 = first.get_y(), x2 = second.get_x(), y2 = second.get_y();
      return Json{{"kind", "guide"},
                  {"name", name},
                  {"layer", db.get_routing_layer_list().at(guide.first.get_layer_idx()).get_layer_name()},
                  {"bbox", {std::min(x1, x2), std::min(y1, y2), std::max(x1, x2), std::max(y1, y2)}},
                  {"segment", {{"begin", {x1, y1}}, {"end", {x2, y2}}, {"width", 0}}},
                  {"target_layer", db.get_routing_layer_list().at(guide.second.get_layer_idx()).get_layer_name()}};
    };
    std::span<const CompactShapeId> previous;
    if (old != cache.end())
      previous = old->second.shapes;
    changes.updates.emplace(index, NetEntry{digest, changes.diff(previous, guides, render)});
  }
  for (const auto& [index, entry] : cache)
    if (!seen.contains(index))
      changes.eraseNet(index, entry);
}

// The edge walk is already in GridKey order. Merge it with the previous
// visible cells, including removals for edges no longer present in the grid.
VisibleCells diffCongestion(const GRGridGraph& grid, const VisibleCells& previous, Changes& changes, Json& metrics)
{
  auto& db = RTDM.getDatabase();
  VisibleCells pending;
  pending.reserve(previous.size());
  auto old = previous.begin();
  double demand = 0, supply = 0, overflow = 0;
  for (int layer = grid.getBottomLayerIdx(); layer <= grid.getTopLayerIdx(); ++layer) {
    const auto& edges = grid.getEdgeMap(layer);
    for (int x = 0; x < edges.get_x_size(); ++x) {
      const auto column = edges[x];
      for (int y = 0; y < edges.get_y_size(); ++y) {
        if (!grid.hasWireEdge({x, y, layer}))
          continue;
        const auto& edge = column[y];
        const CongestionCell cell{edge.getDemand(), edge.getUsableSupply(), edge.getOverflow()};
        demand += cell.demand;
        supply += cell.supply;
        overflow += cell.overflow;
        if (cell.demand == 0 && cell.overflow == 0)
          continue;
        const GridKey key{layer, x, y};
        pending.emplace_back(key, cell);
        while (old != previous.end() && old->first < key)
          changes.remove.push_back((old++)->first.key());
        if (old != previous.end() && old->first == key) {
          const bool unchanged = old->second == cell;
          ++old;
          if (unchanged)
            continue;
        }
        const auto rect = RTUTIL.getRealRectByGCell(PlanarCoord(x, y), db.get_gcell_axis());
        changes.objects[key.key()] = {{"kind", "route_congestion"},
                                      {"layer", db.get_routing_layer_list().at(layer).get_layer_name()},
                                      {"bbox", {rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y()}},
                                      {"demand", cell.demand},
                                      {"capacity", cell.supply},
                                      {"overflow", cell.overflow},
                                      {"direction", grid.isHorizontalLayer(layer) ? "horizontal" : "vertical"},
                                      {"blocked", cell.supply <= 0},
                                      {"units", "tracks"}};
      }
    }
  }
  while (old != previous.end())
    changes.remove.push_back((old++)->first.key());
  metrics["demand"] = demand;
  metrics["capacity"] = supply;
  metrics["overflow"] = overflow;
  return pending;
}
}  // namespace

void GlobalRouter::captureReplay(std::string_view phase, nlohmann::json metrics) const
{
  ecc::replay::guarded([&] {
    std::lock_guard lock(replay::producer_mutex);
    const auto session = ecc::replay::routingSession("global");
    auto cache = session.cache ? std::static_pointer_cast<GlobalCache>(session.cache) : std::make_shared<GlobalCache>();
    replay::Changes changes;
    diffGuides(net_list_, cache->nets, changes);
    auto cells = diffCongestion(grid_graph_, cache->cells, changes, metrics);
    const auto committed = ecc::replay::commitRoutingSample("global", session.epoch, std::string(phase), "run routing",
                                                            std::move(changes.objects), std::move(changes.remove),
                                                            session.cache ? "patch" : "routing", "algorithm_state", std::move(metrics),
                                                            phase != "global_route_complete", cache);
    if (committed.has_value()) {
      changes.apply(cache->nets);
      cache->cells = std::move(cells);
    }
  });
}
}  // namespace irt
