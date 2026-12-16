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
#include "GRMaze.hpp"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

#include "GRCost.hpp"
#include "refinement/GRRefinementCore.hpp"

namespace irt {

namespace {

int32_t getState(int32_t x, int32_t y, int32_t dir, int32_t x_size)
{
  return (y * x_size + x) * 2 + dir;
}

int32_t getStateX(int32_t state, int32_t x_size)
{
  return (state / 2) % x_size;
}

int32_t getStateY(int32_t state, int32_t x_size)
{
  return (state / 2) / x_size;
}

template <class Inside>
bool mayReachTree(const GRNet& net, const GRGridGraph& grid, GRMazeWorkspace& workspace, const PlanarCoord& target, const PlanarCoord& root,
                  const GRSearchBounds* bounds, const Inside& inside)
{
  const bool root_in_grid = root.get_x() >= 0 && root.get_x() < workspace.x_size && root.get_y() >= 0 && root.get_y() < workspace.y_size;
  if (root_in_grid) {
    const bool same_component = grid.staticComponent(target.get_x(), target.get_y()) == grid.staticComponent(root.get_x(), root.get_y());
    if (same_component && !bounds)
      return true;
    // With no exemptions, every tree vertex is in the root's component.
    if (!same_component && net.getExemptEdges().empty())
      return false;
  }

  constexpr size_t cap = 256;
  std::array<PlanarCoord, cap> queue;
  auto& seen = workspace.reachable;
  seen.begin(cap, true);
  auto index = [&](int x, int y) { return uint32_t(y) * workspace.x_size + x; };
  seen.getOrInsert(index(target.get_x(), target.get_y())) = true;
  queue[0] = target;
  size_t end = 1;
  for (size_t head = 0; head < end; ++head) {
    const auto& coord = queue[head];
    if (workspace.isTreeSeen(coord))
      return true;
    const int x = coord.get_x(), y = coord.get_y();
    for (int dir = 0; dir < 2; ++dir) {
      for (int step : {1, -1}) {
        const int nx = x + (dir == 0 ? step : 0), ny = y + (dir == 1 ? step : 0);
        if (!inside(nx, ny) || seen.find(index(nx, ny)))
          continue;
        const int ex = std::min(x, nx), ey = std::min(y, ny);
        if (!grid.staticWire(ex, ey, dir)) {
          const bool exempt = std::any_of(net.getExemptEdges().begin(), net.getExemptEdges().end(), [&](const auto& id) {
            return id.x == ex && id.y == ey && id.layer_idx >= grid.getBottomLayerIdx() && id.layer_idx <= grid.getTopLayerIdx()
                   && grid.isHorizontalLayer(id.layer_idx) == (dir == 0) && grid.hasWireEdge(id);
          });
          if (!exempt)
            continue;
        }
        if (end == cap)
          return true;
        seen.getOrInsert(index(nx, ny)) = true;
        queue[end++] = PlanarCoord(nx, ny);
      }
    }
  }
  return false;
}

}  // namespace

template <bool Paged>
bool GRMazeWorkspace::searchPathImpl(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const GRMazeCostContext& cost_context,
                                    double length_weight, const PlanarCoord& target, const std::vector<PlanarCoord>& tree_coords,
                                    std::vector<PlanarCoord>& path, const GRSpeculativeTarget* cancel, const GRSearchBounds* bounds)
{
  const GRSearchBounds window = bounds ? *bounds : GRSearchBounds{0, x_size - 1, 0, y_size - 1};
  const int32_t min_x = std::max(0, window.min_x), max_x = std::min(x_size - 1, window.max_x);
  const int32_t min_y = std::max(0, window.min_y), max_y = std::min(y_size - 1, window.max_y);
  auto inside = [&](int32_t x, int32_t y) { return x >= min_x && x <= max_x && y >= min_y && y <= max_y; };
  const int32_t tx = target.get_x(), ty = target.get_y();
  if (!inside(tx, ty))
    return false;
  // Run A* when recording a failure witness to capture its exact read order.
  if (grid.hasStaticConnectivity() && (!params.refinement || !params.refinement->search_dependencies)
      && !mayReachTree(net, grid, *this, target, tree_coords.front(), bounds, inside))
    return false;

  const auto& xs = cost_context.getXCoordUm();
  const auto& ys = cost_context.getYCoordUm();
  const double tx_um = xs[tx], ty_um = ys[ty], unit_wire = params.unit_wire_cost;
  const bool packed_coords = x_size <= UINT16_MAX && y_size <= UINT16_MAX;
  auto pairAt = [&](int32_t x, int32_t y, int32_t state) {
    if constexpr (Paged)
      return searchPageAt(x, y)->states.data() + (offset(x, y) << 1);
    else
      return states.data() + (state & ~1);
  };
  auto saveCost = [&](State& entry, int32_t state, double cost, int32_t parent) {
    if constexpr (!Paged) {
      if (entry.g == GRParams::kInf)
        search_touched.push_back(state);
    }
    entry.g = cost;
    entry.parent = parent;
  };

  clearSearch();
  GRReusableMazeQueue queue(queue_storage);
  auto push = [&](double priority, int32_t state, int32_t x, int32_t y) {
    queue.push(GRMazeQueueNode{priority, state, uint16_t(x), uint16_t(y)});
  };
  for (const auto& coord : tree_coords) {
    const int32_t x = coord.get_x(), y = coord.get_y();
    if (!inside(x, y))
      continue;
    const double priority = unit_wire * double(std::abs(x - tx) + std::abs(y - ty))
                            + length_weight * (std::abs(xs[x] - tx_um) + std::abs(ys[y] - ty_um));
    const int32_t state = getState(x, y, 0, x_size);
    auto* pair = pairAt(x, y, state);
    for (int32_t dir = 0; dir < 2; ++dir) {
      saveCost(pair[dir], state + dir, 0.0, -1);
      push(priority, state + dir, x, y);
    }
  }

  const double turn_step_cost = directionCost(params);
  int32_t goal_state = -1;
  size_t pops = 0;
  while (!queue.empty()) {
    const auto current = queue.top();
    queue.pop();
    if ((++pops & 255) == 0 && cancel && cancel->superseded())
      return false;
    const int32_t state = current.state, dir = state & 1;
    int32_t x = current.x, y = current.y;
    if (!packed_coords) {
      const int32_t cell = state >> 1;
      y = cell / x_size;
      x = cell - y * x_size;
    }

    Page* cur_page = nullptr;
    State* pair;
    const int32_t lx = x & 15, ly = y & 15, off = (ly << 4) | lx;
    if constexpr (Paged) {
      cur_page = searchPageAt(x, y);
      pair = cur_page->states.data() + (off << 1);
    } else {
      pair = states.data() + (state & ~1);
    }
    auto& entry = pair[dir];
    if (entry.closed != 0)
      continue;
    entry.closed = 1;
    if (x == tx && y == ty) {
      goal_state = state;
      break;
    }

    if constexpr (Paged)
      preparePageCosts(*cur_page);
    const double current_cost = entry.g;
    const bool horizontal = dir == 0;
    const double x_um = xs[x], y_um = ys[y];
    const int32_t dx_abs = std::abs(x - tx), dy_abs = std::abs(y - ty);
    const double dx_um = std::abs(x_um - tx_um), dy_um = std::abs(y_um - ty_um);
    for (int32_t step : {1, -1}) {
      const int32_t next_x = horizontal ? x + step : x, next_y = horizontal ? y : y + step;
      if (!inside(next_x, next_y))
        continue;
      const int32_t edge_x = step > 0 ? x : next_x, edge_y = step > 0 ? y : next_y;
      const int32_t next_state = state + (horizontal ? 2 * step : 2 * x_size * step);
      bool same_tile = false;
      double* cached_cost;
      if constexpr (Paged) {
        const int32_t local = horizontal ? lx : ly;
        same_tile = step > 0 ? local < 15 : local > 0;
        const int32_t edge_off = step > 0 ? off : off - (horizontal ? 1 : 16);
        cached_cost = same_tile ? &cur_page->costs[(edge_off << 1) + dir] : &edgeCostAt(edge_x, edge_y, dir);
      } else {
        const int32_t edge_state = step > 0 ? state : next_state;
        cached_cost = edge_cost.data() + edge_state;
        if (*cached_cost == kNoEdgeCost)
          cost_touched.push_back(edge_state);
      }
      if (*cached_cost == kNoEdgeCost)
        *cached_cost = wireMoveCost(grid, net, params, edge_x, edge_y, horizontal);
      const double next_um = horizontal ? xs[next_x] : ys[next_y];
      const double step_len = std::abs((horizontal ? x_um : y_um) - next_um);
      const double wire_cost = addCost(*cached_cost, length_weight * step_len);
      if (wire_cost >= GRParams::kInf)
        continue;

      const double next_cost = addCost(current_cost, wire_cost);
      State* next;
      if constexpr (Paged) {
        next = same_tile ? pair + (horizontal ? 2 * step : 32 * step + 1) : statePairAt(next_x, next_y) + dir;
      } else {
        next = states.data() + next_state;
      }
      if (next_cost < next->g) {
        saveCost(*next, next_state, next_cost, state);
        const double h_next = horizontal
                                  ? unit_wire * double(std::abs(next_x - tx) + dy_abs) + length_weight * (std::abs(next_um - tx_um) + dy_um)
                                  : unit_wire * double(dx_abs + std::abs(next_y - ty)) + length_weight * (dx_um + std::abs(next_um - ty_um));
        push(addCost(next_cost, h_next), next_state, next_x, next_y);
      }
    }
    const int32_t turn_state = state ^ 1;
    const double turn_cost = addCost(current_cost, turn_step_cost);
    auto& turn = pair[dir ^ 1];
    if (turn_cost < turn.g) {
      saveCost(turn, turn_state, turn_cost, state);
      const double curr_h = unit_wire * double(dx_abs + dy_abs) + length_weight * (dx_um + dy_um);
      push(addCost(turn_cost, curr_h), turn_state, x, y);
    }
  }
  if (goal_state < 0)
    return false;

  reverse_path.clear();
  for (int32_t state = goal_state; state != -1;) {
    const int32_t cell = state >> 1, y = cell / x_size, x = cell - y * x_size;
    reverse_path.emplace_back(x, y);
    state = pairAt(x, y, state)[state & 1].parent;
  }
  path.clear();
  for (auto it = reverse_path.rbegin(); it != reverse_path.rend(); ++it) {
    if (path.empty() || path.back() != *it)
      path.push_back(*it);
  }
  return path.size() >= 2;
}

bool GRMazeWorkspace::searchPath(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const GRMazeCostContext& cost_context,
                                double length_weight, const PlanarCoord& target, const std::vector<PlanarCoord>& tree_coords,
                                std::vector<PlanarCoord>& path, const GRSpeculativeTarget* cancel, const GRSearchBounds* bounds)
{
  if (directory_.empty())
    return searchPathImpl<false>(net, grid, params, cost_context, length_weight, target, tree_coords, path, cancel, bounds);
  return searchPathImpl<true>(net, grid, params, cost_context, length_weight, target, tree_coords, path, cancel, bounds);
}

static bool buildMazePaths(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const GRMazeCostContext& cost_context, double length_weight,
                           GRMazeWorkspace& workspace, std::vector<std::vector<PlanarCoord>>& path_list, GRMazeWireLimit* wire_limit,
                           bool reuse_edge_costs, const GRSpeculativeTarget* cancel, const GRSearchBounds* bounds)
{
  path_list.clear();
  if (reuse_edge_costs)
    workspace.beginTree();
  else
    workspace.beginNet();
  if (net.get_pin_list().empty()) {
    return false;
  }
  const PlanarCoord& root_coord = net.get_pin_list().front().grid_coord;
  std::vector<PlanarCoord> tree_coord_list{root_coord};
  std::vector<PlanarCoord> pending_terminal_list;
  auto inGrid = [&](const PlanarCoord& coord) {
    return coord.get_x() >= 0 && coord.get_x() < workspace.x_size && coord.get_y() >= 0 && coord.get_y() < workspace.y_size;
  };
  GRNetScratchMap<bool, uint64_t> outside;
  bool has_outside = false;
  for (const GRPin& gr_pin : net.get_pin_list()) {
    const PlanarCoord& coord = gr_pin.grid_coord;
    if (inGrid(coord)) {
      auto& seen = workspace.treeSeen(coord);
      if (seen == workspace.tree_epoch)
        continue;
      seen = workspace.tree_epoch;
    } else {
      if (!has_outside) {
        outside.begin(0);
        has_outside = true;
      }
      const uint64_t key = (uint64_t(uint32_t(coord.get_x())) << 32) | uint32_t(coord.get_y());
      if (outside.find(key))
        continue;
      outside.getOrInsert(key) = true;
    }
    if (coord != root_coord)
      pending_terminal_list.push_back(coord);
  }
  workspace.beginTree();
  if (inGrid(root_coord))
    workspace.treeSeen(root_coord) = workspace.tree_epoch;
  if (pending_terminal_list.empty()) {
    return true;
  }

  if (wire_limit)
    wire_limit->begin(root_coord, pending_terminal_list);
  auto findPath = [&](const PlanarCoord& target, std::vector<PlanarCoord>& path) {
    return workspace.searchPath(net, grid, params, cost_context, length_weight, target, tree_coord_list, path, cancel, bounds);
  };
  if (pending_terminal_list.size() == 1) {
    std::vector<PlanarCoord> path;
    if (!findPath(pending_terminal_list.front(), path))
      return false;
    if (wire_limit && wire_limit->exceedsAfter(path))
      return false;
    path_list.push_back(std::move(path));
    return true;
  }
  std::vector<int32_t> nearest;
  nearest.reserve(pending_terminal_list.size());
  for (const auto& terminal : pending_terminal_list)
    nearest.push_back(std::abs(root_coord.get_x() - terminal.get_x()) + std::abs(root_coord.get_y() - terminal.get_y()));
  while (!pending_terminal_list.empty()) {
    const size_t nearest_idx = std::min_element(nearest.begin(), nearest.end()) - nearest.begin();
    PlanarCoord target = pending_terminal_list[nearest_idx];
    std::vector<PlanarCoord> path;
    if (!findPath(target, path)) {
      return false;
    }
    for (size_t j = 0; j < path.size(); ++j) {
      const auto& coord = path[j];
      auto& seen = workspace.treeSeen(coord);
      if (seen == workspace.tree_epoch) {
        // Disable the partial length bound when a second tree intersection can create a removable cycle.
        if (j != 0)
          wire_limit = nullptr;
        continue;
      }
      seen = workspace.tree_epoch;
      tree_coord_list.push_back(coord);
      for (size_t i = 0; i < pending_terminal_list.size(); ++i) {
        const auto& terminal = pending_terminal_list[i];
        nearest[i] = std::min(nearest[i], std::abs(coord.get_x() - terminal.get_x()) + std::abs(coord.get_y() - terminal.get_y()));
      }
    }
    if (wire_limit && wire_limit->exceedsAfter(path))
      return false;
    path_list.push_back(std::move(path));
    size_t remaining = 0;
    for (size_t i = 0; i < pending_terminal_list.size(); ++i) {
      if (workspace.isTreeSeen(pending_terminal_list[i]))
        continue;
      pending_terminal_list[remaining] = pending_terminal_list[i];
      nearest[remaining++] = nearest[i];
    }
    pending_terminal_list.resize(remaining);
    nearest.resize(remaining);
  }
  return true;
}

bool buildMazePathList(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const GRMazeCostContext& context, double length_weight,
                       GRMazeWorkspace& workspace, std::vector<std::vector<PlanarCoord>>& paths, const GRSpeculativeTarget* cancel,
                       const GRSearchBounds* bounds)
{
  return buildMazePaths(net, grid, params, context, length_weight, workspace, paths, nullptr, false, cancel, bounds);
}

bool buildLimitedMazePathList(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const GRMazeCostContext& context, double length_weight,
                              GRMazeWorkspace& workspace, std::vector<std::vector<PlanarCoord>>& paths, GRMazeWireLimit* wire_limit,
                              bool reuse_edge_costs, const GRSpeculativeTarget* cancel, const GRSearchBounds* bounds)
{
  return buildMazePaths(net, grid, params, context, length_weight, workspace, paths, wire_limit, reuse_edge_costs, cancel, bounds);
}

void GRMazeWorkspace::init(int32_t x_size_, int32_t y_size_, bool force_paged)
{
  const size_t cells = size_t(x_size_) * y_size_;
  const bool paged = force_paged || cells > 65536;
  if (x_size == x_size_ && y_size == y_size_ && paged == !directory_.empty())
    return;
  x_size = x_size_;
  y_size = y_size_;
  states = std::vector<State>(paged ? 0 : 2 * cells);
  edge_cost = std::vector<double>(paged ? 0 : 2 * cells, kNoEdgeCost);
  tree_seen = std::vector<uint64_t>(paged ? 0 : cells);
  search_touched.clear();
  cost_touched.clear();
  pages_.clear();
  tiles_x_ = (x_size + kTileSide - 1) / kTileSide;
  directory_.assign(paged ? size_t(tiles_x_) * ((y_size + kTileSide - 1) / kTileSide) : 0, nullptr);
  tree_epoch = 0;
  search_epoch_ = cost_epoch_ = 1;
}

GRMazeWorkspace::Page& GRMazeWorkspace::pageAt(int32_t x, int32_t y)
{
  const size_t tile = tileIndex(x, y);
  auto*& page = directory_[tile];
  if (!page) {
    pages_.emplace_back();
    page = &pages_.back();
    page->tile = tile;
    page->search_epoch = search_epoch_;
  }
  return *page;
}

GRMazeWorkspace::Page* GRMazeWorkspace::searchPageAt(int32_t x, int32_t y)
{
  auto& page = pageAt(x, y);
  if (page.search_epoch != search_epoch_) {
    page.states.fill(State{});
    page.search_epoch = search_epoch_;
  }
  return &page;
}

GRMazeWorkspace::State& GRMazeWorkspace::stateAt(int32_t state)
{
  if (directory_.empty())
    return states[state];
  return statePairAt(getStateX(state, x_size), getStateY(state, x_size))[state & 1];
}

GRMazeWorkspace::State* GRMazeWorkspace::statePairAt(int32_t x, int32_t y)
{
  if (directory_.empty())
    return states.data() + getState(x, y, 0, x_size);
  return searchPageAt(x, y)->states.data() + (offset(x, y) << 1);
}

double& GRMazeWorkspace::edgeCost(int32_t state)
{
  return edgeCostAt(getStateX(state, x_size), getStateY(state, x_size), state & 1);
}

double& GRMazeWorkspace::edgeCostAt(int32_t x, int32_t y, int32_t dir)
{
  if (directory_.empty()) {
    const int32_t state = getState(x, y, dir, x_size);
    if (edge_cost[state] == kNoEdgeCost)
      cost_touched.push_back(state);
    return edge_cost[state];
  }
  return pageCostAt(pageAt(x, y), offset(x, y), dir);
}

uint64_t& GRMazeWorkspace::treeSeen(const PlanarCoord& coord)
{
  const int32_t x = coord.get_x(), y = coord.get_y();
  return directory_.empty() ? tree_seen[size_t(y) * x_size + x] : pageAt(x, y).seen[offset(x, y)];
}

bool GRMazeWorkspace::isTreeSeen(const PlanarCoord& coord) const
{
  const int32_t x = coord.get_x(), y = coord.get_y();
  if (x < 0 || y < 0 || x >= x_size || y >= y_size)
    return false;
  if (directory_.empty())
    return tree_seen[size_t(y) * x_size + x] == tree_epoch;
  const auto* page = directory_[tileIndex(x, y)];
  return page && page->seen[offset(x, y)] == tree_epoch;
}

void GRMazeWorkspace::trimPages()
{
  constexpr size_t retained_pages = 4096;
  while (pages_.size() > retained_pages) {
    directory_[pages_.back().tile] = nullptr;
    pages_.pop_back();
  }
  if (queue_storage.capacity() > retained_pages * 2 * kTileCells)
    std::vector<GRMazeQueueNode>().swap(queue_storage);
}

void GRMazeWorkspace::beginNet()
{
  beginTree();
  if (!directory_.empty()) {
    ++cost_epoch_;
    trimPages();
    return;
  }
  for (int32_t state : cost_touched)
    edge_cost[state] = kNoEdgeCost;
  cost_touched.clear();
}

void GRMazeWorkspace::clearSearch()
{
  if (!directory_.empty()) {
    ++search_epoch_;
    return;
  }
  for (int32_t state : search_touched)
    states[state] = State{};
  search_touched.clear();
}

void GRMazeWorkspace::setCost(int32_t state, double cost, int32_t parent_state)
{
  setCost(stateAt(state), state, cost, parent_state);
}

void GRMazeWorkspace::setCost(State& entry, int32_t state, double cost, int32_t parent_state)
{
  if (directory_.empty() && entry.g == GRParams::kInf)
    search_touched.push_back(state);
  entry.g = cost;
  entry.parent = parent_state;
}

void GRMazeWorkspace::setClosed(int32_t state)
{
  stateAt(state).closed = 1;  // Every queued state was already recorded by setCost.
}

}  // namespace irt
