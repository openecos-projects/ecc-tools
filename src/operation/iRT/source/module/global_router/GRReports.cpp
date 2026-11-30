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
#include "GlobalRouter.hpp"

#include <algorithm>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "Utility.hpp"

namespace irt {

bool GlobalRouter::reportAndCheckRoutingOverflow() const
{
  constexpr double kMaxEdgeOverflow = 4.0;
  constexpr double kMaxTotalOverflowRatio = 0.01;
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  double total_supply = 0.0;
  // GlobalRouter now owns the layer-assigned global routes. The step report
  // retains the LA schema used by existing QoR consumers.
  auto& summary = RTDM.getDatabase().get_summary().la_summary;
  summary = {};
  double max_overflow = 0.0;
  int32_t overflow_edge_num = 0;

  fort::char_table summary_table;
  summary_table.set_cell_text_align(fort::text_align::right);
  summary_table << fort::header << "routing"
                << "supply"
                << "demand"
                << "overflow"
                << "max_overflow"
                << "overflow_edge" << fort::endr;

  for (int32_t layer_idx = grid_graph_.getBottomLayerIdx(); layer_idx <= grid_graph_.getTopLayerIdx(); layer_idx++) {
    GRLayerUsage layer_usage = grid_graph_.getLayerUsage(layer_idx);
    summary_table << routing_layer_list[layer_idx].get_layer_name() << layer_usage.supply << layer_usage.demand << layer_usage.overflow
                  << layer_usage.max_overflow << layer_usage.overflow_edge_num << fort::endr;
    total_supply += layer_usage.supply;
    summary.routing_demand_map[layer_idx] = layer_usage.demand;
    summary.routing_overflow_map[layer_idx] = layer_usage.overflow;
    summary.total_demand += layer_usage.demand;
    summary.total_overflow += layer_usage.overflow;
    max_overflow = std::max(max_overflow, layer_usage.max_overflow);
    overflow_edge_num += layer_usage.overflow_edge_num;
  }
  summary_table << fort::header << "Total" << total_supply << summary.total_demand << summary.total_overflow << max_overflow << overflow_edge_num << fort::endr;

  RTUTIL.printTableList({summary_table});

  double total_overflow_limit = kMaxTotalOverflowRatio * total_supply;
  if (max_overflow >= kMaxEdgeOverflow || summary.total_overflow > total_overflow_limit) {
    RTLOG.warn(Loc::current(), "Routing stopped after global routing due to congestion. Max edge overflow: ", max_overflow, " (must be < ",
               kMaxEdgeOverflow, "), total overflow: ", summary.total_overflow, " (must be <= ", total_overflow_limit, ", ", 100.0 * kMaxTotalOverflowRatio,
               "% of total usable supply ", total_supply, ").");
    return false;
  }
  return true;
}

void GlobalRouter::reportSupplyReserve(const std::string& stage) const
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  double total_raw_supply = 0.0;
  double total_blocked_demand = 0.0;
  double total_reserved_supply = 0.0;
  double total_usable_supply = 0.0;
  int32_t total_reserved_edge_num = 0;

  fort::char_table reserve_table;
  reserve_table.set_cell_text_align(fort::text_align::right);
  reserve_table << fort::header << "routing"
                << "raw_supply"
                << "blocked"
                << "reserved"
                << "usable"
                << "reserved_edge" << fort::endr;

  for (int32_t layer_idx = grid_graph_.getBottomLayerIdx(); layer_idx <= grid_graph_.getTopLayerIdx(); layer_idx++) {
    GRLayerUsage layer_usage = grid_graph_.getLayerUsage(layer_idx);
    reserve_table << routing_layer_list[layer_idx].get_layer_name() << layer_usage.raw_supply << layer_usage.blocked_demand << layer_usage.reserved_supply
                  << layer_usage.supply << layer_usage.reserved_edge_num << fort::endr;
    total_raw_supply += layer_usage.raw_supply;
    total_blocked_demand += layer_usage.blocked_demand;
    total_reserved_supply += layer_usage.reserved_supply;
    total_usable_supply += layer_usage.supply;
    total_reserved_edge_num += layer_usage.reserved_edge_num;
  }
  reserve_table << fort::header << "Total" << total_raw_supply << total_blocked_demand << total_reserved_supply << total_usable_supply
                << total_reserved_edge_num << fort::endr;

  RTUTIL.printTableList({reserve_table});
  RTLOG.info(Loc::current(), stage, ": raw supply ", total_raw_supply, ", blocked ", total_blocked_demand, ", reserved ", total_reserved_supply, ", usable ",
             total_usable_supply, ", reserved edge num ", total_reserved_edge_num);
}

void GlobalRouter::uploadGRResult()
{
  auto& database = RTDM.getDatabase();
  auto& summary = database.get_summary().la_summary;
  auto& gcell_map = database.get_gcell_map();
  auto& via_masters = database.get_layer_via_master_list();
  const double dbu = database.get_micron_dbu();
  for (GRNet& net : net_list_) {
    int32_t net_idx = net.get_origin_net()->get_net_idx();
    std::vector<Segment<LayerCoord>>& result_list = database.get_net_global_result_map()[net_idx];
    result_list.reserve(result_list.size() + net.get_tree().wire_list.size() + net.get_tree().via_list.size());
    for (const GRWireSegment& wire_segment : net.get_tree().wire_list) {
      if (wire_segment.first == wire_segment.second) {
        continue;
      }
      const auto& first = wire_segment.first;
      const auto& second = wire_segment.second;
      auto first_center = gcell_map[first.get_x()][first.get_y()].getMidPoint();
      auto second_center = gcell_map[second.get_x()][second.get_y()].getMidPoint();
      const double length = RTUTIL.getManhattanDistance(first_center, second_center) / dbu;
      summary.routing_wire_length_map[first.get_layer_idx()] += length;
      summary.total_wire_length += length;
      result_list.emplace_back(first, second);
    }
    for (const GRViaStack& via_stack : net.get_tree().via_list) {
      if (via_stack.bottom_layer_idx >= via_stack.top_layer_idx) {
        continue;
      }
      for (int32_t layer = via_stack.bottom_layer_idx; layer < via_stack.top_layer_idx; ++layer) {
        if (layer < 0 || static_cast<std::size_t>(layer) >= via_masters.size() || via_masters[layer].empty()) {
          continue;
        }
        ++summary.cut_via_num_map[via_masters[layer].front().get_cut_layer_idx()];
        ++summary.total_via_num;
      }
      result_list.emplace_back(LayerCoord(via_stack.coord, via_stack.bottom_layer_idx), LayerCoord(via_stack.coord, via_stack.top_layer_idx));
    }
  }
}

}  // namespace irt
