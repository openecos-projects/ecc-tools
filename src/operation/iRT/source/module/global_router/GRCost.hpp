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
#include <cassert>
#include <cmath>
#include <cstdint>
#include <map>
#include <span>
#include <vector>

#include "GRGridGraph.hpp"
#include "GRNet.hpp"
#include "GRParams.hpp"
#include "GridMap.hpp"
#include "PlanarRect.hpp"

namespace irt {

struct GRSearchBounds
{
  int32_t min_x = INT32_MAX, max_x = INT32_MIN, min_y = INT32_MAX, max_y = INT32_MIN;

  void include(int32_t x, int32_t y)
  {
    min_x = std::min(min_x, x);
    max_x = std::max(max_x, x);
    min_y = std::min(min_y, y);
    max_y = std::max(max_y, y);
  }
};

inline size_t grDemandEdgeCount(const GRGridGraph& grid)
{
  const size_t layers = grid.getTopLayerIdx() - grid.getBottomLayerIdx() + 1;
  const size_t count = layers * grid.getYSize() * grid.getXSize();
  assert(count <= UINT32_MAX);
  return count;
}

inline uint32_t grDemandEdgeIndex(const GRGridGraph& grid, const GRWireEdgeId& edge)
{
  assert(edge.layer_idx >= grid.getBottomLayerIdx() && edge.layer_idx <= grid.getTopLayerIdx());
  assert(edge.x >= 0 && edge.x < grid.getXSize() && edge.y >= 0 && edge.y < grid.getYSize());
  return ((uint32_t(edge.layer_idx - grid.getBottomLayerIdx()) * grid.getYSize() + edge.y) * grid.getXSize() + edge.x);
}

class GRReadRecorder
{
 public:
  void begin(const GRGridGraph& grid, std::vector<uint32_t>& edges);

  void record(const GRGridGraph& grid, const GRWireEdgeId& edge)
  {
    const uint32_t index = grDemandEdgeIndex(grid, edge);
    if (flat_) {
      if (seen_[index] == flat_epoch_) {
        return;
      }
      seen_[index] = flat_epoch_;
      edges_->push_back(index);
    } else {
      auto& slot = findSlot(index);
      if (slot.epoch == sparse_epoch_) {
        return;
      }
      slot = {index, sparse_epoch_};
      edges_->push_back(index);
      if (edges_->size() == slots_.size() / 2) {
        grow();
      }
    }
  }

 private:
  struct Slot
  {
    uint32_t edge;
    uint32_t epoch;
  };

  Slot& findSlot(uint32_t edge)
  {
    const uint32_t hash = edge * 0x9e3779b9u;
    const size_t mask = slots_.size() - 1;
    size_t index = (hash ^ (hash >> 16)) & mask;
    while (slots_[index].epoch == sparse_epoch_ && slots_[index].edge != edge) {
      index = (index + 1) & mask;
    }
    return slots_[index];
  }

  void grow();

  bool flat_ = false;
  uint16_t flat_epoch_ = 0;
  uint32_t sparse_epoch_ = 0;
  std::vector<uint32_t>* edges_ = nullptr;
  std::vector<uint16_t> seen_;
  std::vector<Slot> slots_;
};

// A worker's demand updates, keyed by the wire edge's lower endpoint.
class GRCommittedUsage;

class GRDemandOverride
{
 public:
  void reset();
  void initRipup(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& old_tree, GRReadRecorder* recorder = nullptr);
  void applyRipup(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree, GRReadRecorder* recorder = nullptr);
  void applyCommit(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree, GRReadRecorder* recorder = nullptr);
  // Publish after validating that the demand used for evaluation is current.
  void publish(GRGridGraph& grid, std::span<uint16_t> edge_epochs, uint16_t epoch, GRBasePlanarPrices* prices = nullptr) const;

  bool contains(const GRGridGraph& grid, const GRWireEdgeId& edge) const
  {
    if (edge.x < bounds_.min_x || edge.x > bounds_.max_x || edge.y < bounds_.min_y || edge.y > bounds_.max_y)
      return false;
    const uint32_t h = bloomIndex(grid, edge);
    return (bloom_[h >> 6] & (uint64_t{1} << (h & 63))) && slots_[findSlot(edge)] != 0;
  }
  void applyUsage(const GRGridGraph& grid, const GRCommittedUsage& usage, double via_demand, double sign, GRReadRecorder* recorder);

  double get(const GRGridGraph& grid, const GRWireEdgeId& edge, double live_demand) const
  {
    if (edge.x < bounds_.min_x || edge.x > bounds_.max_x || edge.y < bounds_.min_y || edge.y > bounds_.max_y) {
      return live_demand;
    }
    const uint32_t h = bloomIndex(grid, edge);
    if ((bloom_[h >> 6] & (uint64_t{1} << (h & 63))) == 0) {
      return live_demand;
    }
    const uint32_t index = slots_[findSlot(edge)];
    return index == 0 ? live_demand : entries_[index - 1].demand;
  }

 private:
  struct Entry
  {
    GRWireEdgeId edge;
    uint32_t slot;
    double demand;
    double original_demand;
  };

  static uint32_t bloomIndex(const GRGridGraph& grid, const GRWireEdgeId& edge)
  {
    return (grDemandEdgeIndex(grid, edge) * 0x9e3779b9u) >> 20;
  }

  uint32_t findSlot(const GRWireEdgeId& edge) const
  {
    const uint32_t mask = slots_.size() - 1;
    uint32_t slot = (uint64_t(edge.x) * 73856093 ^ uint64_t(edge.y) * 19349663 ^ uint64_t(edge.layer_idx) * 83492791) & mask;
    while (slots_[slot] != 0 && !grSameEdge(entries_[slots_[slot] - 1].edge, edge)) {
      slot = (slot + 1) & mask;
    }
    return slot;
  }

  void apply(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree, double sign, GRReadRecorder* recorder = nullptr);
  void add(const GRGridGraph& grid, const GRWireEdgeId& edge, double delta, const char* type, GRReadRecorder* recorder = nullptr);

  GRSearchBounds bounds_;
  std::array<uint64_t, 64> bloom_{};
  std::vector<Entry> entries_;
  std::vector<uint32_t> slots_;  // One-based entry indices, with zero marking an empty slot.
};

inline double getEffectiveDemand(const GRGridGraph& grid, const GRWireEdgeId& edge, double live_demand,
                                 const GRDemandOverride* demand_override, GRReadRecorder* read_recorder)
{
  if (read_recorder) {
    read_recorder->record(grid, edge);
  }
  return demand_override ? demand_override->get(grid, edge, live_demand) : live_demand;
}

inline double getEffectiveDemand(const GRGridGraph& grid, const GRWireEdgeId& edge, double live_demand, const GRParams& params)
{
  return getEffectiveDemand(grid, edge, live_demand, params.demand_override, params.read_recorder);
}

class GRBasePlanarPrices
{
 public:
  GRBasePlanarPrices(const GRGridGraph& grid, const GRParams& params, int threads);
  bool lookup(const GRNet& net, const GRParams& params, int32_t x, int32_t y, bool horizontal, double& price) const;
  void refresh(const GRWireEdgeId& edge);

 private:
  void update(int32_t x, int32_t y, bool horizontal);
  size_t key(int32_t x, int32_t y, bool horizontal) const { return (size_t(x) * grid_.getYSize() + y) * 2 + horizontal; }

  const GRGridGraph& grid_;
  GRParams params_;
  std::array<std::vector<int32_t>, 2> layers_;
  std::vector<double> prices_;
};

class GRMazeCostContext
{
 public:
  void init(const GridMap<PlanarRect>& gcell_map, int32_t micron_dbu, const std::vector<GRNet>& net_list,
            const std::map<int32_t, double>& net_steiner_length_map);
  double getWireLength(const PlanarCoord& first, const PlanarCoord& second) const
  {
    return std::abs(x_coord_um_list_[first.get_x()] - x_coord_um_list_[second.get_x()])
           + std::abs(y_coord_um_list_[first.get_y()] - y_coord_um_list_[second.get_y()]);
  }
  const std::vector<double>& getXCoordUm() const { return x_coord_um_list_; }
  const std::vector<double>& getYCoordUm() const { return y_coord_um_list_; }
  double getTreeLength(const GRTree& tree) const;
  double getLengthWeight(const GRParams& params) const;
  double getReweightedLengthWeight(const GRNet& net, const GRParams& params, const GRTree& tree) const;
  double getTreeCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree) const;

 private:
  std::vector<double> x_coord_um_list_;
  std::vector<double> y_coord_um_list_;
  double unit_length_um_ = 0.0;
  double getReferenceLength(int32_t net_idx) const;
  std::vector<double> reference_length_um_list_;
};

double edgeCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRWireEdgeId& edge_id, double amount = 1.0);
double viaCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const PlanarCoord& coord, int32_t below_layer_idx);
bool isCoordLayerOccupiedByWires(const GRTree& tree, const PlanarCoord& coord, int32_t layer_idx);
double grLowerLayerBlockageRatio(const GRGridGraph& grid, const GRWireEdgeId& edge_id);
double segmentCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, int32_t layer_idx, const PlanarCoord& first_coord,
                   const PlanarCoord& second_coord);
double wireMoveCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, int32_t x, int32_t y, bool is_horizontal);
double treeCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree);
bool isTreeFinite(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree, bool reject_nan = true);
double treeOverflow(const GRGridGraph& grid, const GRNet& net, const GRTree& tree, const GRDemandOverride* demand_override = nullptr,
                    GRReadRecorder* read_recorder = nullptr);
double congestionCost(const GRParams& params, double supply, double demand, double amount);
double directionCost(const GRParams& params);
double addCost(double first, double second);
bool isBetterResult(double old_overflow, double old_cost, double new_overflow, double new_cost);

}  // namespace irt
