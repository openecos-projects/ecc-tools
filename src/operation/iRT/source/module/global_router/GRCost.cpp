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
#include "GRCost.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <tuple>
#include <utility>

#include "GRSupplyTrial.hpp"
#include "Logger.hpp"
#include "Net.hpp"
#include "Pin.hpp"
#include "refinement/GRRefinement.hpp"

namespace irt {

void GRReadRecorder::begin(const GRGridGraph& grid, std::vector<uint32_t>& edges)
{
  const size_t count = grDemandEdgeCount(grid);
  flat_ = count <= 524288;
  edges_ = &edges;
  edges.clear();
  if (flat_) {
    if (++flat_epoch_ == 0) {
      std::fill(seen_.begin(), seen_.end(), 0);
      flat_epoch_ = 1;
    }
    if (seen_.size() < count) {
      seen_ = std::vector<uint16_t>(count);
    }
  } else {
    if (++sparse_epoch_ == 0) {
      std::fill(slots_.begin(), slots_.end(), Slot{});
      sparse_epoch_ = 1;
    }
    if (slots_.empty()) {
      slots_.resize(4096);
    }
  }
}

void GRReadRecorder::grow()
{
  slots_.assign(2 * slots_.size(), Slot{});
  for (uint32_t edge : *edges_) {
    findSlot(edge) = {edge, sparse_epoch_};
  }
}

void GRDemandOverride::reset()
{
  bounds_ = {};
  if (!entries_.empty()) {
    bloom_.fill(0);
    if (slots_.capacity() > 65536) {
      std::vector<uint32_t>().swap(slots_);
      std::vector<Entry>().swap(entries_);
    } else {
      for (const auto& entry : entries_) {
        slots_[entry.slot] = 0;
      }
      entries_.clear();
    }
  }
}

void GRDemandOverride::add(const GRGridGraph& grid, const GRWireEdgeId& edge, double delta, const char* type, GRReadRecorder* recorder)
{
  if (slots_.empty() || 2 * entries_.size() >= slots_.size()) {
    slots_.assign(std::max(size_t{64}, 2 * slots_.size()), 0);
    for (size_t i = 0; i < entries_.size(); ++i) {
      auto& entry = entries_[i];
      entry.slot = findSlot(entry.edge);
      slots_[entry.slot] = i + 1;
    }
  }
  const uint32_t slot = findSlot(edge);
  uint32_t& index = slots_[slot];
  if (index == 0) {
    // Record the snapshot dependency on the first local update, even for write-only edges.
    if (recorder) {
      recorder->record(grid, edge);
    }
    const double live = grid.getWireEdge(edge).getDemand();
    entries_.push_back({edge, slot, live, live});
    index = entries_.size();
    bounds_.include(edge.x, edge.y);
    const uint32_t h = bloomIndex(grid, edge);
    bloom_[h >> 6] |= uint64_t{1} << (h & 63);
  }
  auto& demand = entries_[index - 1].demand;
  demand = GRGridGraph::updatedDemand(demand, delta, type);
}

void GRDemandOverride::publish(GRGridGraph& grid, std::span<uint16_t> edge_epochs, uint16_t epoch, GRBasePlanarPrices* prices) const
{
  for (const auto& entry : entries_) {
    if (std::bit_cast<uint64_t>(entry.original_demand) != std::bit_cast<uint64_t>(entry.demand)) {
      grid.getWireEdge(entry.edge).routing_demand = entry.demand;
      if (!edge_epochs.empty())
        edge_epochs[grDemandEdgeIndex(grid, entry.edge)] = epoch;
    }
  }
  if (prices)
    for (const auto& entry : entries_)
      if (std::bit_cast<uint64_t>(entry.original_demand) != std::bit_cast<uint64_t>(entry.demand))
        prices->refresh(entry.edge);
}

void GRDemandOverride::applyUsage(const GRGridGraph& grid, const GRCommittedUsage& usage, double via_demand, double sign, GRReadRecorder* recorder)
{
  usage.visit(via_demand, [&](const auto& edge, double amount, const char* kind) { add(grid, edge, sign * amount, kind, recorder); });
}

namespace {

double mazeLengthCostScale(const GRParams& params)
{
  // Keep physical length and turn costs unscaled during the layer-balanced congestion ramp.
  if (params.enable_layer_balance && params.cost_weight < params.initial_cost_weight) {
    return 1.0;
  }
  return params.cost_weight / params.initial_cost_weight;
}

}

void GRMazeCostContext::init(const GridMap<PlanarRect>& gcell_map, int32_t micron_dbu, const std::vector<GRNet>& net_list,
                             const std::map<int32_t, double>& net_steiner_length_map)
{
  int32_t x_size = gcell_map.get_x_size();
  int32_t y_size = gcell_map.get_y_size();
  if (x_size <= 0 || y_size <= 0 || micron_dbu <= 0) {
    RTLOG.error(Loc::current(), "Invalid GCell geometry for maze length cost!");
  }
  x_coord_um_list_.resize(x_size);
  y_coord_um_list_.resize(y_size);
  double total_span_um = 0.0;
  for (int32_t x = 0; x < x_size; x++) {
    const PlanarRect& rect = gcell_map[x][0];
    x_coord_um_list_[x] = static_cast<double>(rect.getMidPoint().get_x()) / micron_dbu;
    total_span_um += static_cast<double>(rect.getXSpan()) / micron_dbu;
  }
  for (int32_t y = 0; y < y_size; y++) {
    const PlanarRect& rect = gcell_map[0][y];
    y_coord_um_list_[y] = static_cast<double>(rect.getMidPoint().get_y()) / micron_dbu;
    total_span_um += static_cast<double>(rect.getYSpan()) / micron_dbu;
  }
  unit_length_um_ = total_span_um / (static_cast<double>(x_size) + y_size);
  if (!std::isfinite(unit_length_um_) || unit_length_um_ <= 0.0) {
    RTLOG.error(Loc::current(), "Invalid GCell unit length for maze length cost!");
  }

  int32_t max_net_idx = -1;
  for (const GRNet& net : net_list)
    max_net_idx = std::max(max_net_idx, net.get_origin_net()->get_net_idx());
  reference_length_um_list_.assign(static_cast<size_t>(int64_t(max_net_idx) + 1), -1.0);
  for (const GRNet& net : net_list) {
    int32_t net_idx = net.get_origin_net()->get_net_idx();
    double steiner_length_um = 0.0;
    auto iter = net_steiner_length_map.find(net_idx);
    if (iter != net_steiner_length_map.end()) {
      steiner_length_um = iter->second;
    } else {
      const std::vector<GRPin>& pin_list = net.get_pin_list();
      for (const GRPin& pin : pin_list) {
        if (pin.pin->get_access_point().get_real_coord() != pin_list.front().pin->get_access_point().get_real_coord()) {
          RTLOG.error(Loc::current(), "Missing Steiner length for maze net ", net.get_origin_net()->get_net_name(), "!");
        }
      }
    }
    if (!std::isfinite(steiner_length_um) || steiner_length_um < 0.0) {
      RTLOG.error(Loc::current(), "Invalid Steiner length for maze net ", net.get_origin_net()->get_net_name(), "!");
    }
    if (net_idx >= 0 && reference_length_um_list_[net_idx] < 0.0)
      reference_length_um_list_[net_idx] = std::max(steiner_length_um, unit_length_um_);
  }
}

double GRMazeCostContext::getReferenceLength(int32_t net_idx) const
{
  const double length = reference_length_um_list_.at(static_cast<size_t>(net_idx));
  if (!(length >= 0.0))
    throw std::out_of_range("No maze reference length for net");
  return length;
}

double GRMazeCostContext::getTreeLength(const GRTree& tree) const
{
  double length_um = 0.0;
  for (const GRWireSegment& wire : tree.wire_list) {
    if (wire.first.get_layer_idx() == wire.second.get_layer_idx()) {
      length_um += getWireLength(wire.first, wire.second);
    }
  }
  return length_um;
}

double GRMazeCostContext::getLengthWeight(const GRParams& params) const
{
  if (!std::isfinite(params.maze_wire_length_weight) || params.maze_wire_length_weight < 0.0 || !std::isfinite(params.maze_detour_ratio_weight)
      || params.maze_detour_ratio_weight < 0.0 || !std::isfinite(params.maze_detour_ratio_free) || params.maze_detour_ratio_free < 1.0
      || !std::isfinite(params.maze_detour_ratio_reweight_start) || params.maze_detour_ratio_reweight_start < params.maze_detour_ratio_free
      || params.maze_detour_ratio_power < 2 || !std::isfinite(params.initial_cost_weight) || params.initial_cost_weight <= 0.0
      || !std::isfinite(params.cost_weight) || params.cost_weight < 0.0) {
    RTLOG.error(Loc::current(), "Invalid parameters for maze length cost!");
  }
  double scale = mazeLengthCostScale(params);
  return scale * params.maze_wire_length_weight / unit_length_um_;
}

double GRMazeCostContext::getReweightedLengthWeight(const GRNet& net, const GRParams& params, const GRTree& tree) const
{
  double length_weight = getLengthWeight(params);
  const int32_t net_idx = net.get_origin_net() ? net.get_origin_net()->get_net_idx() : -1;
  double reference_length_um = (net_idx >= 0 && static_cast<size_t>(net_idx) < reference_length_um_list_.size()
                                && reference_length_um_list_[static_cast<size_t>(net_idx)] > 0.0)
                                   ? reference_length_um_list_[static_cast<size_t>(net_idx)]
                                   : std::max(unit_length_um_,
                                              static_cast<double>(net.get_bbox().getXSize() + net.get_bbox().getYSize()) * unit_length_um_);
  double ratio = getTreeLength(tree) / reference_length_um;
  if (params.maze_detour_ratio_weight == 0.0 || ratio <= params.maze_detour_ratio_reweight_start) {
    return length_weight;
  }
  double scale = mazeLengthCostScale(params);
  double excess = ratio - params.maze_detour_ratio_free;
  double ratio_slope
      = scale * params.maze_detour_ratio_weight * params.maze_detour_ratio_power * std::pow(excess, params.maze_detour_ratio_power - 1) / reference_length_um;
  return addCost(length_weight, ratio_slope);
}

double GRMazeCostContext::getTreeCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree) const
{
  double length_weight = getLengthWeight(params);
  double length_um = getTreeLength(tree);
  double length_cost = length_weight * length_um;
  if (params.maze_detour_ratio_weight > 0.0) {
    const int32_t net_idx = net.get_origin_net() ? net.get_origin_net()->get_net_idx() : -1;
    double reference_length_um = (net_idx >= 0 && static_cast<size_t>(net_idx) < reference_length_um_list_.size()
                                  && reference_length_um_list_[static_cast<size_t>(net_idx)] > 0.0)
                                     ? reference_length_um_list_[static_cast<size_t>(net_idx)]
                                     : std::max(unit_length_um_,
                                                static_cast<double>(net.get_bbox().getXSize() + net.get_bbox().getYSize()) * unit_length_um_);
    double excess = std::max(0.0, length_um / reference_length_um - params.maze_detour_ratio_free);
    double scale = mazeLengthCostScale(params);
    double ratio_cost = scale * params.maze_detour_ratio_weight * std::pow(excess, params.maze_detour_ratio_power);
    length_cost = addCost(length_cost, ratio_cost);
  }
  return addCost(treeCost(grid, net, params, tree), length_cost);
}

static double ordinaryEdgeCost(const GRGridGraph& grid, const GRParams& params, const GRWireEdgeId& id, double amount)
{
  const auto& edge = grid.getWireEdge(id);
  const double supply = edge.getUsableSupply();
  if (supply <= GRParams::kEpsilon)
    return GRParams::kInf;
  const double demand = getEffectiveDemand(grid, id, edge.getDemand(), params);
  return amount * (params.unit_wire_cost + params.cost_weight * (congestionCost(params, supply, demand, amount) + edge.history_cost));
}

double edgeCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRWireEdgeId& edge_id, double amount)
{
  if (params.refinement)
    return refinedEdgeCost(grid, net, params, edge_id, amount, GRAPSearchUse::Wire);
  if (edge_id.layer_idx < grid.getBottomLayerIdx() || edge_id.layer_idx > grid.getTopLayerIdx()) {
    return GRParams::kInf;
  }
  if (!grid.hasWireEdge(edge_id)) {
    return GRParams::kInf;
  }
  if (net.isExempt(edge_id)) {
    return amount * params.unit_wire_cost;
  }
  return ordinaryEdgeCost(grid, params, edge_id, amount);
}

double congestionCost(const GRParams& params, double supply, double demand, double amount)
{
  double total_demand = demand + amount;
  if (supply <= GRParams::kEpsilon || total_demand > supply) {
    double overflow_ratio = total_demand - std::max(supply, 0.0) + 1.0;
    double overflow_ratio_sqr = overflow_ratio * overflow_ratio;
    return overflow_ratio_sqr * overflow_ratio_sqr * overflow_ratio_sqr;
  }
  double usage_ratio = total_demand / supply;
  double usage_ratio_sqr = usage_ratio * usage_ratio;
  double unit_cost = usage_ratio_sqr * usage_ratio_sqr;
  double hotspot_start_ratio = params.congestion_hotspot_ratio;
  if (usage_ratio < hotspot_start_ratio) {
    return unit_cost;
  }
  double hotspot_ratio = (usage_ratio - hotspot_start_ratio) / (1.0 - hotspot_start_ratio);
  unit_cost += 2.0 * hotspot_ratio * hotspot_ratio;
  return unit_cost;
}

double directionCost(const GRParams& params)
{
  double scale = mazeLengthCostScale(params);
  return params.via_base_cost * scale;
}

double addCost(double first, double second)
{
  if (first >= GRParams::kInf || second >= GRParams::kInf) {
    return GRParams::kInf;
  }
  double sum = first + second;
  return sum >= GRParams::kInf ? GRParams::kInf : sum;
}

double viaCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const PlanarCoord& coord, int32_t below_layer_idx)
{
  if (below_layer_idx < grid.getBottomLayerIdx() || below_layer_idx >= grid.getTopLayerIdx()) {
    return GRParams::kInf;
  }
  double total_cost = params.via_base_cost;
  for (int32_t side_layer_idx : {below_layer_idx, below_layer_idx + 1}) {
    if (net.isAPViaSide(coord, side_layer_idx)) {
      continue;
    }
    for (GRViaEdgeIter iter(grid, coord, side_layer_idx); iter.isValid(); iter.next()) {
      const GRWireEdgeId& edge_id = iter.getEdgeId();
      if (!grid.hasUsableSupply(edge_id)) {
        continue;
      }
      double one_edge_cost = params.refinement ? refinedEdgeCost(grid, net, params, edge_id, params.via_demand, GRAPSearchUse::Via)
                                               : edgeCost(grid, net, params, edge_id, params.via_demand);
      if (one_edge_cost >= GRParams::kInf) {
        return GRParams::kInf;
      }
      total_cost += one_edge_cost;
    }
  }
  return total_cost;
}

double grLowerLayerBlockageRatio(const GRGridGraph& grid, const GRWireEdgeId& edge_id)
{
  const int32_t below_layer = edge_id.layer_idx - 1;
  if (below_layer < grid.getBottomLayerIdx()) {
    return 0.0;
  }

  double blockage_sum = 0.0;
  int32_t edge_count = 0;
  for (GRViaEdgeIter iter(grid, PlanarCoord(edge_id.x, edge_id.y), below_layer); iter.isValid(); iter.next()) {
    const GRWireEdge& below_edge = grid.getWireEdge(iter.getEdgeId());
    const double raw_supply = below_edge.supply;
    if (raw_supply <= GRParams::kEpsilon) {
      continue;
    }
    blockage_sum += std::clamp(1.0 - below_edge.getUsableSupply() / raw_supply, 0.0, 1.0);
    ++edge_count;
  }
  return edge_count == 0 ? 0.0 : blockage_sum / edge_count;
}

namespace {

double accumulateViaLayerProjectionCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const PlanarCoord& coord,
                                        int32_t layer_idx, double total_cost)
{
  if (net.isAPViaSide(coord, layer_idx)) {
    return total_cost;
  }
  for (GRViaEdgeIter iter(grid, coord, layer_idx); iter.isValid(); iter.next()) {
    const GRWireEdgeId& edge_id = iter.getEdgeId();
    if (!grid.hasUsableSupply(edge_id)) {
      continue;
    }
    const double cost = params.refinement ? refinedEdgeCost(grid, net, params, edge_id, params.via_demand, GRAPSearchUse::Via)
                                          : edgeCost(grid, net, params, edge_id, params.via_demand);
    if (cost >= GRParams::kInf) {
      return GRParams::kInf;
    }
    total_cost = addCost(total_cost, cost);
  }
  return total_cost;
}

double layerBalanceEdgeCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRWireEdgeId& edge_id, int32_t seg_gcells)
{
  if (net.isExempt(edge_id)) {
    return 0.0;
  }
  const double self_supply = grid.getWireEdge(edge_id).getUsableSupply();
  if (self_supply <= GRParams::kEpsilon) {
    return 0.0;
  }

  const bool is_horizontal = grid.isHorizontalLayer(edge_id.layer_idx);
  const auto* search_demand = params.refinement ? params.refinement->search_demand : nullptr;
  auto* search_dependencies = params.refinement ? params.refinement->search_dependencies : nullptr;
  double self_u = 0.0;
  bool has_upper_sibling = false;
  double min_upper_u = GRParams::kInf;
  for (int32_t layer_idx = edge_id.layer_idx; layer_idx <= grid.getTopLayerIdx(); ++layer_idx) {
    if (grid.isHorizontalLayer(layer_idx) != is_horizontal) {
      continue;
    }
    const GRWireEdgeId sib_id{edge_id.x, edge_id.y, layer_idx};
    if (!grid.hasWireEdge(sib_id)) {
      continue;
    }
    if (search_dependencies) {
      search_dependencies->read(edge_id.x, edge_id.y, layer_idx);
    }
    const GRWireEdge& sib_edge = grid.getWireEdge(sib_id);
    const double sib_supply = sib_edge.getUsableSupply();
    if (sib_supply <= GRParams::kEpsilon) {
      continue;
    }
    const double live_demand = getEffectiveDemand(grid, sib_id, sib_edge.getDemand(), params);
    const double sib_demand = search_demand ? search_demand->get(sib_id, live_demand) : live_demand;
    double u_eff = (sib_demand + 1.0) / sib_supply;
    if (params.trial_usage_prior && params.trial_prior_remaining_ratio > 0.0) {
      const double trial_raw = params.trial_usage_prior->getSmoothedUsage(layer_idx, edge_id.x, edge_id.y);
      if (trial_raw > 0.0) {
        const double base_supply = sib_edge.getBaseSupply();
        const double trial_usable = base_supply > GRParams::kEpsilon ? std::min(1.5, trial_raw * (base_supply / sib_supply)) : trial_raw;
        u_eff += params.trial_prior_remaining_ratio * params.layer_balance_trial_prior_weight * trial_usable;
      }
    }
    u_eff = std::clamp(u_eff, 0.0, 1.25);
    if (layer_idx == edge_id.layer_idx) {
      self_u = u_eff;
    } else {
      has_upper_sibling = true;
      min_upper_u = std::min(min_upper_u, u_eff);
    }
  }

  if (self_u <= params.layer_balance_start_util) {
    return 0.0;
  }

  double penalty = 0.0;
  if (has_upper_sibling) {
    double effective_self_u = self_u;
    const double below_block = grLowerLayerBlockageRatio(grid, edge_id);
    if (below_block > 0.35) {
      const double upper_headroom = std::clamp((0.85 - min_upper_u) / 0.35, 0.0, 1.0);
      const double escape_pressure = 0.50 * (below_block - 0.35) * upper_headroom;
      effective_self_u = std::min(1.35, self_u + escape_pressure);
    }
    const double excess_u = std::max(0.0, effective_self_u - min_upper_u);
    const double util_span = std::max(GRParams::kEpsilon, params.layer_balance_full_util - params.layer_balance_start_util);
    const double load_gate = std::clamp((self_u - params.layer_balance_start_util) / util_span, 0.0, 2.5);
    penalty += params.layer_balance_weight * load_gate * excess_u;
  }
  if (net.isClock() && seg_gcells >= params.clock_balance_min_gcells && has_upper_sibling) {
    const double upper_headroom = std::max(0.0, params.clock_upper_target_util - min_upper_u);
    penalty += params.clock_layer_balance_weight * upper_headroom;
  }
  return penalty;
}

}

bool isCoordLayerOccupiedByWires(const GRTree& tree, const PlanarCoord& coord, int32_t layer_idx)
{
  return std::any_of(tree.wire_list.begin(), tree.wire_list.end(), [&](const GRWireSegment& wire) {
    const auto& first = wire.first;
    const auto& second = wire.second;
    if (first.get_layer_idx() != layer_idx || second.get_layer_idx() != layer_idx || first == second) {
      return false;
    }
    // Wire spans occupy both endpoints.
    return (first.get_x() == second.get_x() || first.get_y() == second.get_y())
           && std::min(first.get_x(), second.get_x()) <= coord.get_x() && coord.get_x() <= std::max(first.get_x(), second.get_x())
           && std::min(first.get_y(), second.get_y()) <= coord.get_y() && coord.get_y() <= std::max(first.get_y(), second.get_y());
  });
}

double segmentCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, int32_t layer_idx, const PlanarCoord& first_coord,
                   const PlanarCoord& second_coord)
{
  if (first_coord == second_coord) {
    return 0.0;
  }
  if (layer_idx < grid.getBottomLayerIdx() || layer_idx > grid.getTopLayerIdx()) {
    return GRParams::kInf;
  }
  bool is_horizontal_segment = first_coord.get_y() == second_coord.get_y();
  bool is_vertical_segment = first_coord.get_x() == second_coord.get_x();
  if (!is_horizontal_segment && !is_vertical_segment) {
    RTLOG.warn(Loc::current(), "The wire segment is not horizontal or vertical!");
    return GRParams::kInf;
  }
  GRWireEdgeIter iter(grid, LayerCoord(first_coord, layer_idx), LayerCoord(second_coord, layer_idx));
  if (!iter.isLegal()) {
    return GRParams::kInf;
  }
  double total_cost = 0.0;
  if (params.enable_layer_balance) {
    const int32_t seg_gcells = is_horizontal_segment ? std::abs(second_coord.get_x() - first_coord.get_x())
                                                    : std::abs(second_coord.get_y() - first_coord.get_y());
    for (; iter.isValid(); iter.next()) {
      const GRWireEdgeId& edge_id = iter.getEdgeId();
      const double one_edge_cost = edgeCost(grid, net, params, edge_id);
      if (one_edge_cost >= GRParams::kInf) {
        return GRParams::kInf;
      }
      total_cost = addCost(total_cost, one_edge_cost);
      total_cost = addCost(total_cost, layerBalanceEdgeCost(grid, net, params, edge_id, seg_gcells));
    }
    return total_cost;
  }
  for (; iter.isValid(); iter.next()) {
    double one_edge_cost = edgeCost(grid, net, params, iter.getEdgeId());
    if (one_edge_cost >= GRParams::kInf) {
      return GRParams::kInf;
    }
    total_cost += one_edge_cost;
  }
  return total_cost;
}

GRBasePlanarPrices::GRBasePlanarPrices(const GRGridGraph& grid, const GRParams& params, int threads)
    : grid_(grid), params_(params), prices_(size_t(grid.getXSize()) * grid.getYSize() * 2)
{
  params_.demand_override = nullptr;
  params_.read_recorder = nullptr;
  for (int layer = grid.getBottomLayerIdx(); layer <= grid.getTopLayerIdx(); ++layer)
    layers_[grid.isHorizontalLayer(layer)].push_back(layer);
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1 && prices_.size() >= 4096)
  for (int x = 0; x < grid.getXSize(); ++x)
    for (int y = 0; y < grid.getYSize(); ++y) {
      update(x, y, false);
      update(x, y, true);
    }
}

void GRBasePlanarPrices::update(int32_t x, int32_t y, bool horizontal)
{
  double best = GRParams::kInf;
  const auto& layers = layers_[horizontal];
  if (!layers.empty() && grid_.hasWireEdge({x, y, layers.front()}))
    for (int layer : layers)
      best = std::min(best, ordinaryEdgeCost(grid_, params_, {x, y, layer}, 1.0));
  prices_[key(x, y, horizontal)] = best;
}

void GRBasePlanarPrices::refresh(const GRWireEdgeId& edge)
{
  update(edge.x, edge.y, grid_.isHorizontalLayer(edge.layer_idx));
}

bool GRBasePlanarPrices::lookup(const GRNet& net, const GRParams& params, int32_t x, int32_t y, bool horizontal, double& price) const
{
  if (x < 0 || y < 0 || x >= grid_.getXSize() || y >= grid_.getYSize())
    return false;
  const auto& layers = layers_[horizontal];
  if (!layers.empty() && grid_.hasWireEdge({x, y, layers.front()})) {
    for (int layer : layers) {
      const GRWireEdgeId id{x, y, layer};
      if (net.isExempt(id) || (params.demand_override && params.demand_override->contains(grid_, id)))
        return false;
      // Record first reads in layer order so a cache miss can replay the prefix safely.
      if (params.read_recorder && grid_.getWireEdge(id).getUsableSupply() > GRParams::kEpsilon)
        params.read_recorder->record(grid_, id);
    }
  }
  price = prices_[key(x, y, horizontal)];
  return true;
}

double wireMoveCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, int32_t x, int32_t y, bool is_horizontal)
{
  if (params.refinement)
    return refinedWireMoveCost(grid, net, params, x, y, is_horizontal);
  double best_cost = GRParams::kInf;
  if (params.base_planar_prices && params.base_planar_prices->lookup(net, params, x, y, is_horizontal, best_cost))
    return best_cost;
  for (int32_t layer_idx = grid.getBottomLayerIdx(); layer_idx <= grid.getTopLayerIdx(); layer_idx++) {
    if (grid.isHorizontalLayer(layer_idx) != is_horizontal) {
      continue;
    }
    GRWireEdgeId edge_id{x, y, layer_idx};
    if (!grid.hasWireEdge(edge_id)) {
      continue;
    }
    best_cost = std::min(best_cost, edgeCost(grid, net, params, edge_id, 1.0));
  }
  return best_cost;
}

namespace {
class OccupiedWireIndex
{
 public:
  void build(const GRTree& tree)
  {
    spans_.clear();
    spans_.reserve(tree.wire_list.size());
    for (const auto& [first, second] : tree.wire_list) {
      if (first.get_layer_idx() != second.get_layer_idx() || first == second)
        continue;
      const bool horizontal = first.get_y() == second.get_y();
      if (!horizontal && first.get_x() != second.get_x())
        continue;
      const auto a = horizontal ? first.get_x() : first.get_y();
      const auto b = horizontal ? second.get_x() : second.get_y();
      spans_.push_back({lineKey(first, first.get_layer_idx(), horizontal), std::min(a, b), std::max(a, b)});
    }
    if (spans_.size() < 512) {
      std::sort(spans_.begin(), spans_.end(), [](const Span& a, const Span& b) { return std::tie(a.line, a.low) < std::tie(b.line, b.low); });
    } else {
      radixSort();
    }
    size_t out = 0;
    for (const auto span : spans_) {
      if (out != 0 && spans_[out - 1].line == span.line && spans_[out - 1].high >= span.low)
        spans_[out - 1].high = std::max(spans_[out - 1].high, span.high);
      else
        spans_[out++] = span;
    }
    spans_.resize(out);
  }

  bool contains(const PlanarCoord& coord, int32_t layer) const
  {
    for (bool horizontal : {false, true}) {
      const uint64_t line = lineKey(coord, layer, horizontal);
      const int32_t pos = horizontal ? coord.get_x() : coord.get_y();
      const auto key = std::tie(line, pos);
      auto upper
          = std::upper_bound(spans_.begin(), spans_.end(), key, [](const auto& target, const Span& span) { return target < std::tie(span.line, span.low); });
      if (upper != spans_.begin() && (--upper)->line == line && upper->high >= pos)
        return true;
    }
    return false;
  }

 private:
  struct Span
  {
    uint64_t line;
    int32_t low, high;
  };
  static uint64_t lineKey(const PlanarCoord& coord, int32_t layer, bool horizontal)
  {
    const uint32_t fixed = horizontal ? coord.get_y() : coord.get_x();
    return (uint64_t(2 * uint32_t(layer) + horizontal) << 32) | fixed;
  }

  void radixSort()
  {
    // Flip the sign bit to sort lower endpoints as signed coordinates.
    scratch_.resize(spans_.size());
    auto pass = [&](auto key, unsigned bytes) {
      for (unsigned shift = 0; shift < bytes * 8; shift += 8) {
        auto digit = [&](const Span& span) { return uint8_t(key(span) >> shift); };
        std::array<size_t, 256> offsets{};
        for (const auto& span : spans_)
          ++offsets[digit(span)];
        if (offsets[digit(spans_.front())] == spans_.size())
          continue;
        size_t offset = 0;
        for (auto& count : offsets)
          offset += std::exchange(count, offset);
        for (const auto& span : spans_)
          scratch_[offsets[digit(span)]++] = span;
        spans_.swap(scratch_);
      }
    };
    pass([](const Span& span) { return uint32_t(span.low) ^ 0x80000000U; }, 4);
    pass([](const Span& span) { return span.line; }, 8);
  }

  std::vector<Span> spans_, scratch_;
};

bool validViaStack(const GRGridGraph& grid, const GRViaStack& via)
{
  return via.bottom_layer_idx >= grid.getBottomLayerIdx() && via.top_layer_idx <= grid.getTopLayerIdx() && via.bottom_layer_idx < via.top_layer_idx;
}
}

double treeCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree)
{
  double total_cost = 0.0;
  for (const GRWireSegment& wire_segment : tree.wire_list) {
    if (wire_segment.first.get_layer_idx() != wire_segment.second.get_layer_idx()) {
      continue;
    }
    double wire_cost = segmentCost(grid, net, params, wire_segment.first.get_layer_idx(), wire_segment.first, wire_segment.second);
    if (wire_cost >= GRParams::kInf) {
      return GRParams::kInf;
    }
    total_cost += wire_cost;
  }
  thread_local OccupiedWireIndex occupied;
  const bool use_index = tree.wire_list.size() > 8 && !tree.via_list.empty();
  if (use_index)
    occupied.build(tree);
  for (const GRViaStack& via_stack : tree.via_list) {
    if (!validViaStack(grid, via_stack)) {
      continue;
    }
    for (int32_t layer_idx = via_stack.bottom_layer_idx; layer_idx < via_stack.top_layer_idx; layer_idx++) {
      total_cost = addCost(total_cost, params.via_base_cost);
    }
    if (total_cost >= GRParams::kInf) {
      return GRParams::kInf;
    }
    for (int32_t layer_idx = via_stack.bottom_layer_idx; layer_idx <= via_stack.top_layer_idx; layer_idx++) {
      if (use_index ? occupied.contains(via_stack.coord, layer_idx) : isCoordLayerOccupiedByWires(tree, via_stack.coord, layer_idx)) {
        continue;
      }
      // Add each projection edge to the running total to preserve rounding.
      total_cost = accumulateViaLayerProjectionCost(grid, net, params, via_stack.coord, layer_idx, total_cost);
      if (total_cost >= GRParams::kInf) {
        return GRParams::kInf;
      }
    }
  }
  return total_cost;
}

bool isTreeFinite(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree, bool reject_nan)
{
  auto exact = [&] {
    const double cost = treeCost(grid, net, params, tree);
    return reject_nan ? cost < GRParams::kInf : !(cost >= GRParams::kInf);
  };
  const auto* costs = params.refinement;
  auto bounded = [](double value, double limit) { return value >= 0.0 && value <= limit; };
  if (!costs || costs->ap_search || costs->hotspot_search || params.read_recorder || params.trial_usage_prior || !bounded(params.unit_wire_cost, 64.0)
      || !bounded(params.cost_weight, 64.0) || !bounded(params.via_base_cost, 64.0) || !bounded(params.via_demand, 1.0)
      || !(params.congestion_hotspot_ratio >= 0.0 && params.congestion_hotspot_ratio < 1.0)
      || (params.enable_layer_balance
          && (!bounded(params.layer_balance_weight, 64.0) || !bounded(params.clock_layer_balance_weight, 64.0)
              || !bounded(params.layer_balance_start_util, 1.25) || !bounded(params.layer_balance_full_util, 1.25)
              || !bounded(params.clock_upper_target_util, 1.25))))
    return exact();

  auto* reads = costs->search_dependencies;
  thread_local std::vector<GRWireEdgeId> read_edges;
  read_edges.clear();
  // Publish reads only after proving finiteness with at most 2^16 contributions below 2^43 each.
  constexpr size_t max_steps = 65536;
  size_t steps = 0;
  auto checkEdge = [&](const GRWireEdgeId& id, bool wire) {
    if (++steps > max_steps || !grid.hasWireEdge(id))
      return false;
    const bool exempt = net.isExempt(id);
    const auto& edge = grid.getWireEdge(id);
    if (!exempt) {
      const double supply = edge.getUsableSupply();
      const double demand = costs->search_demand ? costs->search_demand->get(id, edge.getDemand()) : edge.getDemand();
      if (!(supply > GRParams::kEpsilon) || !std::isfinite(supply) || !bounded(demand, 64.0))
        return false;
    }
    if (reads)
      read_edges.push_back(id);
    if (wire && params.enable_layer_balance && !exempt) {
      const bool horizontal = grid.isHorizontalLayer(id.layer_idx);
      for (int layer = id.layer_idx; layer <= grid.getTopLayerIdx(); ++layer) {
        const GRWireEdgeId sibling{id.x, id.y, layer};
        if (grid.isHorizontalLayer(layer) != horizontal || !grid.hasWireEdge(sibling))
          continue;
        if (grid.hasUsableSupply(sibling)) {
          const auto& other = grid.getWireEdge(sibling);
          const double live = getEffectiveDemand(grid, sibling, other.getDemand(), params);
          const double demand = costs->search_demand ? costs->search_demand->get(sibling, live) : live;
          if (!std::isfinite(demand))
            return false;
        }
        if (reads)
          read_edges.push_back(sibling);
      }
    }
    return true;
  };
  for (const auto& [first, second] : tree.wire_list) {
    const int32_t layer = first.get_layer_idx();
    if (first == second || layer != second.get_layer_idx())
      continue;
    if (layer < grid.getBottomLayerIdx() || layer > grid.getTopLayerIdx())
      return exact();
    GRWireEdgeIter iter(grid, first, second);
    if (!iter.isLegal())
      return exact();
    for (; iter.isValid(); iter.next())
      if (!checkEdge(iter.getEdgeId(), true))
        return exact();
  }

  thread_local OccupiedWireIndex occupied;
  if (!tree.via_list.empty())
    occupied.build(tree);
  for (const auto& via : tree.via_list) {
    if (!validViaStack(grid, via))
      continue;
    steps += via.top_layer_idx - via.bottom_layer_idx;
    if (steps > max_steps)
      return exact();
    for (int layer = via.bottom_layer_idx; layer <= via.top_layer_idx; ++layer) {
      if (occupied.contains(via.coord, layer) || net.isAPViaSide(via.coord, layer))
        continue;
      for (GRViaEdgeIter iter(grid, via.coord, layer); iter.isValid(); iter.next()) {
        const auto& id = iter.getEdgeId();
        if (grid.hasUsableSupply(id) && !checkEdge(id, false))
          return exact();
      }
    }
  }
  if (reads)
    for (const auto& id : read_edges)
      reads->read(id.x, id.y, id.layer_idx);
  return true;
}

double treeOverflow(const GRGridGraph& grid, const GRNet& net, const GRTree& tree, const GRDemandOverride* demand_override,
                    GRReadRecorder* read_recorder)
{
  return net.getOverflow(grid, tree, demand_override, read_recorder);
}

bool isBetterResult(double old_overflow, double old_cost, double new_overflow, double new_cost)
{
  if (new_overflow < old_overflow - GRParams::kEpsilon) {
    return true;
  }
  if (new_overflow > old_overflow + GRParams::kEpsilon) {
    return false;
  }
  return new_cost < old_cost - GRParams::kEpsilon;
}

}  // namespace irt
