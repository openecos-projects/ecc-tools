#include <fstream>
#include <iomanip>
#include <limits>
#include <optional>

#include "DataManager.hpp"
#include "GlobalRouter.hpp"
#include "GridMap.hpp"
#include "ReplayCapture.h"
#include "ReplayShapeKey.h"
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

void GlobalRouter::captureReplay(std::string_view phase, nlohmann::json metrics) const
{
  ecc::replay::guarded([&] {
    auto objects = nlohmann::json::object();
    auto& database = RTDM.getDatabase();
    auto& axis = database.get_gcell_axis();
    ecc::replay::ShapeKeys keys;
    for (const auto& net : net_list_) {
      auto put = [&](const LayerCoord& a, const LayerCoord& b) {
        const auto first = RTUTIL.getRealRectByGCell(PlanarCoord(a.get_x(), a.get_y()), axis).getMidPoint();
        const auto second = RTUTIL.getRealRectByGCell(PlanarCoord(b.get_x(), b.get_y()), axis).getMidPoint();
        auto x1 = first.get_x(), y1 = first.get_y(), x2 = second.get_x(), y2 = second.get_y();
        nlohmann::json object = {{"kind", "guide"},
                                 {"name", net.get_origin_net()->get_net_name()},
                                 {"layer", database.get_routing_layer_list().at(a.get_layer_idx()).get_layer_name()},
                                 {"bbox", {std::min(x1, x2), std::min(y1, y2), std::max(x1, x2), std::max(y1, y2)}},
                                 {"segment", {{"begin", {x1, y1}}, {"end", {x2, y2}}, {"width", 0}}},
                                 {"target_layer", database.get_routing_layer_list().at(b.get_layer_idx()).get_layer_name()}};
        objects[keys.next("guide:", object.dump())] = std::move(object);
      };
      for (const auto& wire : net.get_tree().wire_list)
        put(wire.first, wire.second);
      for (const auto& via : net.get_tree().via_list)
        put(LayerCoord(via.coord, via.bottom_layer_idx), LayerCoord(via.coord, via.top_layer_idx));
    }
    double demand = 0, supply = 0, overflow = 0;
    for (int layer = grid_graph_.getBottomLayerIdx(); layer <= grid_graph_.getTopLayerIdx(); ++layer) {
      const auto& edges = grid_graph_.getEdgeMap(layer);
      for (int x = 0; x < edges.get_x_size(); ++x) {
        const auto column = edges[x];
        for (int y = 0; y < edges.get_y_size(); ++y) {
          if (!grid_graph_.hasWireEdge({x, y, layer}))
            continue;
          const auto& edge = column[y];
          demand += edge.getDemand();
          supply += edge.getUsableSupply();
          overflow += edge.getOverflow();
          if (edge.getDemand() == 0 && edge.getOverflow() == 0)
            continue;
          const auto rect = RTUTIL.getRealRectByGCell(PlanarCoord(x, y), axis);
          objects["congestion:" + std::to_string(layer) + ":" + std::to_string(x) + ":" + std::to_string(y)]
              = {{"kind", "route_congestion"},
                 {"layer", database.get_routing_layer_list().at(layer).get_layer_name()},
                 {"bbox", {rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y()}},
                 {"demand", edge.getDemand()},
                 {"capacity", edge.getUsableSupply()},
                 {"overflow", edge.getOverflow()},
                 {"direction", grid_graph_.isHorizontalLayer(layer) ? "horizontal" : "vertical"},
                 {"blocked", edge.getUsableSupply() <= 0},
                 {"units", "tracks"}};
        }
      }
    }
    if (metrics.is_null())
      metrics = nlohmann::json::object();
    metrics["demand"] = demand;
    metrics["capacity"] = supply;
    metrics["overflow"] = overflow;
    const bool intermediate = phase != "global_route_complete";
    ecc::replay::sample(std::string(phase), "run routing", std::move(objects), "routing", "algorithm_state", std::move(metrics), intermediate);
  });
}
}  // namespace irt
