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
#include "GRNet.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <numeric>
#include <vector>

#include "ConnectType.hpp"
#include "DataManager.hpp"
#include "GRCost.hpp"
#include "Net.hpp"
#include "Pin.hpp"
#include "Utility.hpp"

namespace irt {

void GRNet::init(Net& net, const GRGridGraph& grid)
{
  origin_net_ = &net;
  bbox_ = net.get_bounding_box();
  is_clock_ = net.get_connect_type() == ConnectType::kClock;
  pin_list_.clear();
  exempt_edges_.clear();
  tree_ = GRTree();

  int32_t bottom_layer_idx = grid.getBottomLayerIdx();
  int32_t top_layer_idx = grid.getTopLayerIdx();
  for (Pin& pin : net.get_pin_list()) {
    AccessPoint& access_point = pin.get_access_point();
    int32_t layer_idx = std::clamp(access_point.get_layer_idx(), bottom_layer_idx, top_layer_idx);
    pin_list_.push_back(GRPin{&pin, access_point.get_grid_coord(), layer_idx, access_point.get_real_coord()});
  }
  buildExemptEdgeSet(grid);
}

void GRNet::initFromPins(Net* origin_net, bool is_clock, std::vector<GRPin> pins, const GRGridGraph& grid)
{
  origin_net_ = origin_net;
  is_clock_ = is_clock;
  pin_list_ = std::move(pins);
  exempt_edges_.clear();
  tree_ = GRTree();
  bbox_ = BoundingBox();
  if (!pin_list_.empty()) {
    int32_t gx_min = pin_list_.front().grid_coord.get_x();
    int32_t gx_max = gx_min;
    int32_t gy_min = pin_list_.front().grid_coord.get_y();
    int32_t gy_max = gy_min;
    int32_t rx_min = pin_list_.front().real_coord.get_x();
    int32_t rx_max = rx_min;
    int32_t ry_min = pin_list_.front().real_coord.get_y();
    int32_t ry_max = ry_min;
    for (const GRPin& gp : pin_list_) {
      gx_min = std::min(gx_min, gp.grid_coord.get_x());
      gx_max = std::max(gx_max, gp.grid_coord.get_x());
      gy_min = std::min(gy_min, gp.grid_coord.get_y());
      gy_max = std::max(gy_max, gp.grid_coord.get_y());
      rx_min = std::min(rx_min, gp.real_coord.get_x());
      rx_max = std::max(rx_max, gp.real_coord.get_x());
      ry_min = std::min(ry_min, gp.real_coord.get_y());
      ry_max = std::max(ry_max, gp.real_coord.get_y());
    }
    bbox_.set_grid_rect(PlanarRect(gx_min, gy_min, gx_max, gy_max));
    bbox_.set_real_rect(PlanarRect(rx_min, ry_min, rx_max, ry_max));
  }
  buildExemptEdgeSet(grid);
}

// exempt the edge where AP lives
void GRNet::buildExemptEdgeSet(const GRGridGraph& grid)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  for (GRPin& gr_pin : pin_list_) {
    Pin* pin = gr_pin.pin;
    int32_t layer_idx = gr_pin.layer_idx;
    bool is_horizontal = grid.isHorizontalLayer(layer_idx);
    // the nearest edge for macro pin
    MacroPinEdge macro_pin_edge = pin ? pin->get_macro_pin_edge() : MacroPinEdge::kNone;
    bool is_vertical_macro_edge = macro_pin_edge == MacroPinEdge::kNorth || macro_pin_edge == MacroPinEdge::kSouth;
    bool is_horizontal_macro_edge = macro_pin_edge == MacroPinEdge::kEast || macro_pin_edge == MacroPinEdge::kWest;
    bool toward_low = false;
    if ((is_horizontal && is_horizontal_macro_edge) || (!is_horizontal && is_vertical_macro_edge)) {
      toward_low = macro_pin_edge == MacroPinEdge::kSouth || macro_pin_edge == MacroPinEdge::kWest;
    } else {
      PlanarRect gcell_rect = RTUTIL.getRealRectByGCell(gr_pin.grid_coord, gcell_axis);
      PlanarCoord gcell_mid_coord = gcell_rect.getMidPoint();
      PlanarCoord real_coord = pin ? pin->get_access_point().get_real_coord() : gr_pin.real_coord;
      if (is_horizontal) {
        if (real_coord.get_x() < gcell_mid_coord.get_x()) {
          toward_low = true;
        } else if (real_coord.get_x() > gcell_mid_coord.get_x()) {
          toward_low = false;
        } else {
          toward_low = bbox_.get_grid_rect().getMidPoint().get_x() < gr_pin.grid_coord.get_x();
        }
      } else {
        if (real_coord.get_y() < gcell_mid_coord.get_y()) {
          toward_low = true;
        } else if (real_coord.get_y() > gcell_mid_coord.get_y()) {
          toward_low = false;
        } else {
          toward_low = bbox_.get_grid_rect().getMidPoint().get_y() < gr_pin.grid_coord.get_y();
        }
      }
    }

    int32_t direction = toward_low ? -1 : 1;
    if (is_horizontal) {
      if (direction < 0 && gr_pin.grid_coord.get_x() == 0) {
        direction = 1;
      } else if (direction > 0 && gr_pin.grid_coord.get_x() == grid.getXSize() - 1) {
        direction = -1;
      }
    } else {
      if (direction < 0 && gr_pin.grid_coord.get_y() == 0) {
        direction = 1;
      } else if (direction > 0 && gr_pin.grid_coord.get_y() == grid.getYSize() - 1) {
        direction = -1;
      }
    }
    GRWireEdgeId edge_id = getEscapeEdgeId(gr_pin.grid_coord.get_x(), gr_pin.grid_coord.get_y(), is_horizontal, direction, layer_idx);
    if (!grid.hasWireEdge(edge_id)) {
      continue;
    }
    exempt_edges_.push_back(edge_id);

    if (pin && (pin->get_is_macro() || pin->get_is_pad())) {
      addPinEscapeCorridor(grid, gr_pin, is_horizontal, direction);
    }
  }
  std::sort(exempt_edges_.begin(), exempt_edges_.end());
  exempt_edges_.erase(std::unique(exempt_edges_.begin(), exempt_edges_.end(), grSameEdge), exempt_edges_.end());
}

// macro body may still block the neighboring gcell, open at most one more gcell outward.
void GRNet::addPinEscapeCorridor(const GRGridGraph& grid, const GRPin& gr_pin, bool is_horizontal, int32_t direction)
{
  int32_t layer_idx = gr_pin.layer_idx;
  int32_t x = gr_pin.grid_coord.get_x();
  int32_t y = gr_pin.grid_coord.get_y();
  int32_t next_x = x + (is_horizontal ? direction : 0);
  int32_t next_y = y + (is_horizontal ? 0 : direction);
  if (next_x < 0 || next_x >= grid.getXSize() || next_y < 0 || next_y >= grid.getYSize()) {
    return;
  }
  GRWireEdgeId next_edge_id = getEscapeEdgeId(next_x, next_y, is_horizontal, direction, layer_idx);
  if (!grid.hasWireEdge(next_edge_id)) {
    return;
  }
  if (!grid.hasUsableSupply(next_edge_id)) {
    exempt_edges_.push_back(next_edge_id);
  }
}

GRWireEdgeId GRNet::getEscapeEdgeId(int32_t x, int32_t y, bool is_horizontal, int32_t direction, int32_t layer_idx) const
{
  if (is_horizontal) {
    return GRWireEdgeId{direction > 0 ? x : x - 1, y, layer_idx};
  }
  return GRWireEdgeId{x, direction > 0 ? y : y - 1, layer_idx};
}

void GRNet::refreshExemptEdgeSet(const GRGridGraph& grid)
{
  exempt_edges_.clear();
  buildExemptEdgeSet(grid);
}

void GRNet::commitUsage(GRGridGraph& grid, const GRParams& params, const GRTree& tree, std::span<uint16_t> edge_epochs,
                        uint16_t epoch) const
{
  updateUsage(grid, params, tree, 1.0, edge_epochs, epoch);
}

void GRNet::markUsageEpochs(const GRGridGraph& grid, const GRTree& tree, std::span<uint16_t> edge_epochs, uint16_t epoch) const
{
  auto mark = [&](const GRWireEdgeId& id) { edge_epochs[grDemandEdgeIndex(grid, id)] = epoch; };
  visitUsage(grid, tree, mark, mark);
}

void GRNet::ripupUsage(GRGridGraph& grid, const GRParams& params, const GRTree& tree) const
{
  updateUsage(grid, params, tree, -1.0);
}

void GRNet::updateUsage(GRGridGraph& grid, const GRParams& params, const GRTree& tree, double sign, std::span<uint16_t> edge_epochs,
                        uint16_t epoch) const
{
  auto update = [&](const GRWireEdgeId& id, double delta, const char* type) {
    auto& demand = grid.getWireEdge(id).routing_demand;
    const double next = GRGridGraph::updatedDemand(demand, delta, type);
    if (!edge_epochs.empty() && std::bit_cast<uint64_t>(demand) != std::bit_cast<uint64_t>(next)) {
      edge_epochs[grDemandEdgeIndex(grid, id)] = epoch;
    }
    demand = next;
  };
  visitUsage(
      grid, tree, [&](const auto& edge) { update(edge, sign, "wire edge"); },
      [&](const auto& edge) { update(edge, sign * params.via_demand, "via projection"); });
}

void GRDemandOverride::initRipup(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& old_tree,
                                 GRReadRecorder* recorder)
{
  reset();
  applyRipup(grid, net, params, old_tree, recorder);
}

void GRDemandOverride::applyRipup(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree,
                                    GRReadRecorder* recorder)
{
  apply(grid, net, params, tree, -1.0, recorder);
}

void GRDemandOverride::applyCommit(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree,
                                    GRReadRecorder* recorder)
{
  apply(grid, net, params, tree, 1.0, recorder);
}

void GRDemandOverride::apply(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree, double sign,
                             GRReadRecorder* recorder)
{
  net.visitUsage(
      grid, tree, [&](const auto& edge) { add(grid, edge, sign, "wire edge", recorder); },
      [&](const auto& edge) { add(grid, edge, sign * params.via_demand, "via projection", recorder); });
}

GRNet::UsageScratch& GRNet::usageScratch()
{
  thread_local UsageScratch scratch;
  return scratch;
}

void GRNet::buildWireEdges(const GRGridGraph& grid, const GRTree& tree, std::vector<GRWireEdgeId>& wires)
{
  wires.clear();
  for (const auto& segment : tree.wire_list)
    for (GRWireEdgeIter iter(grid, segment.first, segment.second); iter.isValid(); iter.next())
      wires.push_back(iter.getEdgeId());
  std::sort(wires.begin(), wires.end());
  wires.erase(std::unique(wires.begin(), wires.end(), grSameEdge), wires.end());
}

void GRNet::buildViaEdges(const GRGridGraph& grid, const GRTree& tree, std::span<const GRPin> pins, UsageScratch& work) const
{
  const bool packed = grCanPackCoord(grid.getXSize() - 1, grid.getYSize() - 1, grid.getTopLayerIdx())
                      && std::all_of(work.wires.begin(), work.wires.end(), [&](const auto& edge) {
                           const bool horizontal = grid.isHorizontalLayer(edge.layer_idx);
                           return grCanPackCoord(edge.x, edge.y, edge.layer_idx)
                                  && grCanPackCoord(edge.x + int(horizontal), edge.y + int(!horizontal), edge.layer_idx);
                         })
                      && std::all_of(pins.begin(), pins.end(), [](const auto& pin) {
                           return grCanPackCoord(pin.grid_coord.get_x(), pin.grid_coord.get_y(), pin.layer_idx);
                         });
  work.occupied.clear();
  work.wide_occupied.clear();
  work.vias.clear();
  auto occupy = [&](int32_t x, int32_t y, int32_t layer) {
    if (packed)
      work.occupied.push_back(grPackCoord(x, y, layer));
    else
      work.wide_occupied.push_back({x, y, layer});
  };
  for (const auto& edge : work.wires) {
    occupy(edge.x, edge.y, edge.layer_idx);
    const bool horizontal = grid.isHorizontalLayer(edge.layer_idx);
    occupy(edge.x + int(horizontal), edge.y + int(!horizontal), edge.layer_idx);
  }
  for (const auto& pin : pins)
    occupy(pin.grid_coord.get_x(), pin.grid_coord.get_y(), pin.layer_idx);
  if (packed) {
    std::sort(work.occupied.begin(), work.occupied.end());
    work.occupied.erase(std::unique(work.occupied.begin(), work.occupied.end()), work.occupied.end());
  } else {
    std::sort(work.wide_occupied.begin(), work.wide_occupied.end());
    work.wide_occupied.erase(std::unique(work.wide_occupied.begin(), work.wide_occupied.end(), grSameEdge), work.wide_occupied.end());
  }
  auto occupied = [&](int32_t x, int32_t y, int32_t layer) {
    if (!packed)
      return std::binary_search(work.wide_occupied.begin(), work.wide_occupied.end(), GRWireEdgeId{x, y, layer});
    return grCanPackCoord(x, y, layer)
           && std::binary_search(work.occupied.begin(), work.occupied.end(), grPackCoord(x, y, layer));
  };
  for (const GRViaStack& via_stack : tree.via_list) {
    if (via_stack.bottom_layer_idx < grid.getBottomLayerIdx() || via_stack.top_layer_idx > grid.getTopLayerIdx()
        || via_stack.bottom_layer_idx >= via_stack.top_layer_idx) {
      continue;
    }
    for (int32_t layer_idx = via_stack.bottom_layer_idx; layer_idx <= via_stack.top_layer_idx; layer_idx++) {
      if (occupied(via_stack.coord.get_x(), via_stack.coord.get_y(), layer_idx)) {
        continue;
      }
      for (GRViaEdgeIter iter(grid, via_stack.coord, layer_idx); iter.isValid(); iter.next()) {
        const GRWireEdgeId& edge_id = iter.getEdgeId();
        if (isExempt(edge_id) || !grid.hasUsableSupply(edge_id)) {
          continue;
        }
        work.vias.push_back(edge_id);
      }
    }
  }

  // Keep the first occurrence of each edge in via-list order.
  auto& order = work.via_order;
  order.resize(work.vias.size());
  std::iota(order.begin(), order.end(), size_t{0});
  std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    if (grSameEdge(work.vias[a], work.vias[b]))
      return a < b;
    return work.vias[a] < work.vias[b];
  });
  for (size_t i = order.size(); i > 1; --i)
    if (grSameEdge(work.vias[order[i - 1]], work.vias[order[i - 2]]))
      work.vias[order[i - 1]].layer_idx = -1;
  work.vias.erase(std::remove_if(work.vias.begin(), work.vias.end(), [](const auto& edge) { return edge.layer_idx < 0; }), work.vias.end());
}

bool GRNet::isAPViaSide(const PlanarCoord& coord, int32_t layer_idx) const
{
  for (const GRPin& gr_pin : pin_list_) {
    if (gr_pin.grid_coord == coord && gr_pin.layer_idx == layer_idx) {
      return true;
    }
  }
  return false;
}

bool GRNet::hasOverflow(const GRGridGraph& grid) const
{
  return getOverflow(grid, tree_) > GRParams::kEpsilon;
}

double GRNet::getOverflow(const GRGridGraph& grid, const GRTree& tree, const GRDemandOverride* demand_override,
                          GRReadRecorder* read_recorder) const
{
  double total_overflow = 0.0;
  auto accumulate = [&](const GRWireEdgeId& id) {
    const auto& edge = grid.getWireEdge(id);
    total_overflow += std::max(0.0, getEffectiveDemand(grid, id, edge.getDemand(), demand_override, read_recorder) - edge.getUsableSupply());
  };
  visitUsage(
      grid, tree, [&](const auto& edge) {
        if (grid.hasWireEdge(edge))
          accumulate(edge);
      },
      accumulate);
  return total_overflow;
}

}  // namespace irt
