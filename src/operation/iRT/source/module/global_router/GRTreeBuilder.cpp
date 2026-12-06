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
#include "GRTreeBuilder.hpp"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "GRCost.hpp"
#include "Logger.hpp"
#include "Net.hpp"
#include "flute3/flute.h"
#include "refinement/GRRefinementCore.hpp"

namespace irt {

namespace {

// Serialize tree-builder warnings because the logger shares its output stream.
std::mutex tree_builder_log_mutex;

template <class... Args>
void warnTreeBuilder(Loc location, const Args&... args)
{
  const std::lock_guard lock(tree_builder_log_mutex);
  RTLOG.warn(location, args...);
}

struct SteinerNode
{
  PlanarCoord coord;
  int32_t fixed_low = INT_MAX;
  int32_t fixed_high = INT_MIN;
  std::vector<int32_t> child_list;
};

struct SteinerTree
{
  std::vector<SteinerNode> node_list;
  int32_t root_idx = -1;
};

struct FluteTreeGuard
{
  Flute::Tree tree{0, 0, nullptr};
  ~FluteTreeGuard() { Flute::free_tree(tree); }
};

bool attachPinLayerRange(const GRNet& net, const std::map<PlanarCoord, int32_t, CmpPlanarCoordByXASC>& coord_node_map, SteinerTree& steiner_tree)
{
  for (const GRPin& gr_pin : net.get_pin_list()) {
    auto iter = coord_node_map.find(gr_pin.grid_coord);
    if (iter == coord_node_map.end()) {
      warnTreeBuilder(Loc::current(), "Net ", net.get_origin_net()->get_net_name(), " pin coordinate is not in the FLUTE tree!");
      return false;
    }
    SteinerNode& node = steiner_tree.node_list[iter->second];
    node.fixed_low = std::min(node.fixed_low, gr_pin.layer_idx);
    node.fixed_high = std::max(node.fixed_high, gr_pin.layer_idx);
  }
  return true;
}

bool buildFluteSteinerTree(const GRNet& net, const std::vector<PlanarCoord>& coord_list, SteinerTree& steiner_tree)
{
  std::vector<Flute::DTYPE> x_list(coord_list.size());
  std::vector<Flute::DTYPE> y_list(coord_list.size());
  for (size_t i = 0; i < coord_list.size(); i++) {
    x_list[i] = coord_list[i].get_x();
    y_list[i] = coord_list[i].get_y();
  }
  FluteTreeGuard flute_tree_guard;
  flute_tree_guard.tree = Flute::flute(static_cast<int32_t>(coord_list.size()), x_list.data(), y_list.data(), FLUTE_ACCURACY);
  const Flute::Tree& flute_tree = flute_tree_guard.tree;
  if (flute_tree.deg <= 0) {
    warnTreeBuilder(Loc::current(), "Net ", net.get_origin_net()->get_net_name(), " FLUTE tree is empty!");
    return false;
  }

  // branch: tree node, n: parent idx
  int32_t branch_num = 2 * flute_tree.deg - 2;
  std::vector<std::vector<int32_t>> neighbor_list(branch_num);
  for (int32_t branch_idx = 0; branch_idx < branch_num; branch_idx++) {
    int32_t neighbor_idx = flute_tree.branch[branch_idx].n;
    if (neighbor_idx < 0 || neighbor_idx >= branch_num || neighbor_idx == branch_idx) {
      continue;
    }
    neighbor_list[branch_idx].push_back(neighbor_idx);
    neighbor_list[neighbor_idx].push_back(branch_idx);
  }

  std::vector<int32_t> parent_branch_list(branch_num, -1);
  std::vector<int32_t> branch_order_list;
  std::queue<int32_t> branch_queue;
  parent_branch_list[0] = 0;
  branch_queue.push(0);
  // bfs from root to get a tree from pin node, not steiner node
  while (!branch_queue.empty()) {
    int32_t branch_idx = branch_queue.front();
    branch_queue.pop();
    branch_order_list.push_back(branch_idx);
    for (int32_t neighbor_idx : neighbor_list[branch_idx]) {
      if (parent_branch_list[neighbor_idx] == -1) {
        parent_branch_list[neighbor_idx] = branch_idx;
        branch_queue.push(neighbor_idx);
      }
    }
  }
  if (static_cast<int32_t>(branch_order_list.size()) != branch_num) {
    warnTreeBuilder(Loc::current(), "Net ", net.get_origin_net()->get_net_name(), " FLUTE tree is not connected!");
    return false;
  }

  std::map<PlanarCoord, int32_t, CmpPlanarCoordByXASC> coord_node_map;
  for (int32_t branch_idx : branch_order_list) {
    PlanarCoord coord(flute_tree.branch[branch_idx].x, flute_tree.branch[branch_idx].y);
    int32_t node_idx = -1;
    auto iter = coord_node_map.find(coord);
    if (iter == coord_node_map.end()) {
      SteinerNode node;
      node.coord = coord;
      node_idx = static_cast<int32_t>(steiner_tree.node_list.size());
      steiner_tree.node_list.push_back(node);
      coord_node_map[coord] = node_idx;
    } else {
      node_idx = iter->second;
    }
    if (branch_idx == 0) {
      steiner_tree.root_idx = node_idx;
    }
  }
  std::vector<bool> attached(steiner_tree.node_list.size(), false);
  attached[steiner_tree.root_idx] = true;
  for (size_t i = 1; i < branch_order_list.size(); i++) {
    int32_t child_branch_idx = branch_order_list[i];
    int32_t parent_branch_idx = parent_branch_list[child_branch_idx];
    PlanarCoord parent_coord(flute_tree.branch[parent_branch_idx].x, flute_tree.branch[parent_branch_idx].y);
    PlanarCoord child_coord(flute_tree.branch[child_branch_idx].x, flute_tree.branch[child_branch_idx].y);
    if (parent_coord == child_coord) {
      continue;
    }
    int32_t parent_node_idx = coord_node_map[parent_coord];
    int32_t child_node_idx = coord_node_map[child_coord];
    if (attached[child_node_idx]) {
      continue;
    }
    attached[child_node_idx] = true;
    steiner_tree.node_list[parent_node_idx].child_list.push_back(child_node_idx);
  }

  if (!attachPinLayerRange(net, coord_node_map, steiner_tree)) {
    return false;
  }
  if (steiner_tree.root_idx < 0) {
    return false;
  }
  for (int32_t node_idx = 0; node_idx < static_cast<int32_t>(steiner_tree.node_list.size()); node_idx++) {
    if (!attached[node_idx]) {
      return false;
    }
  }
  return true;
}

bool buildSteinerTree(const GRNet& net, SteinerTree& steiner_tree)
{
  steiner_tree.node_list.clear();
  steiner_tree.root_idx = -1;
  std::vector<PlanarCoord> coord_list;
  coord_list.reserve(net.get_pin_list().size());
  for (const GRPin& gr_pin : net.get_pin_list()) {
    coord_list.push_back(gr_pin.grid_coord);
  }
  std::sort(coord_list.begin(), coord_list.end(), CmpPlanarCoordByXASC());
  coord_list.erase(std::unique(coord_list.begin(), coord_list.end()), coord_list.end());
  if (coord_list.empty()) {
    warnTreeBuilder(Loc::current(), "Net ", net.get_origin_net()->get_net_name(), " has no unique pin coordinate!");
    return false;
  }

  if (coord_list.size() == 1) {
    SteinerNode root_node;
    root_node.coord = coord_list.front();
    steiner_tree.node_list.push_back(root_node);
    steiner_tree.root_idx = 0;
    for (const GRPin& gr_pin : net.get_pin_list()) {
      SteinerNode& node = steiner_tree.node_list[0];
      node.fixed_low = std::min(node.fixed_low, gr_pin.layer_idx);
      node.fixed_high = std::max(node.fixed_high, gr_pin.layer_idx);
    }
    return true;
  }
  return buildFluteSteinerTree(net, coord_list, steiner_tree);
}

class PathNodeList
{
 public:
  size_t size() const { return overflow_.empty() ? deg_ : overflow_.size(); }
  const int32_t* begin() const { return overflow_.empty() ? nbr_ : overflow_.data(); }
  const int32_t* end() const { return begin() + size(); }
  int32_t operator[](size_t i) const { return begin()[i]; }

  void clear()
  {
    deg_ = 0;
    overflow_.clear();
  }
  void push_back(int32_t node) { insertAt(size(), node); }
  void insertSorted(int32_t node)
  {
    const auto* pos = std::lower_bound(begin(), end(), node);
    if (pos == end() || *pos != node)
      insertAt(pos - begin(), node);
  }

 private:
  void insertAt(size_t pos, int32_t node)
  {
    if (deg_ < 4) {
      std::move_backward(nbr_ + pos, nbr_ + deg_, nbr_ + deg_ + 1);
      nbr_[pos] = node;
      ++deg_;
    } else {
      if (overflow_.empty())
        overflow_.assign(nbr_, nbr_ + deg_);
      overflow_.insert(overflow_.begin() + pos, node);
    }
  }

  int32_t nbr_[4]{};
  uint8_t deg_ = 0;
  std::vector<int32_t> overflow_;
};

struct PathNode
{
  PlanarCoord coord;
  int32_t fixed_low = INT_MAX;
  int32_t fixed_high = INT_MIN;
  uint64_t pin_layer_mask = 0;
  bool attached = false;
  bool is_bend = false;
  PathNodeList child_list;
  std::vector<std::vector<int32_t>> child_bend_list;  // parallel to child_list for pattern trees

  std::span<const int32_t> bends(size_t child_pos) const
  {
    if (child_bend_list.empty())
      return {};
    return child_bend_list[child_pos];
  }
};

struct PathTree
{
  std::vector<PathNode> node_list;
  int32_t root_idx = -1;
  bool use_pin_layer_mask = false;
};

int32_t addBendNode(PathTree& path_tree, int32_t child_idx, const PlanarCoord& coord)
{
  PathNode bend_node;
  bend_node.coord = coord;
  bend_node.is_bend = true;
  bend_node.child_list.push_back(child_idx);
  int32_t bend_idx = static_cast<int32_t>(path_tree.node_list.size());
  path_tree.node_list.push_back(std::move(bend_node));
  return bend_idx;
}

// add bend node from candidate path
int32_t addPatternPath(PathTree& path_tree, int32_t child_idx, const std::vector<PlanarCoord>& path)
{
  int32_t next_idx = child_idx;
  for (int32_t i = static_cast<int32_t>(path.size()) - 1; i >= 0; i--) {
    next_idx = addBendNode(path_tree, next_idx, path[i]);
  }
  return next_idx;
}

// connect path node
void addPathEdge(PathTree& path_tree, int32_t parent_idx, int32_t child_idx, std::vector<int32_t> bend_idx_list)
{
  if (parent_idx == child_idx) {
    return;
  }
  PathNode& child_node = path_tree.node_list[child_idx];
  if (child_node.attached) {
    return;
  }
  child_node.attached = true;
  PathNode& parent_node = path_tree.node_list[parent_idx];
  parent_node.child_list.push_back(child_idx);
  parent_node.child_bend_list.push_back(std::move(bend_idx_list));
}

void addPathCandidate(const GRGridGraph& grid, std::vector<std::vector<PlanarCoord>>& path_list, const std::vector<PlanarCoord>& path)
{
  for (const PlanarCoord& coord : path) {
    if (coord.get_x() < 0 || coord.get_x() >= grid.getXSize() || coord.get_y() < 0 || coord.get_y() >= grid.getYSize()) {
      return;
    }
  }
  for (size_t i = 1; i < path.size(); i++) {
    if (path[i - 1] == path[i]) {
      return;
    }
  }
  if (std::find(path_list.begin(), path_list.end(), path) != path_list.end()) {
    return;
  }
  path_list.push_back(path);
}

void buildPatternPathList(const GRGridGraph& grid, const PlanarCoord& parent_coord, const PlanarCoord& child_coord,
                          std::vector<std::vector<PlanarCoord>>& path_list)
{
  path_list.clear();
  bool is_collinear = parent_coord.get_x() == child_coord.get_x() || parent_coord.get_y() == child_coord.get_y();
  if (is_collinear) {
    return;
  }
  // L-pattern
  addPathCandidate(grid, path_list, {PlanarCoord(child_coord.get_x(), parent_coord.get_y())});
  addPathCandidate(grid, path_list, {PlanarCoord(parent_coord.get_x(), child_coord.get_y())});

  // Z-pattern
  constexpr double kFractionList[] = {1.0 / 8.0, 1.0 / 4.0, 3.0 / 8.0, 1.0 / 2.0, 5.0 / 8.0, 3.0 / 4.0, 7.0 / 8.0};
  for (double fraction : kFractionList) {
    int32_t x = parent_coord.get_x() + static_cast<int32_t>(std::lround((child_coord.get_x() - parent_coord.get_x()) * fraction));
    if (x < 0 || x >= grid.getXSize() || x == parent_coord.get_x() || x == child_coord.get_x()) {
      continue;
    }
    addPathCandidate(grid, path_list, {PlanarCoord(x, parent_coord.get_y()), PlanarCoord(x, child_coord.get_y())});
  }

  for (double fraction : kFractionList) {
    int32_t y = parent_coord.get_y() + static_cast<int32_t>(std::lround((child_coord.get_y() - parent_coord.get_y()) * fraction));
    if (y < 0 || y >= grid.getYSize() || y == parent_coord.get_y() || y == child_coord.get_y()) {
      continue;
    }
    addPathCandidate(grid, path_list, {PlanarCoord(parent_coord.get_x(), y), PlanarCoord(child_coord.get_x(), y)});
  }
}

void addUPatternPathList(const GRGridGraph& grid, const GRParams& params, const PlanarCoord& parent_coord, const PlanarCoord& child_coord,
                         std::vector<std::vector<PlanarCoord>>& path_list)
{
  int32_t x_min = std::min(parent_coord.get_x(), child_coord.get_x());
  int32_t x_max = std::max(parent_coord.get_x(), child_coord.get_x());
  int32_t y_min = std::min(parent_coord.get_y(), child_coord.get_y());
  int32_t y_max = std::max(parent_coord.get_y(), child_coord.get_y());

  if (parent_coord.get_y() != child_coord.get_y()) {
    for (int32_t offset = 1; offset <= params.max_detour_offset; offset++) {
      int32_t left_x = x_min - offset;
      if (left_x >= 0) {
        addPathCandidate(grid, path_list, {PlanarCoord(left_x, parent_coord.get_y()), PlanarCoord(left_x, child_coord.get_y())});
      }
      int32_t right_x = x_max + offset;
      if (right_x < grid.getXSize()) {
        addPathCandidate(grid, path_list, {PlanarCoord(right_x, parent_coord.get_y()), PlanarCoord(right_x, child_coord.get_y())});
      }
    }
  }
  if (parent_coord.get_x() != child_coord.get_x()) {
    for (int32_t offset = 1; offset <= params.max_detour_offset; offset++) {
      int32_t lower_y = y_min - offset;
      if (lower_y >= 0) {
        addPathCandidate(grid, path_list, {PlanarCoord(parent_coord.get_x(), lower_y), PlanarCoord(child_coord.get_x(), lower_y)});
      }
      int32_t upper_y = y_max + offset;
      if (upper_y < grid.getYSize()) {
        addPathCandidate(grid, path_list, {PlanarCoord(parent_coord.get_x(), upper_y), PlanarCoord(child_coord.get_x(), upper_y)});
      }
    }
  }
}

void addInner3BendPathList(const GRGridGraph& grid, const GRParams& params, const PlanarCoord& parent_coord, const PlanarCoord& child_coord,
                           std::vector<std::vector<PlanarCoord>>& path_list)
{
  if (parent_coord.get_x() == child_coord.get_x() || parent_coord.get_y() == child_coord.get_y()) {
    return;
  }
  int32_t first_x = std::min(parent_coord.get_x(), child_coord.get_x());
  int32_t second_x = std::max(parent_coord.get_x(), child_coord.get_x());
  int32_t first_y = std::min(parent_coord.get_y(), child_coord.get_y());
  int32_t second_y = std::max(parent_coord.get_y(), child_coord.get_y());
  int64_t inner_point_num = static_cast<int64_t>(second_x - first_x - 1) * (second_y - first_y - 1);
  if (inner_point_num <= 0 || inner_point_num > params.max_inner_3bend_point) {
    return;
  }
  for (int32_t x = first_x + 1; x < second_x; x++) {
    for (int32_t y = first_y + 1; y < second_y; y++) {
      addPathCandidate(grid, path_list, {PlanarCoord(x, parent_coord.get_y()), PlanarCoord(x, y), PlanarCoord(child_coord.get_x(), y)});
      addPathCandidate(grid, path_list, {PlanarCoord(parent_coord.get_x(), y), PlanarCoord(x, y), PlanarCoord(x, child_coord.get_y())});
    }
  }
}

void buildAllPatternPathList(const GRGridGraph& grid, const GRParams& params, const PlanarCoord& parent_coord, const PlanarCoord& child_coord,
                             std::vector<std::vector<PlanarCoord>>& path_list)
{
  buildPatternPathList(grid, parent_coord, child_coord, path_list);
  if (params.enable_inner_3bend) {
    addInner3BendPathList(grid, params, parent_coord, child_coord, path_list);
  }
  if (params.enable_u_pattern) {
    addUPatternPathList(grid, params, parent_coord, child_coord, path_list);
  }
}

bool buildPathTree(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const SteinerTree& steiner_tree, const GRDetourGrid* detour_grid,
                   PathTree& path_tree)
{
  path_tree.node_list.clear();
  path_tree.root_idx = -1;
  path_tree.use_pin_layer_mask = false;
  if (steiner_tree.node_list.empty() || steiner_tree.root_idx < 0) {
    return false;
  }
  for (const SteinerNode& steiner_node : steiner_tree.node_list) {
    PathNode path_node;
    path_node.coord = steiner_node.coord;
    path_node.fixed_low = steiner_node.fixed_low;
    path_node.fixed_high = steiner_node.fixed_high;
    path_tree.node_list.push_back(path_node);
  }
  path_tree.root_idx = steiner_tree.root_idx;

  int32_t node_num = static_cast<int32_t>(steiner_tree.node_list.size());
  for (int32_t parent_idx = 0; parent_idx < node_num; parent_idx++) {
    const PlanarCoord& parent_coord = steiner_tree.node_list[parent_idx].coord;
    for (int32_t child_idx : steiner_tree.node_list[parent_idx].child_list) {
      const PlanarCoord& child_coord = steiner_tree.node_list[child_idx].coord;
      std::vector<std::vector<PlanarCoord>> path_list;
      if (detour_grid == nullptr) {
        buildPatternPathList(grid, parent_coord, child_coord, path_list);
      } else {
        buildAllPatternPathList(grid, params, parent_coord, child_coord, path_list);
      }

      // child bend list
      std::vector<int32_t> candidate_list;
      candidate_list.reserve(path_list.size() + 1);
      for (const std::vector<PlanarCoord>& path : path_list) {
        candidate_list.push_back(addPatternPath(path_tree, child_idx, path));
      }
      bool is_collinear = parent_coord.get_x() == child_coord.get_x() || parent_coord.get_y() == child_coord.get_y();
      if (is_collinear) {
        candidate_list.insert(candidate_list.begin(), -1);
      }
      if (candidate_list.empty()) {
        warnTreeBuilder(Loc::current(), "Net ", net.get_origin_net()->get_net_name(), " has no pattern candidate!");
        return false;
      }
      addPathEdge(path_tree, parent_idx, child_idx, std::move(candidate_list));
    }
  }
  for (int32_t node_idx = 0; node_idx < node_num; node_idx++) {
    if (node_idx != path_tree.root_idx && !path_tree.node_list[node_idx].attached) {
      warnTreeBuilder(Loc::current(), "Net ", net.get_origin_net()->get_net_name(), " steiner tree is disconnected!");
      return false;
    }
  }
  return true;
}

struct ViaProjection
{
  double edge_costs[2]{};
  uint8_t count = 0;
  bool is_inf = false;
  bool computed = false;
};

struct DpState
{
  const PathTree* path_tree = nullptr;
  int32_t layer_num = 0;
  int32_t bottom_layer_idx = 0;
  int32_t top_layer_idx = 0;
  // d[node][layer]: 父边以 layer 到达 node 时, node 及其子树的最小代价
  GRLayerTable<double> d;
  // best_b/best_t[node][layer]: 取到 d 时 node 上 via 栈的起止层 [begin, end]
  GRLayerTable<int32_t> best_b;
  GRLayerTable<int32_t> best_t;
  // best_child_layer/best_child_bend[node][layer][child_pos]: 取到 d 时孩子接入的层与候选折线链头
  GRChildLayerTable best_child_layer;
  GRChildLayerTable best_child_bend;
  std::vector<bool> computed;
  // Finish child recursion before borrowing scratch for the parent.
  std::vector<double> child_g, child_min;
  std::vector<int32_t> child_bend, child_arg, postorder;
  std::vector<ViaProjection> via_projections;

  void reset(const PathTree& tree, const GRGridGraph& grid)
  {
    path_tree = &tree;
    layer_num = grid.getLayerNum();
    bottom_layer_idx = grid.getBottomLayerIdx();
    top_layer_idx = grid.getTopLayerIdx();
    const size_t nodes = tree.node_list.size();
    d.reset(nodes, layer_num, GRParams::kInf);
    best_b.reset(nodes, layer_num, -1);
    best_t.reset(nodes, layer_num, -1);
    auto child_count = [&](size_t n) { return tree.node_list[n].child_list.size(); };
    best_child_layer.reset(nodes, layer_num, child_count);
    best_child_bend.reset(nodes, layer_num, child_count);
    computed.assign(nodes, false);
    via_projections.resize(layer_num);
  }
};

struct GRTreeBuilderWorkspace
{
  PathTree path_tree;
  DpState dp;
  GRNetScratchMap<int32_t, uint64_t> wide_coords;
  std::vector<uint32_t> coord_epoch;
  std::vector<int32_t> coord_node, bfs_queue;
  std::vector<PathNodeList> adjacency;
  uint32_t epoch = 0;
  bool in_use = false;
};

template <class FindNode>
bool attachPinLayerRange(const GRNet& net, const FindNode& findNode, PathTree& path_tree)
{
  for (const GRPin& pin : net.get_pin_list()) {
    const int32_t node_idx = findNode(pin.grid_coord);
    if (node_idx < 0) {
      warnTreeBuilder(Loc::current(), "Net ", net.get_origin_net()->get_net_name(), " pin coordinate is not in the path tree!");
      return false;
    }
    PathNode& node = path_tree.node_list[node_idx];
    node.fixed_low = std::min(node.fixed_low, pin.layer_idx);
    node.fixed_high = std::max(node.fixed_high, pin.layer_idx);
    if (path_tree.use_pin_layer_mask && pin.layer_idx >= 0 && pin.layer_idx < 64)
      node.pin_layer_mask |= uint64_t{1} << pin.layer_idx;
  }
  return true;
}

bool buildPathTreeFromPaths(const GRNet& net, const std::vector<std::vector<PlanarCoord>>& path_list, int32_t x_size, int32_t y_size,
                            int32_t layer_num, GRTreeBuilderWorkspace& work)
{
  auto& tree = work.path_tree;
  tree.node_list.clear();
  tree.root_idx = -1;
  tree.use_pin_layer_mask = layer_num <= 64;
  if (net.get_pin_list().empty()) {
    warnTreeBuilder(Loc::current(), "Net ", net.get_origin_net()->get_net_name(), " has no pin!");
    return false;
  }
  const size_t area = size_t(x_size) * y_size;
  bool dense = area <= 65536;
  if (dense) {
    if (work.coord_node.size() < area)
      work.coord_node.resize(area);
    if (work.coord_epoch.size() < area)
      work.coord_epoch.resize(area);
    if (++work.epoch == 0) {
      std::fill(work.coord_epoch.begin(), work.coord_epoch.end(), 0);
      ++work.epoch;
    }
  }
  auto inGrid = [&](const PlanarCoord& coord) {
    return coord.get_x() >= 0 && coord.get_x() < x_size && coord.get_y() >= 0 && coord.get_y() < y_size;
  };
  auto coordIndex = [&](const PlanarCoord& coord) { return size_t(coord.get_y()) * x_size + coord.get_x(); };
  if (!dense)
    work.wide_coords.begin(0, true);
  auto wideKey = [](const PlanarCoord& coord) { return (uint64_t(uint32_t(coord.get_x())) << 32) | uint32_t(coord.get_y()); };
  auto findNode = [&](const PlanarCoord& coord) -> int32_t {
    if (!dense) {
      const auto* node_idx = work.wide_coords.find(wideKey(coord));
      return node_idx ? *node_idx : -1;
    }
    if (!inGrid(coord))
      return -1;
    const size_t index = coordIndex(coord);
    return work.coord_epoch[index] == work.epoch ? work.coord_node[index] : -1;
  };
  auto getOrCreate = [&](const PlanarCoord& coord) {
    if (dense && !inGrid(coord)) {
      dense = false;
      work.wide_coords.begin(tree.node_list.size(), true);
      for (size_t i = 0; i < tree.node_list.size(); ++i)
        work.wide_coords.getOrInsert(wideKey(tree.node_list[i].coord)) = static_cast<int32_t>(i);
    }
    int32_t node_idx = findNode(coord);
    if (node_idx >= 0)
      return node_idx;
    node_idx = static_cast<int32_t>(tree.node_list.size());
    tree.node_list.emplace_back().coord = coord;
    if (work.adjacency.size() < tree.node_list.size())
      work.adjacency.emplace_back();
    else
      work.adjacency[node_idx].clear();
    if (dense) {
      const size_t index = coordIndex(coord);
      work.coord_epoch[index] = work.epoch;
      work.coord_node[index] = node_idx;
    } else {
      work.wide_coords.getOrInsert(wideKey(coord)) = node_idx;
    }
    return node_idx;
  };

  for (const auto& path : path_list) {
    int32_t prev_idx = -1;
    for (const auto& coord : path) {
      const int32_t node_idx = getOrCreate(coord);
      if (prev_idx >= 0 && prev_idx != node_idx) {
        work.adjacency[prev_idx].insertSorted(node_idx);
        work.adjacency[node_idx].insertSorted(prev_idx);
      }
      prev_idx = node_idx;
    }
  }
  const auto& root = net.get_pin_list().front().grid_coord;
  if (tree.node_list.empty())
    getOrCreate(root);
  tree.root_idx = findNode(root);
  if (tree.root_idx < 0) {
    warnTreeBuilder(Loc::current(), "Net ", net.get_origin_net()->get_net_name(), " root coordinate is not in the maze path!");
    return false;
  }
  auto& queue = work.bfs_queue;
  queue.clear();
  queue.push_back(tree.root_idx);
  tree.node_list[tree.root_idx].attached = true;
  for (size_t head = 0; head < queue.size(); ++head) {
    const int32_t node_idx = queue[head];
    auto& children = tree.node_list[node_idx].child_list;
    for (int32_t neighbor : work.adjacency[node_idx]) {
      auto& node = tree.node_list[neighbor];
      if (node.attached)
        continue;
      node.attached = true;
      children.push_back(neighbor);
      queue.push_back(neighbor);
    }
  }
  return queue.size() == tree.node_list.size() && attachPinLayerRange(net, findNode, tree);
}

void getPostorder(int32_t node_idx, const PathTree& path_tree, std::vector<int32_t>& postorder)
{
  for (int32_t child_idx : path_tree.node_list[node_idx].child_list) {
    getPostorder(child_idx, path_tree, postorder);
  }
  postorder.push_back(node_idx);
}

// d[child][layer] + segmentCost
void fillChildCost(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const DpState& state, const PathNode& node, std::vector<double>& child_g,
                   std::vector<int32_t>& child_bend)
{
  static constexpr int32_t kDirectBend[] = {-1};
  for (int32_t child_pos = 0; child_pos < static_cast<int32_t>(node.child_list.size()); child_pos++) {
    int32_t child_idx = node.child_list[child_pos];
    const PathNode& child_node = state.path_tree->node_list[child_idx];
    const auto bends = node.bends(child_pos);
    const auto candidate_list = bends.empty() ? std::span<const int32_t>(kDirectBend) : bends;
    int32_t child_offset = child_pos * state.layer_num;
    for (int32_t layer_idx = state.bottom_layer_idx; layer_idx <= state.top_layer_idx; layer_idx++) {
      double best_cost = GRParams::kInf;
      int32_t best_bend_idx = -1;
      for (int32_t bend_idx : candidate_list) {
        const int32_t next_idx = bend_idx < 0 ? child_idx : bend_idx;
        const PlanarCoord& target = bend_idx < 0 ? child_node.coord : state.path_tree->node_list[bend_idx].coord;
        if (node.coord != target) {
          const bool horizontal = node.coord.get_y() == target.get_y();
          const bool vertical = node.coord.get_x() == target.get_x();
          if ((horizontal || vertical) && horizontal != grid.isHorizontalLayer(layer_idx))
            continue;
        }
        const double wire_cost = segmentCost(grid, net, params, layer_idx, node.coord, target);
        const double cost = addCost(state.d[next_idx][layer_idx], wire_cost);
        if (cost < best_cost) {
          best_cost = cost;
          best_bend_idx = bend_idx;
        }
      }
      child_g[child_offset + layer_idx] = best_cost;
      child_bend[child_offset + layer_idx] = best_bend_idx;
    }
  }
}

void computeNodeDP(const GRNet& net, const GRGridGraph& grid, const GRParams& params, DpState& state, int32_t node_idx)
{
  if (state.computed[node_idx]) {
    return;
  }
  const PathNode& node = state.path_tree->node_list[node_idx];
  // Every non-root path node, including a bend, differs in position from its parent.
  const bool is_root = node_idx == state.path_tree->root_idx;
  const bool use_child_occ_mask = state.top_layer_idx < 64;
  const int32_t child_num = static_cast<int32_t>(node.child_list.size());
  for (int32_t child_pos = 0; child_pos < child_num; child_pos++) {
    int32_t child_idx = node.child_list[child_pos];
    if (!state.computed[child_idx]) {
      computeNodeDP(net, grid, params, state, child_idx);
    }
    for (int32_t bend_idx : node.bends(child_pos)) {
      if (bend_idx >= 0 && !state.computed[bend_idx]) {
        computeNodeDP(net, grid, params, state, bend_idx);
      }
    }
  }

  auto& projections = state.via_projections;
  for (auto& projection : projections)
    projection.computed = false;
  auto project = [&](int32_t layer) -> const ViaProjection& {
    auto& projection = projections[layer];
    if (projection.computed)
      return projection;
    projection.computed = true;
    projection.is_inf = false;
    projection.count = 0;
    const bool pin_side = state.path_tree->use_pin_layer_mask && layer >= 0 && layer < 64
                              ? (node.pin_layer_mask & (uint64_t{1} << layer)) != 0
                              : net.isAPViaSide(node.coord, layer);
    if (pin_side)
      return projection;
    for (GRViaEdgeIter iter(grid, node.coord, layer); iter.isValid(); iter.next()) {
      const auto& edge = iter.getEdgeId();
      if (!grid.hasUsableSupply(edge))
        continue;
      const double cost = params.refinement ? refinedEdgeCost(grid, net, params, edge, params.via_demand, GRAPSearchUse::Via)
                                           : edgeCost(grid, net, params, edge, params.via_demand);
      if (cost >= GRParams::kInf) {
        projection.is_inf = true;
        break;
      }
      projection.edge_costs[projection.count++] = cost;
    }
    return projection;
  };
  // child_g[child_pos * L + layer]: 该孩子在该层接入的最小代价
  // child_bend[child_pos * L + layer]: 取到该代价的候选折线链头
  auto& child_g = state.child_g;
  auto& child_bend = state.child_bend;
  if (child_num != 0) {
    child_g.resize(size_t(child_num) * state.layer_num);
    child_bend.resize(size_t(child_num) * state.layer_num);
    fillChildCost(net, grid, params, state, node, child_g, child_bend);
  }

  // child_min/child_arg: 当前窗口内每个孩子的最优接入代价与层
  auto& child_min = state.child_min;
  child_min.resize(child_num);
  auto& child_arg = state.child_arg;
  child_arg.resize(child_num);
  auto childWireLayer = [&](int32_t child_pos) {
    const int32_t layer = child_arg[child_pos];
    const int32_t bend_idx = child_bend[child_pos * state.layer_num + layer];
    const int32_t next_idx = bend_idx < 0 ? node.child_list[child_pos] : bend_idx;
    return state.path_tree->node_list[next_idx].coord == node.coord ? -1 : layer;
  };
  for (int32_t begin_layer = state.bottom_layer_idx; begin_layer <= state.top_layer_idx; begin_layer++) {
    if (node.fixed_low != INT_MAX && begin_layer > node.fixed_low) {
      continue;
    }
    std::fill(child_min.begin(), child_min.end(), GRParams::kInf);
    std::fill(child_arg.begin(), child_arg.end(), -1);
    for (int32_t end_layer = begin_layer; end_layer <= state.top_layer_idx; end_layer++) {
      double child_sum = 0.0;
      for (int32_t child_pos = 0; child_pos < child_num; child_pos++) {
        double child_cost = child_g[child_pos * state.layer_num + end_layer];
        if (child_cost < child_min[child_pos]) {
          child_min[child_pos] = child_cost;
          child_arg[child_pos] = end_layer;
        }
        child_sum += child_min[child_pos];
      }
      if (node.fixed_high != INT_MIN && end_layer < node.fixed_high) {
        continue;
      }
      if (child_sum >= GRParams::kInf) {
        continue;
      }
      uint64_t child_occ_mask = 0;
      if (begin_layer < end_layer && use_child_occ_mask) {
        for (int32_t child_pos = 0; child_pos < child_num; ++child_pos) {
          const int32_t layer = childWireLayer(child_pos);
          if (layer >= 0)
            child_occ_mask |= uint64_t{1} << layer;
        }
      }
      auto isChildOccupied = [&](int32_t layer) {
        if (use_child_occ_mask)
          return (child_occ_mask & (uint64_t{1} << layer)) != 0;
        for (int32_t child_pos = 0; child_pos < child_num; ++child_pos) {
          if (child_arg[child_pos] == layer && childWireLayer(child_pos) == layer)
            return true;
        }
        return false;
      };
      double via_base_cost = 0.0;
      for (int32_t layer = begin_layer; layer < end_layer; ++layer)
        via_base_cost = addCost(via_base_cost, params.via_base_cost);
      auto stackCost = [&](int32_t parent_wire_layer) {
        if (begin_layer == end_layer)
          return 0.0;
        double via_cost = via_base_cost;
        for (int32_t layer = begin_layer; layer <= end_layer; ++layer) {
          if (layer == parent_wire_layer || isChildOccupied(layer))
            continue;
          const auto& projection = project(layer);
          if (projection.is_inf)
            return GRParams::kInf;
          for (uint8_t i = 0; i < projection.count; ++i)
            via_cost = addCost(via_cost, projection.edge_costs[i]);
        }
        return via_cost;
      };
      std::optional<double> full_stack_cost;
      for (int32_t layer_idx = begin_layer; layer_idx <= end_layer; layer_idx++) {
        double via_cost = 0.0;
        if (begin_layer < end_layer) {
          const auto& projection = projections[layer_idx];
          // Defer projection reads until the stack traversal reaches their layer.
          if (is_root || isChildOccupied(layer_idx) || (projection.computed && !projection.is_inf && projection.count == 0)) {
            if (!full_stack_cost)
              full_stack_cost = stackCost(-1);
            via_cost = *full_stack_cost;
          } else {
            via_cost = stackCost(layer_idx);
          }
        }
        const double total_cost = addCost(via_cost, child_sum);
        if (total_cost >= state.d[node_idx][layer_idx]) {
          continue;
        }
        state.d[node_idx][layer_idx] = total_cost;
        state.best_b[node_idx][layer_idx] = begin_layer;
        state.best_t[node_idx][layer_idx] = end_layer;
        for (int32_t child_pos = 0; child_pos < child_num; child_pos++) {
          state.best_child_layer[node_idx][layer_idx][child_pos] = child_arg[child_pos];
          state.best_child_bend[node_idx][layer_idx][child_pos] = child_bend[child_pos * state.layer_num + child_arg[child_pos]];
        }
      }
    }
  }
  state.computed[node_idx] = true;
}

void reconstructTree(const DpState& state, int32_t node_idx, int32_t layer_idx, GRTree& routing_tree)
{
  const PathTree& path_tree = *state.path_tree;
  const PathNode& node = path_tree.node_list[node_idx];
  int32_t begin_layer = state.best_b[node_idx][layer_idx];
  int32_t end_layer = state.best_t[node_idx][layer_idx];
  if (begin_layer < 0 || end_layer < 0) {
    return;
  }
  if (begin_layer < end_layer) {
    routing_tree.via_list.push_back(GRViaStack{node.coord, begin_layer, end_layer});
  }
  for (size_t child_pos = 0; child_pos < node.child_list.size(); child_pos++) {
    int32_t child_idx = node.child_list[child_pos];
    int32_t child_layer_idx = state.best_child_layer[node_idx][layer_idx][child_pos];
    if (child_layer_idx < 0) {
      continue;
    }
    int32_t bend_idx = state.best_child_bend[node_idx][layer_idx][child_pos];
    int32_t next_idx = bend_idx < 0 ? child_idx : bend_idx;
    const PathNode& next_node = path_tree.node_list[next_idx];
    LayerCoord first_coord(node.coord, child_layer_idx);
    LayerCoord second_coord(next_node.coord, child_layer_idx);
    if (first_coord != second_coord) {
      routing_tree.wire_list.push_back(GRWireSegment{first_coord, second_coord});
    }
    reconstructTree(state, next_idx, child_layer_idx, routing_tree);
  }
}

bool assignLayers(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const PathTree& path_tree, GRTree& routing_tree,
                  DpState& state, const GRSpeculativeTarget* cancel = nullptr)
{
  int32_t node_num = static_cast<int32_t>(path_tree.node_list.size());
  int32_t bottom_layer_idx = grid.getBottomLayerIdx();
  int32_t top_layer_idx = grid.getTopLayerIdx();
  if (node_num == 0 || path_tree.root_idx < 0) {
    return false;
  }

  int32_t logical_node_num = 0;
  for (const PathNode& node : path_tree.node_list) {
    if (!node.is_bend) {
      logical_node_num++;
    }
  }

  auto& postorder = state.postorder;
  postorder.clear();
  getPostorder(path_tree.root_idx, path_tree, postorder);
  if (postorder.size() != static_cast<size_t>(logical_node_num)) {
    warnTreeBuilder(Loc::current(), "Net ", net.get_origin_net()->get_net_name(), " path tree is disconnected!");
    return false;
  }

  state.reset(path_tree, grid);
  for (size_t step = 0; step < postorder.size(); ++step) {
    if (cancel && (step & 63) == 0 && cancel->superseded())
      return false;
    computeNodeDP(net, grid, params, state, postorder[step]);
  }

  int32_t root_layer_idx = -1;
  double root_cost = GRParams::kInf;
  for (int32_t layer_idx = bottom_layer_idx; layer_idx <= top_layer_idx; layer_idx++) {
    if (state.d[path_tree.root_idx][layer_idx] < root_cost) {
      root_cost = state.d[path_tree.root_idx][layer_idx];
      root_layer_idx = layer_idx;
    }
  }
  if (root_layer_idx < 0) {
    return false;
  }
  reconstructTree(state, path_tree.root_idx, root_layer_idx, routing_tree);
  return true;
}

struct DetourChain
{
  std::vector<int32_t> node_idx_list;
  std::vector<PlanarCoord> coord_list;
  bool is_horizontal = false;
  int32_t congestion_num = 0;
  double max_length = 0.0;
};

double getPathLength(const std::vector<PlanarCoord>& path)
{
  double length = 0.0;
  for (size_t i = 1; i < path.size(); i++) {
    length += std::abs(path[i].get_x() - path[i - 1].get_x()) + std::abs(path[i].get_y() - path[i - 1].get_y());
  }
  return length;
}

bool isAxisAligned(const PlanarCoord& first_coord, const PlanarCoord& second_coord)
{
  return first_coord.get_x() == second_coord.get_x() || first_coord.get_y() == second_coord.get_y();
}

bool isSameDirection(const PlanarCoord& prev_coord, const PlanarCoord& curr_coord, const PlanarCoord& next_coord)
{
  int32_t prev_dx = curr_coord.get_x() - prev_coord.get_x();
  int32_t prev_dy = curr_coord.get_y() - prev_coord.get_y();
  int32_t next_dx = next_coord.get_x() - curr_coord.get_x();
  int32_t next_dy = next_coord.get_y() - curr_coord.get_y();
  bool is_prev_horizontal = (prev_dy == 0 && prev_dx != 0);
  bool is_next_horizontal = (next_dy == 0 && next_dx != 0);
  if (is_prev_horizontal && is_next_horizontal) {
    return (prev_dx > 0) == (next_dx > 0);
  }
  bool is_prev_vertical = (prev_dx == 0 && prev_dy != 0);
  bool is_next_vertical = (next_dx == 0 && next_dy != 0);
  return is_prev_vertical && is_next_vertical && ((prev_dy > 0) == (next_dy > 0));
}

void tryAddDetourChain(const GRParams& params, const SteinerTree& steiner_tree, const GRDetourGrid& detour_grid, int32_t begin_idx,
                       const std::vector<int32_t>& chain, std::vector<DetourChain>& chain_list)
{
  if (chain.size() < 3 || begin_idx > chain.back()) {
    return;
  }
  // 中间节点必须是虚拟节点, 否则平移会带走 pin
  for (size_t i = 1; i + 1 < chain.size(); i++) {
    if (steiner_tree.node_list[chain[i]].fixed_low != INT_MAX) {
      return;
    }
  }

  DetourChain detour_chain;
  detour_chain.node_idx_list = chain;
  detour_chain.coord_list.reserve(chain.size());
  for (int32_t node_idx : chain) {
    detour_chain.coord_list.push_back(steiner_tree.node_list[node_idx].coord);
  }
  detour_chain.congestion_num = detour_grid.getPathCongestionNum(detour_chain.coord_list);
  if (detour_chain.congestion_num <= 0) {
    return;
  }
  double original_length = getPathLength(detour_chain.coord_list);
  detour_chain.max_length = original_length + std::max(2.0, original_length * params.max_detour_length_ratio);
  detour_chain.is_horizontal = detour_chain.coord_list.front().get_y() == detour_chain.coord_list[1].get_y();
  chain_list.push_back(std::move(detour_chain));
}

void extendDetourChain(const GRParams& params, const SteinerTree& steiner_tree, const GRDetourGrid& detour_grid,
                       const std::vector<std::vector<int32_t>>& adjacency, int32_t begin_idx, std::vector<int32_t>& chain, std::vector<DetourChain>& chain_list)
{
  tryAddDetourChain(params, steiner_tree, detour_grid, begin_idx, chain, chain_list);
  int32_t prev_idx = chain[chain.size() - 2];
  int32_t curr_idx = chain.back();
  for (int32_t next_idx : adjacency[curr_idx]) {
    if (next_idx == prev_idx) {
      continue;
    }
    if (!isSameDirection(steiner_tree.node_list[prev_idx].coord, steiner_tree.node_list[curr_idx].coord, steiner_tree.node_list[next_idx].coord)) {
      continue;
    }
    chain.push_back(next_idx);
    extendDetourChain(params, steiner_tree, detour_grid, adjacency, begin_idx, chain, chain_list);
    chain.pop_back();
  }
}

void collectDetourChains(const GRParams& params, const SteinerTree& steiner_tree, const GRDetourGrid& detour_grid, std::vector<DetourChain>& chain_list)
{
  int32_t node_num = static_cast<int32_t>(steiner_tree.node_list.size());
  std::vector<std::vector<int32_t>> adjacency(node_num);
  for (int32_t node_idx = 0; node_idx < node_num; node_idx++) {
    for (int32_t child_idx : steiner_tree.node_list[node_idx].child_list) {
      adjacency[node_idx].push_back(child_idx);
      adjacency[child_idx].push_back(node_idx);
    }
  }

  for (int32_t begin_idx = 0; begin_idx < node_num; begin_idx++) {
    for (int32_t next_idx : adjacency[begin_idx]) {
      if (!isAxisAligned(steiner_tree.node_list[begin_idx].coord, steiner_tree.node_list[next_idx].coord)) {
        continue;
      }
      std::vector<int32_t> chain{begin_idx, next_idx};
      extendDetourChain(params, steiner_tree, detour_grid, adjacency, begin_idx, chain, chain_list);
    }
  }
}

double evaluateShift(const GRDetourGrid& detour_grid, const std::set<PlanarCoord, CmpPlanarCoordByXASC>& coord_set, const DetourChain& chain, int32_t offset)
{
  std::vector<PlanarCoord> shifted_coord_list = chain.coord_list;
  for (size_t i = 1; i + 1 < shifted_coord_list.size(); i++) {
    PlanarCoord shifted_coord = shifted_coord_list[i];
    if (chain.is_horizontal) {
      shifted_coord.set_y(shifted_coord.get_y() + offset);
    } else {
      shifted_coord.set_x(shifted_coord.get_x() + offset);
    }
    if (shifted_coord.get_x() < 0 || shifted_coord.get_x() >= detour_grid.x_size || shifted_coord.get_y() < 0 || shifted_coord.get_y() >= detour_grid.y_size) {
      return GRParams::kInf;
    }
    if (coord_set.find(shifted_coord) != coord_set.end()) {
      return GRParams::kInf;
    }
    shifted_coord_list[i] = shifted_coord;
  }
  int32_t shifted_congestion = detour_grid.getPathCongestionNum(shifted_coord_list);
  if (shifted_congestion >= chain.congestion_num) {
    return GRParams::kInf;
  }
  double shifted_length = getPathLength(shifted_coord_list);
  if (shifted_length > chain.max_length + GRParams::kEpsilon) {
    return GRParams::kInf;
  }
  return shifted_congestion * 1000000.0 + shifted_length;
}

void applyShift(const DetourChain& chain, int32_t offset, SteinerTree& detour_steiner_tree)
{
  for (size_t i = 1; i + 1 < chain.node_idx_list.size(); i++) {
    SteinerNode& node = detour_steiner_tree.node_list[chain.node_idx_list[i]];
    if (chain.is_horizontal) {
      node.coord.set_y(node.coord.get_y() + offset);
    } else {
      node.coord.set_x(node.coord.get_x() + offset);
    }
  }
}

bool hasMovedInnerNode(const DetourChain& chain, const std::set<int32_t>& moved_node_set)
{
  for (size_t i = 1; i + 1 < chain.node_idx_list.size(); i++) {
    if (moved_node_set.find(chain.node_idx_list[i]) != moved_node_set.end()) {
      return true;
    }
  }
  return false;
}

// detour: 把压过拥堵的直线骨架段整体侧移
bool shiftSteinerTree(const SteinerTree& steiner_tree, const GRDetourGrid& detour_grid, const GRParams& params, SteinerTree& detour_steiner_tree)
{
  detour_steiner_tree = steiner_tree;
  if (steiner_tree.node_list.size() < 3) {
    return false;
  }
  std::set<int32_t> moved_node_set;
  bool shifted = false;
  for (int32_t round = 0; round < params.max_shift_round; round++) {
    std::set<PlanarCoord, CmpPlanarCoordByXASC> coord_set;
    for (const SteinerNode& node : detour_steiner_tree.node_list) {
      coord_set.insert(node.coord);
    }

    // 分数按 (拥堵数, 长度) 字典序
    std::vector<DetourChain> chain_list;
    collectDetourChains(params, detour_steiner_tree, detour_grid, chain_list);
    const DetourChain* best_chain = nullptr;
    int32_t best_offset = 0;
    double best_score = GRParams::kInf;
    for (const DetourChain& chain : chain_list) {
      if (hasMovedInnerNode(chain, moved_node_set)) {
        continue;
      }
      for (int32_t offset = -params.max_detour_offset; offset <= params.max_detour_offset; offset++) {
        if (offset == 0) {
          continue;
        }
        double score = evaluateShift(detour_grid, coord_set, chain, offset);
        if (score < best_score) {
          best_score = score;
          best_chain = &chain;
          best_offset = offset;
        }
      }
    }
    if (best_chain == nullptr) {
      break;
    }
    applyShift(*best_chain, best_offset, detour_steiner_tree);
    for (size_t i = 1; i + 1 < best_chain->node_idx_list.size(); i++) {
      moved_node_set.insert(best_chain->node_idx_list[i]);
    }
    shifted = true;
  }
  return shifted;
}

void addDirectConnectVia(GRTree& routing_tree, const PlanarCoord& coord, int32_t first_layer_idx, int32_t second_layer_idx)
{
  if (first_layer_idx == second_layer_idx) {
    return;
  }
  routing_tree.via_list.push_back(GRViaStack{coord, std::min(first_layer_idx, second_layer_idx), std::max(first_layer_idx, second_layer_idx)});
}

}  // namespace

bool buildPatternTree(const GRNet& net, const GRGridGraph& grid, const GRParams& params, GRTree& routing_tree)
{
  routing_tree.wire_list.clear();
  routing_tree.via_list.clear();
  struct Workspace
  {
    SteinerTree steiner_tree;
    PathTree path_tree;
    DpState dp;
    bool in_use = false;
  };
  thread_local Workspace scratch;
  Workspace nested;
  auto& work = scratch.in_use ? nested : scratch;
  work.in_use = true;
  struct Release
  {
    Workspace& work;
    ~Release() { work.in_use = false; }
  } release{work};
  if (!buildSteinerTree(net, work.steiner_tree))
    return false;
  if (!buildPathTree(net, grid, params, work.steiner_tree, nullptr, work.path_tree))
    return false;
  return assignLayers(net, grid, params, work.path_tree, routing_tree, work.dp);
}

bool buildDetourTree(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const GRDetourGrid& detour_grid, GRTree& routing_tree,
                     bool& detour_shifted)
{
  detour_shifted = false;
  routing_tree = GRTree();
  SteinerTree steiner_tree;
  if (!buildSteinerTree(net, steiner_tree)) {
    return false;
  }
  SteinerTree detour_steiner_tree;
  detour_shifted = shiftSteinerTree(steiner_tree, detour_grid, params, detour_steiner_tree);
  PathTree path_tree;
  if (!buildPathTree(net, grid, params, detour_steiner_tree, &detour_grid, path_tree)) {
    return false;
  }
  DpState dp;
  return assignLayers(net, grid, params, path_tree, routing_tree, dp);
}

bool buildTreeFromPaths(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const std::vector<std::vector<PlanarCoord>>& path_list,
                        GRTree& routing_tree, const GRSpeculativeTarget* cancel)
{
  routing_tree.wire_list.clear();
  routing_tree.via_list.clear();
  thread_local GRTreeBuilderWorkspace scratch;
  GRTreeBuilderWorkspace nested;
  auto& work = scratch.in_use ? nested : scratch;
  work.in_use = true;
  struct Release
  {
    GRTreeBuilderWorkspace& work;
    ~Release() { work.in_use = false; }
  } release{work};
  if (!buildPathTreeFromPaths(net, path_list, grid.getXSize(), grid.getYSize(), grid.getLayerNum(), work))
    return false;
  return assignLayers(net, grid, params, work.path_tree, routing_tree, work.dp, cancel);
}

void buildDirectTree(const GRNet& net, const GRGridGraph& grid, GRTree& routing_tree)
{
  routing_tree = GRTree();
  if (net.get_pin_list().empty()) {
    return;
  }
  int32_t horizontal_layer_idx = -1;
  int32_t vertical_layer_idx = -1;
  for (int32_t layer_idx = grid.getBottomLayerIdx(); layer_idx <= grid.getTopLayerIdx(); layer_idx++) {
    if (grid.isHorizontalLayer(layer_idx)) {
      if (horizontal_layer_idx == -1) {
        horizontal_layer_idx = layer_idx;
      }
    } else if (vertical_layer_idx == -1) {
      vertical_layer_idx = layer_idx;
    }
    if (horizontal_layer_idx != -1 && vertical_layer_idx != -1) {
      break;
    }
  }
  if (horizontal_layer_idx == -1 || vertical_layer_idx == -1) {
    return;
  }

  const GRPin& root_pin = net.get_pin_list().front();
  for (size_t pin_offset = 1; pin_offset < net.get_pin_list().size(); pin_offset++) {
    const GRPin& gr_pin = net.get_pin_list()[pin_offset];
    // 先水平再垂直, 最多两条直线
    PlanarCoord corner(gr_pin.grid_coord.get_x(), root_pin.grid_coord.get_y());
    bool has_horizontal_wire = (root_pin.grid_coord != corner);
    bool has_vertical_wire = (corner != gr_pin.grid_coord);
    int32_t root_wire_layer_idx = has_horizontal_wire ? horizontal_layer_idx : vertical_layer_idx;
    int32_t pin_wire_layer_idx = has_vertical_wire ? vertical_layer_idx : horizontal_layer_idx;
    if (!has_horizontal_wire && !has_vertical_wire) {
      addDirectConnectVia(routing_tree, root_pin.grid_coord, root_pin.layer_idx, gr_pin.layer_idx);
      continue;
    }
    if (has_horizontal_wire) {
      routing_tree.wire_list.push_back(GRWireSegment{LayerCoord(root_pin.grid_coord, horizontal_layer_idx), LayerCoord(corner, horizontal_layer_idx)});
    }
    if (has_vertical_wire) {
      routing_tree.wire_list.push_back(GRWireSegment{LayerCoord(corner, vertical_layer_idx), LayerCoord(gr_pin.grid_coord, vertical_layer_idx)});
    }
    if (has_horizontal_wire && has_vertical_wire) {
      addDirectConnectVia(routing_tree, corner, horizontal_layer_idx, vertical_layer_idx);
    }
    addDirectConnectVia(routing_tree, root_pin.grid_coord, root_pin.layer_idx, root_wire_layer_idx);
    addDirectConnectVia(routing_tree, gr_pin.grid_coord, gr_pin.layer_idx, pin_wire_layer_idx);
  }
}

GRDetourGrid GRDetourGrid::build(const GRGridGraph& grid)
{
  GRDetourGrid detour_grid;
  detour_grid.x_size = grid.getXSize();
  detour_grid.y_size = grid.getYSize();
  int32_t x_size = detour_grid.x_size;
  int32_t y_size = detour_grid.y_size;
  GridMap<int32_t> horizontal_map(x_size, y_size, 0);
  GridMap<int32_t> vertical_map(x_size, y_size, 0);
  for (int32_t layer_idx = grid.getBottomLayerIdx(); layer_idx <= grid.getTopLayerIdx(); layer_idx++) {
    const GridMap<GRWireEdge>& edge_map = grid.getEdgeMap(layer_idx);
    for (int32_t x = 0; x < edge_map.get_x_size(); x++) {
      for (int32_t y = 0; y < edge_map.get_y_size(); y++) {
        if (edge_map[x][y].getOverflow() <= GRParams::kEpsilon) {
          continue;
        }
        if (grid.isHorizontalLayer(layer_idx)) {
          horizontal_map[x][y] = 1;
        } else {
          vertical_map[x][y] = 1;
        }
      }
    }
  }

  detour_grid.horizontal_prefix.init(x_size + 1, y_size, 0);
  detour_grid.vertical_prefix.init(x_size, y_size + 1, 0);
  for (int32_t x = 0; x < x_size; x++) {
    for (int32_t y = 0; y < y_size; y++) {
      detour_grid.horizontal_prefix[x + 1][y] = detour_grid.horizontal_prefix[x][y] + horizontal_map[x][y];
      detour_grid.vertical_prefix[x][y + 1] = detour_grid.vertical_prefix[x][y] + vertical_map[x][y];
    }
  }
  return detour_grid;
}

int32_t GRDetourGrid::getSegmentCongestionNum(const PlanarCoord& first_coord, const PlanarCoord& second_coord) const
{
  if (first_coord == second_coord) {
    return 0;
  }
  if (first_coord.get_y() == second_coord.get_y()) {
    int32_t begin_x = std::min(first_coord.get_x(), second_coord.get_x());
    int32_t end_x = std::max(first_coord.get_x(), second_coord.get_x()) - 1;
    if (end_x < begin_x) {
      return 0;
    }
    return horizontal_prefix[end_x + 1][first_coord.get_y()] - horizontal_prefix[begin_x][first_coord.get_y()];
  }
  if (first_coord.get_x() == second_coord.get_x()) {
    int32_t begin_y = std::min(first_coord.get_y(), second_coord.get_y());
    int32_t end_y = std::max(first_coord.get_y(), second_coord.get_y()) - 1;
    if (end_y < begin_y) {
      return 0;
    }
    return vertical_prefix[first_coord.get_x()][end_y + 1] - vertical_prefix[first_coord.get_x()][begin_y];
  }
  PlanarCoord first_mid(first_coord.get_x(), second_coord.get_y());
  PlanarCoord second_mid(second_coord.get_x(), first_coord.get_y());
  int32_t first_num = getSegmentCongestionNum(first_coord, first_mid) + getSegmentCongestionNum(first_mid, second_coord);
  int32_t second_num = getSegmentCongestionNum(first_coord, second_mid) + getSegmentCongestionNum(second_mid, second_coord);
  return std::min(first_num, second_num);
}

int32_t GRDetourGrid::getPathCongestionNum(const std::vector<PlanarCoord>& path) const
{
  int32_t congestion_num = 0;
  for (size_t i = 1; i < path.size(); i++) {
    congestion_num += getSegmentCongestionNum(path[i - 1], path[i]);
  }
  return congestion_num;
}

}  // namespace irt
