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
#include <cstdint>
#include <deque>
#include <vector>

#include "GRCost.hpp"
#include "GRNet.hpp"
#include "GRParams.hpp"
#include "PlanarCoord.hpp"
#include "refinement/GRRefinementCore.hpp"

namespace irt {

struct GRMazeWorkspace
{
  static constexpr double kNoEdgeCost = -1.0;

  GRMazeWorkspace() = default;
  GRMazeWorkspace(const GRMazeWorkspace&) = delete;
  GRMazeWorkspace& operator=(const GRMazeWorkspace&) = delete;

  void init(int32_t x_size, int32_t y_size, bool force_paged = false);
  void beginNet();
  void trimPages();
  void beginTree() { ++tree_epoch; }
  void clearSearch();
  double& edgeCost(int32_t state);
  double& edgeCostAt(int32_t x, int32_t y, int32_t dir);
  uint64_t& treeSeen(const PlanarCoord& coord);
  bool isTreeSeen(const PlanarCoord& coord) const;
  void setCost(int32_t state, double cost, int32_t parent_state);
  void setClosed(int32_t state);
  bool searchPath(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const GRMazeCostContext& cost_context, double length_weight,
                  const PlanarCoord& target, const std::vector<PlanarCoord>& tree_coords, std::vector<PlanarCoord>& path,
                  const GRSpeculativeTarget* cancel, const GRSearchBounds* bounds);

  int32_t x_size = 0;
  int32_t y_size = 0;
  struct State
  {
    double g = GRParams::kInf;
    int32_t parent = -1;
    uint8_t closed = 0;
  };
  static_assert(sizeof(State) == 16);
  State& stateAt(int32_t state);
  State* statePairAt(int32_t x, int32_t y);
  void setCost(State& entry, int32_t state, double cost, int32_t parent_state);
  GRNetScratchMap<bool, uint32_t> reachable;
  uint64_t tree_epoch = 0;
  std::vector<GRMazeQueueNode> queue_storage;

 private:
  static constexpr int32_t kTileSide = 16;
  static constexpr int32_t kTileCells = kTileSide * kTileSide;
  struct Page
  {
    size_t tile;
    uint64_t search_epoch = 0, cost_epoch = 0;
    std::array<State, 2 * kTileCells> states;
    std::array<double, 2 * kTileCells> costs;
    std::array<uint64_t, kTileCells> seen{};
  };
  template <bool Paged>
  bool searchPathImpl(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const GRMazeCostContext& cost_context, double length_weight,
                      const PlanarCoord& target, const std::vector<PlanarCoord>& tree_coords, std::vector<PlanarCoord>& path,
                      const GRSpeculativeTarget* cancel, const GRSearchBounds* bounds);
  Page& pageAt(int32_t x, int32_t y);
  Page* searchPageAt(int32_t x, int32_t y);
  void preparePageCosts(Page& page)
  {
    if (page.cost_epoch != cost_epoch_) {
      page.costs.fill(kNoEdgeCost);
      page.cost_epoch = cost_epoch_;
    }
  }
  double& pageCostAt(Page& page, int32_t off, int32_t dir)
  {
    preparePageCosts(page);
    return page.costs[(off << 1) + dir];
  }
  size_t tileIndex(int32_t x, int32_t y) const { return size_t(uint32_t(y) >> 4) * tiles_x_ + (uint32_t(x) >> 4); }
  static int32_t offset(int32_t x, int32_t y) { return (y & 15) * kTileSide + (x & 15); }
  int32_t tiles_x_ = 0;
  std::vector<Page*> directory_;
  std::deque<Page> pages_;
  uint64_t search_epoch_ = 1, cost_epoch_ = 1;
  std::vector<State> states;
  std::vector<int32_t> search_touched;
  std::vector<double> edge_cost;
  std::vector<int32_t> cost_touched;
  std::vector<uint64_t> tree_seen;
  std::vector<PlanarCoord> reverse_path;
};

bool buildMazePathList(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const GRMazeCostContext& cost_context, double length_weight,
                       GRMazeWorkspace& workspace, std::vector<std::vector<PlanarCoord>>& path_list, const GRSpeculativeTarget* cancel = nullptr,
                       const GRSearchBounds* bounds = nullptr);

bool buildLimitedMazePathList(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const GRMazeCostContext& context, double length_weight,
                              GRMazeWorkspace& workspace, std::vector<std::vector<PlanarCoord>>& paths, GRMazeWireLimit* wire_limit,
                              bool reuse_edge_costs = false, const GRSpeculativeTarget* cancel = nullptr,
                              const GRSearchBounds* bounds = nullptr);

}  // namespace irt
