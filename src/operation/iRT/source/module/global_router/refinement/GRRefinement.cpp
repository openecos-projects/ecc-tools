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
#include "GRRefinement.hpp"

#include <atomic>
#include <bit>
#include <cmath>
#include <functional>
#include <numeric>
#include <queue>
#include <span>
#include <tuple>
#include <unordered_map>
#include <variant>

#include "DataManager.hpp"
#include "GRCost.hpp"
#include "GRTreeBuilder.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"

namespace irt {

void GRPendingQueue::swapSlots(size_t a, size_t b)
{
  std::swap(heap_[a], heap_[b]);
  positions_[heap_[a].second] = static_cast<uint32_t>(a);
  positions_[heap_[b].second] = static_cast<uint32_t>(b);
}

void GRPendingQueue::repair(size_t slot)
{
  if (slot > 0 && heap_[slot] < heap_[(slot - 1) / 2]) {
    do {
      const size_t parent = (slot - 1) / 2;
      swapSlots(slot, parent);
      slot = parent;
    } while (slot > 0 && heap_[slot] < heap_[(slot - 1) / 2]);
    return;
  }
  for (size_t child = 2 * slot + 1; child < heap_.size(); child = 2 * slot + 1) {
    if (child + 1 < heap_.size() && heap_[child + 1] < heap_[child]) {
      ++child;
    }
    if (!(heap_[child] < heap_[slot])) {
      break;
    }
    swapSlots(slot, child);
    slot = child;
  }
}

void GRPendingQueue::set(size_t net, double priority)
{
  auto& position = positions_[net];
  if (position == kMissing) {
    heap_.emplace_back(priority, static_cast<uint32_t>(net));
    position = static_cast<uint32_t>(heap_.size() - 1);
  } else {
    heap_[position].first = priority;
  }
  repair(position);
}

void GRPendingQueue::erase(size_t net)
{
  if (!contains(net)) {
    return;
  }
  const size_t slot = positions_[net];
  swapSlots(slot, heap_.size() - 1);
  heap_.pop_back();
  positions_[net] = kMissing;
  if (slot < heap_.size()) {
    repair(slot);
  }
}

size_t GRPendingQueue::pop()
{
  const size_t net = heap_.front().second;
  erase(net);
  return net;
}

namespace {

int64_t rankedWireValue(const std::map<int64_t, int64_t>& counts, size_t rank)
{
  for (auto it = counts.rbegin(); it != counts.rend(); ++it) {
    const auto& [value, count] = *it;
    assert(count >= 0);
    if (static_cast<size_t>(count) >= rank) {
      return value;
    }
    rank -= static_cast<size_t>(count);
  }
  return 0;
}

void replaceWireValue(std::map<int64_t, int64_t>& counts, int64_t before, int64_t after)
{
  auto entry = counts.find(before);
  if (--entry->second == 0) {
    counts.erase(entry);
  }
  ++counts[after];
}

}

bool GRWorstWireRanking::RankLess::operator()(size_t a, size_t b) const
{
  const auto x = wire[a] - reference[a];
  const auto y = wire[b] - reference[b];
  if (x != y) {
    return x > y;
  }
  const double ar = double(wire[a]) / std::max<int64_t>(1, reference[a]);
  const double br = double(wire[b]) / std::max<int64_t>(1, reference[b]);
  if (ar != br) {
    return ar > br;
  }
  return a < b;
}

GRWorstWireRanking::GRWorstWireRanking(std::vector<int64_t>& wire, const std::vector<int64_t>& reference, size_t protected_tail, RoutingSearchWorkers* workers)
    : wire_(wire), reference_(reference), protected_tail_(protected_tail), order_(RankLess{wire, reference})
{
  if (protected_tail == 0 || wire.size() != reference.size()) {
    throw std::invalid_argument("Invalid GR worst-net ranking inputs");
  }
  auto build = [&](size_t task) {
    if (task == 2) {
      std::vector<size_t> order;
      for (size_t i = 0; i < wire_.size(); ++i) {
        if (wire_[i] > reference_[i]) {
          order.push_back(i);
        }
      }
      std::sort(order.begin(), order.end(), order_.key_comp());
      order_.insert(order.begin(), order.end());
      return;
    }
    std::unordered_map<int64_t, int64_t> counts;
    for (size_t i = 0; i < wire_.size(); ++i) {
      ++counts[task == 0 ? wire_[i] : wire_[i] - reference_[i]];
    }
    auto& target = task == 0 ? wire_counts_ : excess_counts_;
    target.insert(counts.begin(), counts.end());
  };
  const size_t lanes = workers && wire_.size() >= 4096 ? std::min<size_t>(workers->size(), 3) : 1;
  if (lanes == 1) {
    for (size_t task = 0; task < 3; ++task) {
      build(task);
    }
  } else {
    workers->run(lanes, [&](size_t lane) {
      for (size_t task = lane; task < 3; task += lanes) {
        build(task);
      }
    });
  }
  updateLimits();
}

void GRWorstWireRanking::updateLimits()
{
  if (wire_.empty()) {
    return;
  }
  limits_ = {rankedWireValue(excess_counts_, std::min(protected_tail_, wire_.size())), wire_counts_.rbegin()->first};
}

std::vector<size_t> GRWorstWireRanking::nextBatch(const std::vector<size_t>& pins, const std::vector<uint8_t>& tried, int64_t multipin_minimum,
                                                  int64_t two_pin_minimum, size_t max_count) const
{
  std::vector<size_t> result;
  if (max_count == 0) {
    return result;
  }
  result.reserve(std::min(max_count, order_.size()));
  visitRanked(std::min(multipin_minimum, two_pin_minimum), [&](size_t i) {
    if (!tried[i] && grMeetsGroupedExcess(pins[i], wire_[i] - reference_[i], multipin_minimum, two_pin_minimum)) {
      result.push_back(i);
    }
    return result.size() < max_count;
  });
  return result;
}

void GRWorstWireRanking::commit(const std::map<size_t, int64_t>& lengths)
{
  for (const auto& [i, length] : lengths) {
    auto& before = wire_.at(i);
    if (before == length) {
      continue;
    }
    const auto old_excess = before - reference_[i];
    const auto new_excess = length - reference_[i];
    if (old_excess > 0) {
      order_.erase(i);
    }
    replaceWireValue(wire_counts_, before, length);
    replaceWireValue(excess_counts_, old_excess, new_excess);
    before = length;
    if (new_excess > 0) {
      order_.insert(i);
    }
  }
  updateLimits();
}

namespace {
size_t planarEdgeKey(const GRGridGraph& grid, int x, int y, bool horizontal)
{
  return (size_t(x) * grid.getYSize() + y) * 2 + horizontal;
}
}

double refinedEdgeCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRWireEdgeId& edge_id, double amount, GRAPSearchUse use)
{
  if (edge_id.layer_idx < grid.getBottomLayerIdx() || edge_id.layer_idx > grid.getTopLayerIdx()) {
    return GRParams::kInf;
  }
  if (!grid.hasWireEdge(edge_id)) {
    return GRParams::kInf;
  }
  if (auto* dependencies = params.refinement->search_dependencies) {
    dependencies->read(edge_id.x, edge_id.y, edge_id.layer_idx);
  }
  const double feedback = params.refinement->hotspot_search ? amount * params.refinement->hotspot_search->price(edge_id.layer_idx, edge_id.x, edge_id.y) : 0.0;
  if (net.isExempt(edge_id)) {
    const double ap = params.refinement->ap_search ? params.refinement->ap_search->increment(edge_id, amount, true, use) : 0.0;
    return amount * params.unit_wire_cost + params.cost_weight * (ap + feedback);
  }
  const GRWireEdge& edge = grid.getWireEdge(edge_id);
  const double usable_supply = edge.getUsableSupply();
  if (usable_supply <= GRParams::kEpsilon) {
    return GRParams::kInf;
  }
  const double ap = params.refinement->ap_search ? params.refinement->ap_search->increment(edge_id, amount, false, use) : 0.0;
  const double demand = params.refinement->search_demand ? params.refinement->search_demand->get(edge_id, edge.getDemand()) : edge.getDemand();
  const double native = congestionCost(params, usable_supply, demand, amount);
  return amount * (params.unit_wire_cost + params.cost_weight * native) + params.cost_weight * (ap + feedback);
}

template <bool record_reads>
static double computeWireMoveCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, int32_t x, int32_t y, bool is_horizontal)
{
  const auto& costs = *params.refinement;
  const bool has_guidance = costs.ap_search || costs.hotspot_search;
  double total_supply = 0.0;
  double total_demand = 0.0;
  double exempt_cost = GRParams::kInf;
  double minimum_guidance = GRParams::kInf;
  for (int32_t layer = grid.getBottomLayerIdx(); layer <= grid.getTopLayerIdx(); ++layer) {
    const GRWireEdgeId edge_id{x, y, layer};
    if (grid.isHorizontalLayer(layer) != is_horizontal || !grid.hasWireEdge(edge_id)) {
      continue;
    }
    if constexpr (record_reads) {
      costs.search_dependencies->read(x, y, layer);
    }
    if (net.isExempt(edge_id)) {
      if (!has_guidance) {
        return params.unit_wire_cost;
      }
      const double ap = costs.ap_search ? costs.ap_search->increment(edge_id, 1.0, true, GRAPSearchUse::Planar) : 0.0;
      const double feedback = costs.hotspot_search ? costs.hotspot_search->price(layer, x, y) : 0.0;
      exempt_cost = std::min(exempt_cost, params.unit_wire_cost + params.cost_weight * (ap + feedback));
      continue;
    }
    const auto& edge = grid.getWireEdge(edge_id);
    const double supply = edge.getUsableSupply();
    if (supply > GRParams::kEpsilon) {
      total_supply += supply;
      total_demand += costs.search_demand ? costs.search_demand->get(edge_id, edge.getDemand()) : edge.getDemand();
      if (has_guidance) {
        const double ap = costs.ap_search ? costs.ap_search->increment(edge_id, 1.0, false, GRAPSearchUse::Planar) : 0.0;
        const double feedback = costs.hotspot_search ? costs.hotspot_search->price(layer, x, y) : 0.0;
        minimum_guidance = std::min(minimum_guidance, ap + feedback);
      }
    }
  }
  double ordinary_cost = GRParams::kInf;
  if (total_supply > GRParams::kEpsilon) {
    ordinary_cost = params.unit_wire_cost + params.cost_weight * congestionCost(params, total_supply, total_demand, 1.0);
    if (has_guidance) {
      ordinary_cost += params.cost_weight * minimum_guidance;
    }
  }
  return std::min(exempt_cost, ordinary_cost);
}

double refinedWireMoveCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, int32_t x, int32_t y, bool is_horizontal)
{
  const auto& costs = *params.refinement;
  auto compute = [&] {
    if (costs.search_dependencies) {
      return computeWireMoveCost<true>(grid, net, params, x, y, is_horizontal);
    }
    return computeWireMoveCost<false>(grid, net, params, x, y, is_horizontal);
  };
  auto* prices = costs.planar_prices;
  if (!prices || costs.hotspot_search || x < 0 || y < 0 || x >= grid.getXSize() || y >= grid.getYSize()) {
    return compute();
  }

  const size_t edge = planarEdgeKey(grid, x, y, is_horizontal);
  const bool guided = costs.ap_search != nullptr;
  return prices->lookup(edge, guided, [&] {
    if (const auto* shared = prices->sharedFor(edge)) {
      return shared->read(edge, x, y, is_horizontal, guided, costs.search_dependencies);
    }
    return compute();
  });
}

GRSharedPlanarPrices::GRSharedPlanarPrices(const GRGridGraph& grid, const GRParams& params, const GRGlobalRisk& risk, RoutingSearchWorkers* workers)
    : grid_(grid),
      params_(params),
      background_ap_(risk.backgroundAPSearch()),
      x_size_(grid.getXSize()),
      y_size_(grid.getYSize()),
      prices_(size_t(x_size_) * y_size_ * 2)
{
  const int32_t bottom = grid.getBottomLayerIdx();
  for (int layer = bottom; layer <= grid.getTopLayerIdx(); ++layer) {
    const bool horizontal = grid.isHorizontalLayer(layer);
    layers_[horizontal].push_back(layer);
    active_layers_[horizontal].push_back(layer - bottom);
  }
  const size_t lanes = workers && prices_.size() >= 4096 ? workers->size() : 1;
  auto fill = [&](size_t lane) {
    for (size_t i = prices_.size() * lane / lanes; i < prices_.size() * (lane + 1) / lanes; ++i) {
      update(i);
    }
  };
  if (lanes > 1) {
    workers->run(lanes, fill);
  } else {
    fill(0);
  }
}

size_t GRSharedPlanarPrices::key(const GRWireEdgeId& edge) const
{
  return planarEdgeKey(grid_, edge.x, edge.y, grid_.isHorizontalLayer(edge.layer_idx));
}

void GRSharedPlanarPrices::update(size_t key)
{
  const size_t cell = key / 2;
  const int x = cell / y_size_;
  const int y = cell % y_size_;
  double total_supply = 0.0;
  double total_demand = 0.0;
  double minimum_ap = GRParams::kInf;
  for (int layer : layers_[key % 2]) {
    const GRWireEdgeId id{x, y, layer};
    if (!grid_.hasWireEdge(id)) {
      continue;
    }
    const auto& edge = grid_.getWireEdge(id);
    const double supply = edge.getUsableSupply();
    if (supply > GRParams::kEpsilon) {
      total_supply += supply;
      total_demand += edge.getDemand();
      const double ap = background_ap_.increment(id, 1.0, false, GRAPSearchUse::Planar);
      minimum_ap = std::min(minimum_ap, ap + 0.0);
    }
  }
  double native = GRParams::kInf;
  double guided = GRParams::kInf;
  if (total_supply > GRParams::kEpsilon) {
    native = params_.unit_wire_cost + params_.cost_weight * congestionCost(params_, total_supply, total_demand, 1.0);
    guided = std::min(GRParams::kInf, native + params_.cost_weight * minimum_ap);
  }
  prices_[key] = {std::min(GRParams::kInf, native), guided};
}

double GRSharedPlanarPrices::read(size_t key, int x, int y, bool horizontal, bool guided, GRSearchDependencies* dependencies) const
{
  // Record dependencies on all queried layers of the same orientation, including blocked layers.
  if (dependencies && x >= 0 && y >= 0 && x < x_size_ - int(horizontal) && y < y_size_ - int(!horizontal)) {
    if (dependencies->matchesLayerRange(grid_.getBottomLayerIdx(), grid_.getTopLayerIdx())) {
      dependencies->readActiveLayers(x, y, active_layers_[horizontal]);
    } else {
      dependencies->readLayers(x, y, layers_[horizontal]);
    }
  }
  return prices_[key][guided];
}

void GRSharedPlanarPrices::beforeRipup(const std::vector<GRWireEdgeId>& occupied)
{
  before_ripup_.clear();
  before_ripup_.reserve(occupied.size());
  for (const auto& edge : occupied) {
    before_ripup_.emplace_back(edge, grid_.getWireEdge(edge).getDemand());
  }
}

bool GRSharedPlanarPrices::refresh(const std::vector<GRWireEdgeId>& changed)
{
  dirty_.clear();
  for (const auto& edge : changed) {
    dirty_.push_back(key(edge));
  }
  // Compare demand bits because fractional via demand can round during rip-up and restoration.
  bool untracked = false;
  for (const auto& [edge, previous] : before_ripup_) {
    const double current = grid_.getWireEdge(edge).getDemand();
    if (std::bit_cast<uint64_t>(current) == std::bit_cast<uint64_t>(previous)) {
      continue;
    }
    dirty_.push_back(key(edge));
    if (!std::binary_search(changed.begin(), changed.end(), edge)) {
      untracked = true;
    }
  }
  before_ripup_.clear();

  std::sort(dirty_.begin(), dirty_.end());
  const auto end = std::unique(dirty_.begin(), dirty_.end());
  for (auto it = dirty_.begin(); it != end; ++it) {
    update(*it);
  }
  return untracked;
}

namespace {
bool unchangedPlanarCost(const GRNet& net, const GRGridGraph& grid, const GRParams& native, const GRAPSearchView* ap,
                         const std::vector<std::vector<PlanarCoord>>& paths)
{
  GRRefinementCosts costs = native.refinement ? *native.refinement : GRRefinementCosts{};
  costs.ap_search = ap;
  GRParams guided = native;
  guided.refinement = &costs;
  // A shortest path with zero added AP penalty remains optimal under nonnegative AP guidance.
  for (const auto& path : paths) {
    for (size_t i = 1; i < path.size(); ++i) {
      const auto& a = path[i - 1];
      const auto& b = path[i];
      int x = std::min(a.get_x(), b.get_x());
      int y = std::min(a.get_y(), b.get_y());
      bool horizontal = a.get_y() == b.get_y();
      double old = wireMoveCost(grid, net, native, x, y, horizontal);
      double next = wireMoveCost(grid, net, guided, x, y, horizontal);
      if (std::abs(next - old) > 1e-9) {
        return false;
      }
    }
  }
  return true;
}
bool unchangedLayerCost(const GRNet& net, const GRGridGraph& grid, const GRParams& native, const GRAPSearchView* ap, const GRTree& tree)
{
  GRRefinementCosts costs = native.refinement ? *native.refinement : GRRefinementCosts{};
  costs.ap_search = ap;
  GRParams guided = native;
  guided.refinement = &costs;
  const double old = treeCost(grid, net, native, tree);
  const double next = treeCost(grid, net, guided, tree);
  return old < GRParams::kInf && next < GRParams::kInf && std::abs(next - old) <= 1e-9;
}

struct GRGuidedPaths
{
  std::vector<std::vector<PlanarCoord>> base;
  std::vector<std::vector<PlanarCoord>> reweighted;
  bool base_valid = false;
  bool reweighted_valid = false;
  bool redundant = false;
  double reweighted_length = 0;
};

// Build ordinary and optional Steiner-reweighted candidates on a read-only grid with this net ripped up.
std::vector<GRTree> buildMazeCandidates(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const GRMazeCostContext& cost_context,
                                        GRMazeWorkspace& workspace, const GRAPSearchView* ap_view, GRGuidedPaths* reuse, GRMazeWireLimit* guided_reweight_limit,
                                        const GRSearchBounds* bounds)
{
  const bool guided = params.refinement && params.refinement->ap_search;
  const bool record = ap_view && !guided && reuse;
  if (record) {
    *reuse = GRGuidedPaths{};
  }
  const double length_weight = cost_context.getLengthWeight(params);
  std::vector<std::vector<PlanarCoord>> paths;
  const bool ran_base_maze = !(guided && reuse && reuse->base_valid);
  if (!ran_base_maze) {
    paths = reuse->base;
  } else if (!buildMazePathList(net, grid, params, cost_context, length_weight, workspace, paths, nullptr, bounds)) {
    return {};
  }
  GRTree base;
  if (!buildTreeFromPaths(net, grid, params, paths, base)) {
    return {};
  }

  bool unchanged = false;
  if (record && unchangedPlanarCost(net, grid, params, ap_view, paths)) {
    reuse->base = paths;
    reuse->base_valid = true;
    unchanged = unchangedLayerCost(net, grid, params, ap_view, base);
  }
  const double reweighted_length = cost_context.getReweightedLengthWeight(net, params, base);
  std::vector<GRTree> candidates;
  candidates.reserve(2);
  candidates.push_back(std::move(base));
  if (reweighted_length > length_weight) {
    bool built = false;
    if (guided && reuse && reuse->reweighted_valid && reuse->reweighted_length == reweighted_length) {
      paths = reuse->reweighted;
      built = true;
    } else {
      // Limit only the fresh AP-guided reweighted search because ordinary paths also feed AP guidance.
      built = buildLimitedMazePathList(net, grid, params, cost_context, reweighted_length, workspace, paths, guided ? guided_reweight_limit : nullptr,
                                       ran_base_maze, nullptr, bounds);
    }
    GRTree reweighted;
    if (built && buildTreeFromPaths(net, grid, params, paths, reweighted)) {
      if (record) {
        bool planar = unchangedPlanarCost(net, grid, params, ap_view, paths);
        if (planar) {
          reuse->reweighted = paths;
          reuse->reweighted_valid = true;
          reuse->reweighted_length = reweighted_length;
        }
        unchanged = unchanged && planar && unchangedLayerCost(net, grid, params, ap_view, reweighted);
      }
      candidates.push_back(std::move(reweighted));
    } else {
      unchanged = false;
    }
  }
  if (record) {
    reuse->redundant = unchanged;
  }
  return candidates;
}

bool sameTree(const GRTree& a, const GRTree& b)
{
  return std::equal(a.wire_list.begin(), a.wire_list.end(), b.wire_list.begin(), b.wire_list.end(),
                    [](const auto& x, const auto& y) { return x.first == y.first && x.second == y.second; })
         && std::equal(a.via_list.begin(), a.via_list.end(), b.via_list.begin(), b.via_list.end(), [](const auto& x, const auto& y) {
              return x.coord == y.coord && x.bottom_layer_idx == y.bottom_layer_idx && x.top_layer_idx == y.top_layer_idx;
            });
}

struct GRPreparedCandidate
{
  GRTree tree;
  GRRiskFootprint footprint;
  int64_t wire;
  bool connected;
};

struct GRParallelProposal
{
  std::array<std::vector<GRPreparedCandidate>, 2> candidates;
  GRSearchDependencies::Witness reads;
  bool guided_skipped = false;
  uint64_t demand_epoch = 0;
  uint64_t ready_order = 0;
};

class GRProposalSlots
{
 public:
  explicit GRProposalSlots(size_t nets) : positions_(nets, missing) {}
  const GRParallelProposal* operator[](size_t net) const
  {
    const size_t slot = positions_[net];
    return slot == missing ? nullptr : &entries_[slot].second;
  }
  size_t size() const { return entries_.size(); }
  void store(size_t net, GRParallelProposal proposal)
  {
    if (positions_[net] != missing) {
      entries_[positions_[net]].second = std::move(proposal);
    } else {
      entries_.emplace_back(net, std::move(proposal));
      positions_[net] = entries_.size() - 1;
    }
  }
  GRParallelProposal pop(size_t net)
  {
    const size_t slot = positions_[net];
    auto proposal = std::move(entries_[slot].second);
    if (slot + 1 != entries_.size()) {
      entries_[slot] = std::move(entries_.back());
      positions_[entries_[slot].first] = slot;
    }
    entries_.pop_back();
    positions_[net] = missing;
    return proposal;
  }
  size_t active(size_t slot) const { return entries_[slot].first; }
  void erase(size_t net)
  {
    if ((*this)[net]) {
      pop(net);
    }
  }
  void clear()
  {
    for (const auto& [net, proposal] : entries_) {
      positions_[net] = missing;
    }
    entries_.clear();
  }

 private:
  static constexpr uint32_t missing = std::numeric_limits<uint32_t>::max();
  std::vector<uint32_t> positions_;
  std::vector<std::pair<size_t, GRParallelProposal>> entries_;
};

// Workers read the grid and risk ledger until the barrier, then the caller validates and commits in priority order.
class GRParallelCandidates
{
 public:
  GRParallelCandidates(RoutingSearchWorkers& team, const GRGridGraph& grid, const GRParams& params, const std::vector<GRNet>& nets,
                       const std::vector<GRCommittedUsage>& usage, const GRGlobalRisk& risk, const GRSharedPlanarPrices& shared_prices,
                       const GRMazeCostContext& cost, const GRSearchDependencies& revisions, const std::vector<int64_t>& entry_wire, int64_t net_growth_limit,
                       const std::vector<int32_t>& x_centers, const std::vector<int32_t>& y_centers);
  GRParallelProposal take(size_t net, GRPendingQueue& pending, int64_t total_wire, bool live);
  GRParallelProposal recompute(size_t net, GRPendingQueue& pending, int64_t total_wire, bool live = false);
  bool contains(size_t net, bool live) const { return live ? issued_[net] != nullptr : (refill_ && ready_[net] != nullptr); }
  void erase(size_t net, bool live)
  {
    if (live) {
      issued_.erase(net);
    } else if (refill_) {
      ready_.erase(net);
    }
  }
  void demandDrifted() { ++demand_epoch_; }
  void clear(bool live);

 private:
  struct alignas(64) Scratch
  {
    Scratch(const GRGridGraph& source, const GRSearchDependencies& revisions, const GRSharedPlanarPrices& shared_prices)
        : planar_prices(shared_prices), demand(source), cache(size_t(source.getXSize()) * source.getYSize() * source.getLayerNum()), reads(&revisions)
    {
      maze.init(source.getXSize(), source.getYSize());
    }
    GRPlanarPriceCache planar_prices;
    GRSearchDemand demand;
    GRAPSearchCache cache;
    GRSearchDependencies reads;
    GRMazeWorkspace maze;
  };
  GRParallelProposal generate(size_t net, size_t lane);
  std::vector<GRParallelProposal> buildBatch(const std::vector<size_t>& batch);
  void fillBatch(std::vector<size_t>& batch, GRPendingQueue& pending, int64_t total_wire);
  bool readyAtSnapshot(size_t net) const;
  const GRGridGraph& grid_;
  const GRParams& params_;
  const std::vector<GRNet>& nets_;
  const std::vector<GRCommittedUsage>& usage_;
  const GRGlobalRisk& risk_;
  const GRSharedPlanarPrices& shared_prices_;
  const GRMazeCostContext& cost_;
  const GRSearchDependencies& revisions_;
  const std::vector<int64_t>& entry_wire_;
  int64_t net_growth_limit_;
  const std::vector<int32_t>& x_centers_;
  const std::vector<int32_t>& y_centers_;
  std::vector<std::optional<Scratch>> workers_;
  RoutingSearchWorkers& team_;
  bool refill_;
  bool congested_large_grid_;
  // Retain live issuance slots and validate lookahead against its snapshot before reuse.
  GRProposalSlots issued_;
  GRProposalSlots ready_;
  uint64_t next_ready_order_ = 0;
  uint64_t demand_epoch_ = 0;
};

GRParallelCandidates::GRParallelCandidates(RoutingSearchWorkers& team, const GRGridGraph& grid, const GRParams& params, const std::vector<GRNet>& nets,
                                           const std::vector<GRCommittedUsage>& usage, const GRGlobalRisk& risk, const GRSharedPlanarPrices& shared_prices,
                                           const GRMazeCostContext& cost, const GRSearchDependencies& revisions, const std::vector<int64_t>& entry_wire,
                                           int64_t net_growth_limit, const std::vector<int32_t>& x_centers, const std::vector<int32_t>& y_centers)
    : grid_(grid),
      params_(params),
      nets_(nets),
      usage_(usage),
      risk_(risk),
      shared_prices_(shared_prices),
      cost_(cost),
      revisions_(revisions),
      entry_wire_(entry_wire),
      net_growth_limit_(net_growth_limit),
      x_centers_(x_centers),
      y_centers_(y_centers),
      workers_(team.size()),
      team_(team),
      refill_(team.size() > 1),
      congested_large_grid_(static_cast<size_t>(grid.getXSize()) * static_cast<size_t>(grid.getYSize()) > 65536 && grid.getTotalOverflow() > 500.0),
      issued_(nets.size()),
      ready_(refill_ ? nets.size() : 0)
{
}

static GRSearchBounds mazeSearchBounds(const std::vector<GRPin>& pins, const std::vector<int32_t>& xs, const std::vector<int32_t>& ys, int64_t max_wire,
                                       bool cap_margin)
{
  int32_t min_x = pins.front().grid_coord.get_x();
  int32_t max_x = min_x;
  int32_t min_y = pins.front().grid_coord.get_y();
  int32_t max_y = min_y;
  for (const auto& pin : pins) {
    min_x = std::min(min_x, pin.grid_coord.get_x());
    max_x = std::max(max_x, pin.grid_coord.get_x());
    min_y = std::min(min_y, pin.grid_coord.get_y());
    max_y = std::max(max_y, pin.grid_coord.get_y());
  }
  // The pin span is a lower bound on tree length, leaving only the remaining budget for excursions.
  const int64_t span = int64_t(xs[max_x]) - xs[min_x] + int64_t(ys[max_y]) - ys[min_y];
  const int64_t slack = std::max<int64_t>(0, max_wire - span);
  auto limits = [slack, cap_margin](const std::vector<int32_t>& centers, int32_t low, int32_t high) {
    const int64_t span_to_low = int64_t(centers[low]) - centers.front();
    const int64_t span_to_high = int64_t(centers.back()) - centers[high];
    const auto first = std::lower_bound(centers.begin(), centers.begin() + low, int64_t(centers[low]) - std::min(slack, span_to_low));
    const auto after_last = std::upper_bound(centers.begin() + high, centers.end(), int64_t(centers[high]) + std::min(slack, span_to_high));
    const ptrdiff_t min_cell = cap_margin ? std::max<ptrdiff_t>(0, ptrdiff_t(low) - 64) : 0;
    const ptrdiff_t last_cell = centers.size() - 1;
    const ptrdiff_t max_cell = cap_margin ? std::min(last_cell, ptrdiff_t(high) + 64) : last_cell;
    return std::pair{static_cast<int32_t>(std::max(min_cell, first - centers.begin() - 2)),
                     static_cast<int32_t>(std::min(max_cell, after_last - centers.begin() + 1))};
  };
  const auto [left, right] = limits(xs, min_x, max_x);
  const auto [bottom, top] = limits(ys, min_y, max_y);
  return {left, right, bottom, top};
}

GRParallelProposal GRParallelCandidates::generate(size_t index, size_t lane)
{
  auto& scratch = workers_[lane];
  if (!scratch) {
    scratch.emplace(grid_, revisions_, shared_prices_);
  }
  auto& worker = *scratch;
  GRParallelProposal result;
  const auto& net = nets_[index];
  worker.planar_prices.beginNet();
  // AP exemptions and rip-up can change planar prices across all routing layers of the same orientation.
  for (const auto& edge : net.getExemptEdges()) {
    worker.planar_prices.exclude(shared_prices_.key(edge));
  }
  worker.reads.begin();
  for (const auto* usage : {&risk_.get(index).regular, &risk_.get(index).exempt}) {
    for (const auto& [edge, amount] : *usage) {
      worker.reads.read(edge.x, edge.y, edge.layer_idx);
    }
  }
  worker.demand.begin();
  usage_[index].visit(params_.via_demand, [&](const auto& edge, double amount, const char* kind) {
    worker.planar_prices.exclude(shared_prices_.key(edge));
    worker.demand.subtract(edge, grid_.getWireEdge(edge).getDemand(), amount, kind);
  });
  auto ap = risk_.apSearch(index, &worker.cache, &worker.demand);
  GRGuidedPaths paths;
  GRParams search = params_;
  GRRefinementCosts costs;
  search.refinement = &costs;
  costs.search_dependencies = &worker.reads;
  costs.search_demand = &worker.demand;
  costs.planar_prices = &worker.planar_prices;
  const int64_t max_wire = entry_wire_[index] + net_growth_limit_;
  GRMazeWireLimit wire_limit(x_centers_, y_centers_, max_wire);
  std::optional<GRSearchBounds> bounds;
  if (!net.get_pin_list().empty()) {
    const bool cap_margin = (grIsMegaScale(nets_.size(), grid_) && net.get_pin_list().size() > 2) || congested_large_grid_;
    bounds = mazeSearchBounds(net.get_pin_list(), x_centers_, y_centers_, max_wire, cap_margin);
  }
  for (int generation = 0; generation < 2; ++generation) {
    if (generation == 1 && paths.redundant) {
      result.guided_skipped = true;
      continue;
    }
    costs.ap_search = generation == 1 ? &ap : nullptr;
    auto trees = buildMazeCandidates(net, grid_, search, cost_, worker.maze, generation == 0 ? &ap : nullptr, &paths, generation == 1 ? &wire_limit : nullptr,
                                     bounds ? &*bounds : nullptr);
    for (auto& tree : trees) {
      if (sameTree(tree, net.get_tree())) {
        continue;
      }
      const int64_t wire = grTreeGeometry(tree, x_centers_, y_centers_).first;
      if (wire - entry_wire_[index] > net_growth_limit_) {
        continue;
      }
      const bool connected = grTreeConnected(net.get_pin_list(), tree);
      auto footprint = risk_.footprint(net, tree);
      result.candidates[generation].push_back({std::move(tree), std::move(footprint), wire, connected});
    }
  }
  result.reads = worker.reads.takeWitness();
  result.demand_epoch = demand_epoch_;
  return result;
}

GRParallelProposal GRParallelCandidates::take(size_t net, GRPendingQueue& pending, int64_t total_wire, bool live)
{
  if (!live) {
    if (refill_ && readyAtSnapshot(net)) {
      return ready_.pop(net);
    }
    return recompute(net, pending, total_wire);
  }

  if (!issued_[net]) {
    const bool mega = grIsMegaScale(nets_.size(), grid_);
    const size_t workers = workers_.size();
    if (mega && issued_.size() >= 16 * workers) {
      issued_.clear();
    }
    std::vector<size_t> batch{net};
    const size_t capacity = workers * (refill_ ? 2 : 1);
    const size_t slots = mega ? std::max<size_t>(workers * 8, 64) : (capacity > issued_.size() ? capacity - issued_.size() : 1);
    const size_t skip_limit = 32 * workers;
    size_t skipped = 0;
    if (batch.size() < slots) {
      pending.visitOrdered([&](size_t candidate) {
        if (candidate != net && !issued_[candidate] && !revisions_.reusable(candidate, total_wire)) {
          batch.push_back(candidate);
          return batch.size() < slots;
        }
        return !mega || ++skipped < skip_limit;
      });
    }
    auto results = buildBatch(batch);
    for (size_t j = 0; j < batch.size(); ++j) {
      issued_.store(batch[j], std::move(results[j]));
    }
  }
  return issued_.pop(net);
}

bool GRParallelCandidates::readyAtSnapshot(size_t net) const
{
  const auto* cached = ready_[net];
  return cached && cached->demand_epoch == demand_epoch_ && revisions_.unchanged(cached->reads);
}

void GRParallelCandidates::fillBatch(std::vector<size_t>& batch, GRPendingQueue& pending, int64_t total_wire)
{
  for (size_t slot = 0; slot < ready_.size();) {
    const size_t cached = ready_.active(slot);
    if (readyAtSnapshot(cached)) {
      ++slot;
    } else {
      ready_.erase(cached);
    }
  }
  const size_t workers = workers_.size();
  const size_t target = 3 * workers;

  const size_t net = batch.front();
  size_t skipped = 0;
  if (batch.size() < target) {
    pending.visitOrdered([&](size_t candidate) {
      if (candidate == net || revisions_.reusable(candidate, total_wire) || ready_[candidate]) {
        return ++skipped < (batch.size() < workers ? 256 : 32) * workers;
      }
      batch.push_back(candidate);
      return batch.size() < target;
    });
  }
}

std::vector<GRParallelProposal> GRParallelCandidates::buildBatch(const std::vector<size_t>& batch)
{
  std::vector<GRParallelProposal> results(batch.size());
  auto search = [&](size_t lane, size_t job) { results[job] = generate(batch[job], lane); };
  if (!refill_) {
    for (size_t job = 0; job < batch.size(); ++job) {
      search(0, job);
    }
  } else {
    const size_t lanes = std::min(batch.size(), workers_.size());
    std::vector<size_t> order(batch.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t a, size_t b) { return grMazeEstimatedWork(nets_[batch[a]]) > grMazeEstimatedWork(nets_[batch[b]]); });
    std::atomic<size_t> next{lanes};
    team_.run(lanes, [&](size_t lane) {
      for (size_t slot = lane; slot < batch.size(); slot = next.fetch_add(1, std::memory_order_relaxed)) {
        search(lane, order[slot]);
      }
    });
  }
  return results;
}

GRParallelProposal GRParallelCandidates::recompute(size_t net, GRPendingQueue& pending, int64_t total_wire, bool live)
{
  if (live || !refill_) {
    return generate(net, 0);
  }

  std::vector<size_t> batch{net};
  fillBatch(batch, pending, total_wire);
  auto results = buildBatch(batch);
  for (size_t j = 1; j < batch.size(); ++j) {
    results[j].ready_order = ++next_ready_order_;
    ready_.store(batch[j], std::move(results[j]));
  }
  const size_t limit = 16 * workers_.size();
  if (ready_.size() > limit) {
    std::vector<std::pair<uint64_t, size_t>> order;
    order.reserve(ready_.size());
    for (size_t slot = 0; slot < ready_.size(); ++slot) {
      const size_t cached = ready_.active(slot);
      order.emplace_back(ready_[cached]->ready_order, cached);
    }
    const size_t excess = order.size() - limit;
    std::nth_element(order.begin(), order.begin() + excess, order.end());
    for (size_t j = 0; j < excess; ++j) {
      ready_.erase(order[j].second);
    }
  }
  return std::move(results.front());
}

void GRParallelCandidates::clear(bool live)
{
  if (live) {
    issued_.clear();
  } else if (refill_) {
    ready_.clear();
    next_ready_order_ = 0;
  }
}

struct Seed
{
  GRWireEdgeId edge;
  double excess;
  double room;
};

double headroom(const GRGridGraph& grid, const GRWireEdgeId& id)
{
  if (!grid.hasWireEdge(id)) {
    return 0;
  }
  const auto& edge = grid.getWireEdge(id);
  return std::max(0.0, edge.getUsableSupply() - edge.getDemand());
}

std::vector<Seed> collectSeeds(const GRGridGraph& grid, const GRParams& params, RoutingSearchWorkers& workers)
{
  std::vector<std::vector<Seed>> layers(grActiveLayerCount(grid));
  const double minimum = params.via_demand > 0 ? std::min(1.0, params.via_demand) : 1.0;
  const size_t lanes = std::min(workers.size(), layers.size());
  workers.run(lanes, [&](size_t lane) {
    for (size_t layer = lane; layer < layers.size(); layer += lanes) {
      const int z = grid.getBottomLayerIdx() + static_cast<int>(layer);
      auto& seeds = layers[layer];
      const auto& edges = grid.getEdgeMap(z);
      const bool horizontal = grid.isHorizontalLayer(z);
      for (int x = 0; x < edges.get_x_size(); ++x) {
        for (int y = 0; y < edges.get_y_size(); ++y) {
          const double excess = edges[x][y].getOverflow();
          if (excess <= GRParams::kEpsilon) {
            continue;
          }
          const int dx = horizontal ? 0 : 1;
          const int dy = horizontal ? 1 : 0;
          double room = std::max(headroom(grid, {x - dx, y - dy, z}), headroom(grid, {x + dx, y + dy, z}));
          for (int other = grid.getBottomLayerIdx(); other <= grid.getTopLayerIdx(); ++other) {
            if (other != z && grid.isHorizontalLayer(other) == horizontal) {
              room = std::max(room, headroom(grid, {x, y, other}));
            }
          }
          if (room + GRParams::kEpsilon >= minimum) {
            seeds.push_back({{x, y, z}, excess, room});
          }
        }
      }
    }
  });
  std::vector<Seed> seeds;
  size_t count = 0;
  for (const auto& layer : layers) {
    count += layer.size();
  }
  seeds.reserve(count);
  for (const auto& layer : layers) {
    seeds.insert(seeds.end(), layer.begin(), layer.end());
  }
  auto rank = [](const Seed& s) { return std::tuple{-std::min(s.excess, s.room), -s.room, -s.excess, s.edge}; };
  std::sort(seeds.begin(), seeds.end(), [&](const Seed& a, const Seed& b) { return rank(a) < rank(b); });
  return seeds;
}

GRPatchBox patchWindow(const GRGridGraph& grid, const GRWireEdgeId& e)
{
  const bool horizontal = grid.isHorizontalLayer(e.layer_idx);
  return {std::max(0, e.x - 1), std::max(0, e.y - 1), std::min(grid.getXSize() - 1, e.x + 1 + int(horizontal)),
          std::min(grid.getYSize() - 1, e.y + 1 + int(!horizontal))};
}

struct OverflowChange
{
  double removed = 0;
  double added = 0;
};

OverflowChange compareEdges(const GRGridGraph& grid, const GRSearchDemand& ripped, const GRRiskUsage& old, const GRRiskUsage& next)
{
  OverflowChange result;
  visitGRUsageUnion(std::array{&old, &next}, [&](const auto& id, const auto& own) {
    if (own[0] == own[1]) {
      return;
    }
    const auto& edge = grid.getWireEdge(id);
    const double background = ripped.get(id, edge.getDemand()) - edge.getUsableSupply();
    const double change = std::max(0.0, background + own[1]) - std::max(0.0, background + own[0]);
    result.removed += std::max(0.0, -change);
    result.added += std::max(0.0, change);
  });
  return result;
}

bool grWorstWireAllowed(size_t primary, const std::vector<int64_t>& before, const std::vector<int64_t>& reference, const std::map<size_t, int64_t>& changed,
                        const GRWorstWireLimits& limits)
{
  if (!changed.contains(primary) || changed.at(primary) >= before.at(primary)) {
    return false;
  }
  int64_t delta = 0;
  for (const auto& [net, wire] : changed) {
    delta += wire - before.at(net);
    if (wire > limits.longest_wire) {
      return false;
    }
    if (net != primary && wire > before[net] && wire - reference[net] >= limits.tail_excess) {
      return false;
    }
  }
  return delta < 0;
}

struct GRHotspotPressure
{
  double native = 0;
  double ap = 0;
};
using GRHotspotLimits = std::vector<GRHotspotPressure>;

struct GRWorstConstraint
{
  GRWorstPressureKind kind;
  double limit;
  std::vector<GRWireEdgeId> edges;
};

struct GRWorstResources
{
  std::vector<GRWorstConstraint> constraints;
  struct
  {
    double overflow = 0;
    double pressure = 0;
  } progress;

  bool ok() const { return constraints.empty(); }
};

void appendEdges(std::vector<GRWireEdgeId>& edges, const GRRiskFootprint& footprint)
{
  for (const auto* usage : {&footprint.regular, &footprint.exempt}) {
    for (const auto& [edge, value] : *usage) {
      edges.push_back(edge);
    }
  }
}

void sortEdges(std::vector<GRWireEdgeId>& edges)
{
  std::sort(edges.begin(), edges.end());
  edges.erase(std::unique(edges.begin(), edges.end(), grSameEdge), edges.end());
}

GRHotspotLimits grWorstHotspotLimits(const GRGridGraph& grid, std::span<const GRHotspotPressure> committed, size_t protected_count,
                                     RoutingSearchWorkers& workers)
{
  if (protected_count == 0) {
    throw std::invalid_argument("Hotspot tail must contain at least one window");
  }
  using Tail = std::priority_queue<double, std::vector<double>, std::greater<double>>;
  auto retain = [&](Tail& tail, double value) {
    if (tail.size() < protected_count) {
      tail.push(value);
    } else if (value > tail.top()) {
      tail.pop();
      tail.push(value);
    }
  };
  struct Window
  {
    GRHotspotPressure pressure;
    bool present = false;
  };
  const int nx = grid.getXSize();
  const int ny = grid.getYSize();
  GRHotspotLimits limits(grid.getLayerNum());
  const size_t active = grActiveLayerCount(grid);
  const size_t lanes = std::min(workers.size(), active);
  auto build = [&](int layer) {
    std::array<std::vector<Window>, 3> columns;
    for (auto& column : columns) {
      column.resize(ny);
    }
    Tail native_tail;
    Tail ap_tail;
    for (int x = 0; x <= nx; ++x) {
      if (x < nx) {
        for (int y = 0; y < ny; ++y) {
          GRWireEdgeId edge{x, y, layer};
          if (!grid.hasWireEdge(edge)) {
            continue;
          }
          const auto [native, ap] = committed[grEdgeIndex(grid, edge)];
          for (int cx = std::max(0, x - 1); cx <= std::min(nx - 1, x + 1); ++cx) {
            auto& column = columns[cx % columns.size()];
            for (int cy = std::max(0, y - 1); cy <= std::min(ny - 1, y + 1); ++cy) {
              auto& window = column[cy];
              window.present = true;
              window.pressure.native += native;
              window.pressure.ap += ap;
            }
          }
        }
      }
      // Finalize column x-1 once all edges that can contribute to it have been visited.
      if (x == 0) {
        continue;
      }
      for (auto& window : columns[(x - 1) % columns.size()]) {
        if (window.present) {
          retain(native_tail, window.pressure.native);
          retain(ap_tail, window.pressure.ap);
          window = {};
        }
      }
    }
    if (!native_tail.empty()) {
      limits[layer] = {native_tail.top(), ap_tail.top()};
    }
  };
  if (lanes != 0) {
    workers.run(lanes, [&](size_t lane) {
      for (size_t offset = lane; offset < active; offset += lanes) {
        build(grid.getBottomLayerIdx() + static_cast<int>(offset));
      }
    });
  }
  return limits;
}

using GRWideTreeKey = std::vector<std::tuple<int, int, int, int>>;
using GRTreeKey = std::variant<std::vector<uint64_t>, GRWideTreeKey>;

GRTreeKey grTreeKey(const GRTree& tree, const GRGridGraph& grid)
{
  GRTreeKey result;
  auto append = [&](int kind, int layer, int x, int y) {
    if (auto* packed = std::get_if<0>(&result)) {
      if (grCanPackCoord(x, y, layer)) {
        packed->push_back((uint64_t(kind) << 63) | grPackCoord(x, y, layer));
        return;
      }
      GRWideTreeKey wide;
      wide.reserve(packed->size() + 1);
      constexpr uint64_t mask = (uint64_t{1} << 24) - 1;
      for (uint64_t key : *packed) {
        wide.emplace_back(key >> 63, (key >> 48) & 0x7fff, (key >> 24) & mask, key & mask);
      }
      result = std::move(wide);
    }
    std::get<1>(result).emplace_back(kind, layer, x, y);
  };
  for (const auto& wire : tree.wire_list) {
    for (GRWireEdgeIter it(grid, wire.first, wire.second); it.isValid(); it.next()) {
      const auto& edge = it.getEdgeId();
      append(0, edge.layer_idx, edge.x, edge.y);
    }
  }
  for (const auto& via : tree.via_list) {
    for (int layer = via.bottom_layer_idx; layer < via.top_layer_idx; ++layer) {
      append(1, layer, via.coord.get_x(), via.coord.get_y());
    }
  }
  std::visit(
      [](auto& edges) {
        std::sort(edges.begin(), edges.end());
        edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
      },
      result);
  return result;
}

struct TrialMember
{
  const GRRiskFootprint& original_fp;
  const GRCommittedUsage& original_usage;
  GRRiskFootprint current_fp;
  GRCommittedUsage current_usage;
  GRTree tree;
};

class SparseTrialState
{
 public:
  SparseTrialState(const GRGridGraph& grid, const GRGlobalRisk& risk, const std::vector<GRNet>& nets, const std::vector<GRCommittedUsage>& usage,
                   double via_demand, const GRHotspotLimits& limits, GRSearchDemand& demand, std::span<const GRHotspotPressure> committed = {})
      : grid_(grid), risk_(risk), nets_(nets), usage_(usage), via_demand_(via_demand), limits_(limits), demand_(demand), committed_(committed)
  {
  }

  void begin()
  {
    demand_.begin();
    hidden_delta_.begin(64, true);
    members.clear();
  }

  double demandAt(const GRWireEdgeId& edge) const { return demand_.get(edge, grid_.getWireEdge(edge).getDemand()); }

  double hiddenAt(const GRWireEdgeId& edge) const
  {
    const auto* delta = hidden_delta_.find(grEdgeIndex(grid_, edge));
    return std::max(0.0, risk_.hiddenAt(edge) + (delta ? *delta : 0.0));
  }

  void replace(size_t net, GRTree tree)
  {
    auto& member = removeCurrent(net);
    member.current_usage.assign(nets_[net], grid_, tree);
    member.current_fp = risk_.footprint(nets_[net], tree);
    member.tree = std::move(tree);
    apply(member.current_usage, member.current_fp, 1.0);
  }

  void replacePrecomputed(size_t net, GRTree tree, GRCommittedUsage usage, GRRiskFootprint fp)
  {
    auto& member = removeCurrent(net);
    member.current_usage = std::move(usage);
    member.current_fp = std::move(fp);
    member.tree = std::move(tree);
    apply(member.current_usage, member.current_fp, 1.0);
  }

  // Replay in commit order to keep trial rounding and clamping out of the acceptance ledger.
  void replay()
  {
    demand_.begin();
    hidden_delta_.begin(64, true);
    for (const auto& [net, member] : members) {
      apply(member.original_usage, member.original_fp, -1.0);
      apply(member.current_usage, member.current_fp, 1.0);
    }
  }

  GRWorstResources resources() const;
  std::map<size_t, TrialMember> members;

 private:
  TrialMember& removeCurrent(size_t net)
  {
    auto [it, inserted] = members.try_emplace(net, TrialMember{risk_.get(net), usage_[net], {}, {}, {}});
    auto& member = it->second;
    apply(inserted ? member.original_usage : member.current_usage, inserted ? member.original_fp : member.current_fp, -1.0);
    return member;
  }

  void apply(const GRCommittedUsage& usage, const GRRiskFootprint& fp, double sign)
  {
    demand_.applyUsage(grid_, usage, via_demand_, sign);
    for (const auto& [edge, amount] : fp.exempt) {
      hidden_delta_.getOrInsert(grEdgeIndex(grid_, edge)) += sign * amount;
    }
  }

  const GRGridGraph& grid_;
  const GRGlobalRisk& risk_;
  const std::vector<GRNet>& nets_;
  const std::vector<GRCommittedUsage>& usage_;
  double via_demand_;
  const GRHotspotLimits& limits_;
  GRSearchDemand& demand_;
  GRNetScratchMap<double> hidden_delta_;
  std::span<const GRHotspotPressure> committed_;

  GRHotspotPressure beforePressure(const GRWireEdgeId& id) const
  {
    if (!committed_.empty()) {
      return committed_[grEdgeIndex(grid_, id)];
    }
    const auto& edge = grid_.getWireEdge(id);
    const double capacity = edge.getUsableSupply();
    const double demand = edge.getDemand();
    return {grGlobalPressure(capacity, demand), grAPPressure(capacity, demand, risk_.hiddenAt(id))};
  }
};

GRWorstResources SparseTrialState::resources() const
{
  GRWorstResources result;
  std::vector<GRWireEdgeId> touched;
  for (const auto& [net, member] : members) {
    appendEdges(touched, member.original_fp);
    appendEdges(touched, member.current_fp);
  }
  sortEdges(touched);

  struct Window
  {
    GRHotspotPressure delta;
    bool present = false;
  };
  std::vector<GRWireEdgeId> centers;
  GRNetScratchMap<Window> windows;
  windows.begin(0);
  double combined_before = 0;
  double combined_delta = 0;
  for (const auto& id : touched) {
    const auto& edge = grid_.getWireEdge(id);
    const double capacity = edge.getUsableSupply();
    const double after = demandAt(id);
    const double after_ap = hiddenAt(id);
    const auto [native_before, ap_before] = beforePressure(id);
    const double native_delta = grGlobalPressure(capacity, after) - native_before;
    const double ap_delta = grAPPressure(capacity, after, after_ap) - ap_before;
    combined_before += native_before + ap_before;
    combined_delta += native_delta + ap_delta;

    const double overflow_increase = std::max(0.0, after - capacity) - edge.getOverflow();
    if (overflow_increase > GRParams::kEpsilon) {
      result.progress.overflow += overflow_increase;
      result.constraints.push_back({GRWorstPressureKind::kOverflow, edge.getOverflow(), {id}});
    }
    if (native_delta == 0 && ap_delta == 0) {
      continue;
    }
    for (int dx = -1; dx <= 1; ++dx) {
      for (int dy = -1; dy <= 1; ++dy) {
        const GRWireEdgeId center{id.x + dx, id.y + dy, id.layer_idx};
        if (center.x < 0 || center.x >= grid_.getXSize() || center.y < 0 || center.y >= grid_.getYSize()) {
          continue;
        }
        auto& window = windows.getOrInsert(grEdgeIndex(grid_, center));
        if (!window.present) {
          centers.push_back(center);
          window.present = true;
        }
        window.delta.native += native_delta;
        window.delta.ap += ap_delta;
      }
    }
  }

  std::sort(centers.begin(), centers.end());
  for (const auto& center : centers) {
    const auto& delta = windows.find(grEdgeIndex(grid_, center))->delta;
    if (delta.native <= GRParams::kEpsilon && delta.ap <= GRParams::kEpsilon) {
      continue;
    }
    GRHotspotPressure before;
    std::array<GRWireEdgeId, 9> window_edges;
    size_t edge_count = 0;
    for (int dx = -1; dx <= 1; ++dx) {
      for (int dy = -1; dy <= 1; ++dy) {
        const GRWireEdgeId id{center.x + dx, center.y + dy, center.layer_idx};
        if (!grid_.hasWireEdge(id)) {
          continue;
        }
        window_edges[edge_count++] = id;
        const auto [native, ap] = beforePressure(id);
        before.native += native;
        before.ap += ap;
      }
    }
    const auto& limit = limits_.at(center.layer_idx);
    const double native_limit = std::max(before.native, limit.native);
    const double ap_limit = std::max(before.ap, limit.ap);
    const double native_excess = before.native + delta.native - native_limit;
    const double ap_excess = before.ap + delta.ap - ap_limit;
    if (native_excess > GRParams::kEpsilon) {
      result.progress.pressure += native_excess;
      result.constraints.push_back({GRWorstPressureKind::kNative, native_limit, {window_edges.begin(), window_edges.begin() + edge_count}});
    }
    if (ap_excess > GRParams::kEpsilon) {
      result.progress.pressure += ap_excess;
      result.constraints.push_back({GRWorstPressureKind::kAP, ap_limit, {window_edges.begin(), window_edges.begin() + edge_count}});
    }
  }
  if (combined_delta > GRParams::kEpsilon) {
    result.progress.pressure += combined_delta;
    result.constraints.push_back({GRWorstPressureKind::kCombined, combined_before, std::move(touched)});
  }
  return result;
}

std::vector<std::pair<GRHotspotSearch::Key, double>> grWorstHotspotPrices(const GRWorstResources& resource, const SparseTrialState& trial,
                                                                          const GRGridGraph& grid, const GRGlobalRisk& risk)
{
  std::vector<std::pair<GRHotspotSearch::Key, double>> prices;
  for (const auto& constraint : resource.constraints) {
    double after_pressure = 0;
    double positive_increase = 0;
    struct EdgeChange
    {
      double pressure;
      double demand;
    };
    std::vector<EdgeChange> contributions;
    contributions.reserve(constraint.edges.size());
    for (const auto& id : constraint.edges) {
      const auto& before = grid.getWireEdge(id);
      const double after = trial.demandAt(id);
      const double old_ap = risk.hiddenAt(id);
      const double new_ap = trial.hiddenAt(id);
      const double old_p = grReliefPressure(before.getUsableSupply(), before.getDemand(), old_ap, constraint.kind);
      const double new_p = grReliefPressure(before.getUsableSupply(), after, new_ap, constraint.kind);
      after_pressure += new_p;
      const double increase = std::max(0.0, new_p - old_p);
      positive_increase += increase;
      contributions.push_back({increase, std::max(0.0, after - before.getDemand()) + std::max(0.0, new_ap - old_ap)});
    }
    const double excess = after_pressure - constraint.limit;
    if (excess <= GRParams::kEpsilon) {
      continue;
    }

    for (size_t i = 0; i < contributions.size(); ++i) {
      const auto& id = constraint.edges[i];
      const auto& change = contributions[i];
      const double price = GRHotspotSearch::contribution(excess, positive_increase, change.pressure, change.demand);
      if (price <= GRParams::kEpsilon) {
        continue;
      }
      prices.emplace_back(GRHotspotSearch::Key{id.layer_idx, id.x, id.y}, std::max(0.0, price));
    }
  }
  std::sort(prices.begin(), prices.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  size_t out = 0;
  for (const auto& entry : prices) {
    if (out != 0 && prices[out - 1].first == entry.first) {
      prices[out - 1].second = std::max(prices[out - 1].second, entry.second);
    } else {
      prices[out++] = entry;
    }
  }
  prices.resize(out);
  return prices;
}

constexpr size_t kProtectedWireTail = 10;
constexpr size_t kProtectedHotspotTail = 10;
constexpr size_t kMaxReliefWaves = 2;
constexpr size_t kMaxReliefNeighbors = 8;
constexpr uint8_t kMaxTargetAttempts = 2;
constexpr size_t kMaxReliefCandidates = 3;

struct WorkerScratch
{
  GRMazeWorkspace owned_maze;
  GRMazeWorkspace& maze;
  GRSearchDemand demand;
  GRAPSearchCache ap_cache;
  std::unique_ptr<GRPlanarPriceCache> planar_prices;
  CapacitySearchWorkspace capacity;

  WorkerScratch(const GRGridGraph& grid, GRMazeWorkspace* shared_maze)
      : maze(shared_maze ? *shared_maze : owned_maze), demand(grid), ap_cache(size_t(grid.getXSize()) * grid.getYSize() * grid.getLayerNum())
  {
    maze.init(grid.getXSize(), grid.getYSize());
  }
};

struct WorstProposal
{
  struct WorstMember
  {
    GRTree tree;
    GRCommittedUsage usage;
    GRRiskFootprint fp;
    int64_t wire = 0;
  };
  std::map<size_t, WorstMember> members;
  GRWorstWireEvaluation wire;
};

class GRRefiner
{
 public:
  GRRefiner(GRGridGraph& grid, std::vector<GRNet>& nets, const GRParams& params, const GRMazeCostContext& cost_context, GRMazeWorkspace& maze)
      : grid_(grid),
        nets_(nets),
        params_(params),
        cost_context_(cost_context),
        maze_(maze),
        axis_(RTDM.getDatabase().get_gcell_axis()),
        dbu_(RTDM.getDatabase().get_micron_dbu()),
        entry_wire_(nets.size()),
        current_wire_(nets.size()),
        usage_(nets.size()),
        worker_count_(std::max(1, RTDM.getConfig().thread_number)),
        workers_(worker_count_),
        risk_(grid, params, nets, &workers_),
        scratch_(worker_count_)
  {
    const auto& cells = RTDM.getDatabase().get_gcell_map();
    x_centers_.resize(cells.get_x_size());
    y_centers_.resize(cells.get_y_size());
    for (int x = 0; x < cells.get_x_size(); ++x) {
      x_centers_[x] = cells[x][0].getMidPoint().get_x();
    }
    for (int y = 0; y < cells.get_y_size(); ++y) {
      y_centers_[y] = cells[0][y].getMidPoint().get_y();
    }
    grForEachNet(nets_.size(), &workers_, [&](size_t i) {
      const auto& tree = nets_[i].get_tree();
      current_wire_[i] = entry_wire_[i] = length(tree);
      usage_[i].assign(nets_[i], grid_, tree);
    });
    total_wire_ = std::accumulate(current_wire_.begin(), current_wire_.end(), int64_t{0});
    budget_ = {total_wire_, grPitchScaledLength(kRefinementNetGrowthPitches, RTDM.getOnlyPitch(), 10, dbu_)};
  }

  void run()
  {
    Monitor monitor;
    smoothCongestion();
    if (overflow_ > GRParams::kEpsilon) {
      cleanOverflow();
    }
    repairWorstNets();
    RTLOG.info(Loc::current(), "GR refinement complete, ", monitor.getStatsInfo());
  }

 private:
  int64_t length(const GRTree& tree) const { return grTreeGeometry(tree, x_centers_, y_centers_).first; }

  void ensureScratch(size_t needed)
  {
    for (size_t lane = 0; lane < std::min(needed, scratch_.size()); ++lane) {
      if (!scratch_[lane]) {
        scratch_[lane].emplace(grid_, lane == 0 ? &maze_ : nullptr);
      }
    }
  }

  template <class Fn>
  void searchNetBatch(std::span<const size_t> batch, Fn&& search)
  {
    if (batch.empty()) {
      return;
    }
    const size_t count = batch.size();
    const size_t lanes = std::min(count, scratch_.size());
    std::vector<size_t> order(count);
    std::iota(order.begin(), order.end(), size_t{0});
    std::vector<double> work(count);
    for (size_t slot = 0; slot < count; ++slot) {
      work[slot] = grMazeEstimatedWork(nets_[batch[slot]]);
    }
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return work[a] > work[b]; });

    std::atomic<size_t> next{lanes};
    workers_.run(lanes, [&](size_t lane) {
      for (size_t idx = lane; idx < count; idx = next.fetch_add(1, std::memory_order_relaxed)) {
        search(order[idx], *scratch_[lane]);
      }
    });
  }

  void ripInOverlay(size_t i, GRSearchDemand& demand) const
  {
    demand.begin();
    demand.applyUsage(grid_, usage_[i], params_.via_demand, -1.0);
  }

  void commit(size_t i, GRTree tree, GRRiskFootprint footprint, GRCommittedUsage next_usage)
  {
    usage_[i].apply(grid_, params_.via_demand, -1.0);
    next_usage.apply(grid_, params_.via_demand, 1.0);
    usage_[i] = std::move(next_usage);
    nets_[i].set_tree(std::move(tree));
    risk_.commit(i, std::move(footprint));
  }

  void commit(size_t i, GRTree tree, GRRiskFootprint footprint, int64_t wire)
  {
    GRCommittedUsage next_usage;
    next_usage.assign(nets_[i], grid_, tree);
    commit(i, std::move(tree), std::move(footprint), std::move(next_usage));
    total_wire_ += wire - current_wire_[i];
    current_wire_[i] = wire;
  }

  void smoothCongestion();
  void cleanOverflow();

  using WorstPlanarPrices = std::array<GRSharedPlanarPrices*, 2>;
  std::vector<GRTree> worstCandidates(size_t i, WorkerScratch& worker, SparseTrialState& trial, const WorstPlanarPrices& shared) const;
  std::map<size_t, std::vector<GRPatchBox>> invite(const GRWorstResources& resource, const SparseTrialState& trial, size_t remaining) const;
  bool routeNeighbor(size_t i, const std::vector<GRPatchBox>& windows, std::span<const size_t> pending, const GRWorstResources& targets,
                     SparseTrialState& trial, WorkerScratch& worker, bool pressure_first) const;
  bool relieve(SparseTrialState& trial, WorkerScratch& worker, GRWorstResources resource, bool pressure_first) const;
  WorstProposal evaluateTarget(size_t i, WorkerScratch& worker, const GRHotspotLimits& hotspot_limits, const std::vector<int64_t>& reference,
                               const GRWorstWireLimits& wire_limits, const std::vector<int64_t>& worst_entry_wire, int64_t routing_pitch,
                               const WorstPlanarPrices& shared, std::span<const GRHotspotPressure> committed) const;
  bool finiteTrial(const SparseTrialState& trial, GRSearchDemand& demand) const;
  void repairWorstNets();

  GRGridGraph& grid_;
  std::vector<GRNet>& nets_;
  const GRParams& params_;
  const GRMazeCostContext& cost_context_;
  GRMazeWorkspace& maze_;
  const ScaleAxis& axis_;
  int64_t dbu_;
  std::vector<int32_t> x_centers_;
  std::vector<int32_t> y_centers_;
  std::vector<int64_t> entry_wire_;
  std::vector<int64_t> current_wire_;
  int64_t total_wire_ = 0;
  std::vector<GRCommittedUsage> usage_;
  size_t worker_count_;
  RoutingSearchWorkers workers_;
  GRGlobalRisk risk_;
  GRGlobalWireBudget budget_{};
  GRRiskCost pressure_;
  double overflow_ = 0;
  std::vector<std::optional<WorkerScratch>> scratch_;
};

void GRRefiner::smoothCongestion()
{
  Monitor monitor;
  constexpr double relative_tolerance = 0.01;
  GRRefinementTermination termination(relative_tolerance);
  std::string_view stop_reason;
  const bool mega = grIsMegaScale(nets_.size(), grid_);
  // Keep large-footprint failure witnesses on small designs because reuse controls live batch issuance.
  GRSearchDependencies dependencies(grid_.getXSize(), grid_.getYSize(), grid_.getBottomLayerIdx(), grid_.getTopLayerIdx(), nets_.size(), mega);
  GRFastRefinement policy;
  GRSharedPlanarPrices shared_prices(grid_, params_, risk_, &workers_);
  GRParallelCandidates parallel(workers_, grid_, params_, nets_, usage_, risk_, shared_prices, cost_context_, dependencies, entry_wire_,
                                budget_.net_growth_limit, x_centers_, y_centers_);
  const auto entry_cost = pressure_ = risk_.total();
  const double entry_pressure = entry_cost.total();
  const double entry_overflow = overflow_ = grid_.getTotalOverflow();
  GRParams search = params_;
  GRRefinementCosts costs;
  costs.search_dependencies = &dependencies;
  search.refinement = &costs;
  size_t attempts = 0;
  size_t accepted = 0;
  size_t rounds = 0;
  const GRRefinementProgress entry{pressure_.total(), overflow_, total_wire_};
  GRRefinementProgress previous_full = entry;
  auto sweep_before = entry_cost;
  const double scaled_via = params_.via_demand * 1024.0;
  const bool dyadic_via = std::isfinite(scaled_via) && std::floor(scaled_via) == scaled_via;
  std::vector<size_t> affected;
  std::vector<double> affected_priorities;
  std::vector<uint64_t> seen(nets_.size());
  uint64_t affected_epoch = 0;
  GRPendingQueue pending(nets_.size());
  std::vector<double> priorities(nets_.size());
  std::vector<std::pair<double, size_t>> ranked;
  auto priority = [&](size_t net) {
    if (mega && nets_[net].get_pin_list().size() > 64) {
      return 0.0;
    }
    return risk_.priority(net, mega);
  };
  while (true) {
    ++rounds;
    const bool local = policy.local();
    const GRRefinementProgress before{pressure_.total(), overflow_, total_wire_};
    GRMegaSweepStagnation stagnation(before.pressure, before.overflow);
    bool sweep_early_stopped = false;
    policy.begin(before, nets_.size());
    size_t accepted_this_round = 0;
    pending.clear();
    std::fill(priorities.begin(), priorities.end(), 0.0);
    grForEachNet(nets_.size(), &workers_, [&](size_t i) {
      if (policy.visits(i)) {
        priorities[i] = priority(i);
      }
    });
    ranked.clear();
    for (size_t i = 0; i < nets_.size(); ++i) {
      if (nets_[i].get_pin_list().size() >= 2 && priorities[i] > GRParams::kEpsilon) {
        if (mega) {
          ranked.emplace_back(-priorities[i], i);
        } else {
          pending.set(i, -priorities[i]);
        }
      }
    }
    if (ranked.size() > kGRMegaNetThreshold) {
      std::nth_element(ranked.begin(), ranked.begin() + kGRMegaNetThreshold, ranked.end());
      ranked.resize(kGRMegaNetThreshold);
    }
    for (const auto& [score, net] : ranked) {
      pending.set(net, score);
    }

    const size_t initial_pending = pending.size();
    RTLOG.info(Loc::current(), "GR refinement phase 1 sweep ", rounds, " start: initial=", initial_pending, ", overflow=", overflow_,
               ", pressure=", pressure_.total());
    size_t progress = 0;
    auto log_progress = [&] {
      while (initial_pending >= 100 && progress < 100 && initial_pending - pending.size() >= (initial_pending * (progress + 1) + 99) / 100) {
        const size_t prev_progress = progress;
        ++progress;
        RTLOG.info(Loc::current(), "GR refinement phase 1 sweep ", rounds, " progress ", progress, "%: pending=", pending.size(), ", initial=", initial_pending,
                   ", accepted=", accepted_this_round, ", overflow=", overflow_, ", pressure=", pressure_.total());
        if (mega && !local && stagnation.observe(prev_progress, progress, pressure_.total(), overflow_)) {
          sweep_early_stopped = true;
          RTLOG.info(Loc::current(), "GR refinement phase 1 sweep ", rounds, " early stop at ", progress, "%: remaining=", pending.size(),
                     ", accepted=", accepted_this_round, ", overflow=", overflow_, ", pressure=", pressure_.total());
          break;
        }
      }
    };
    while (!pending.empty() && (!local || overflow_ > GRParams::kEpsilon) && !sweep_early_stopped) {
      const auto i = pending.pop();
      ++attempts;
      auto& net = nets_[i];
      if (dependencies.reusable(i, total_wire_)) {
        if (mega || !policy.live()) {
          parallel.erase(i, policy.live());
        }
        log_progress();
        continue;
      }
      auto proposal = parallel.take(i, pending, total_wire_, policy.live());
      bool rechecked_live = false;
      policy.record(i, proposal.reads);
      if (!dependencies.adopt(std::move(proposal.reads))) {
        if (policy.live()) {
          dependencies.begin();
          rechecked_live = true;
        } else {
          proposal = parallel.recompute(i, pending, total_wire_, policy.live());
          policy.record(i, proposal.reads);
          dependencies.adopt(std::move(proposal.reads));
        }
      }
      auto read_footprint = [&](const GRRiskFootprint& footprint) {
        for (const auto* usage : {&footprint.regular, &footprint.exempt}) {
          for (const auto& [edge, amount] : *usage) {
            dependencies.read(edge.x, edge.y, edge.layer_idx);
          }
        }
      };
      const auto& regular = risk_.get(i).regular;
      const bool defer_ripup = dyadic_via && std::all_of(regular.begin(), regular.end(), [&](const auto& item) {
                                 const auto& [edge, amount] = item;
                                 const double demand = grid_.getWireEdge(edge).getDemand();
                                 const double without = demand - amount;
                                 return demand >= amount && std::bit_cast<uint64_t>(without + amount) == std::bit_cast<uint64_t>(demand);
                               });
      bool ripped = false;
      auto ripup = [&] {
        if (!defer_ripup) {
          shared_prices.beforeRipup(usage_[i].edges());
        }
        usage_[i].apply(grid_, params_.via_demand, -1.0);
        ripped = true;
      };
      if (!defer_ripup) {
        ripup();
      }
      GRTree best;
      GRRiskFootprint best_footprint;
      GRRiskChange best_change;
      int64_t best_wire = current_wire_[i];
      bool found = false;
      bool restricted_failure = false;
      for (int generation = 0; generation < 2; ++generation) {
        if (generation == 1 && proposal.guided_skipped) {
          continue;
        }
        const bool guided = generation == 1;
        // Use the best unguided candidate's metrics when testing AP-guided candidates.
        const int64_t reference_wire = best_wire;
        const double reference_native = found ? best_change.native : 0.0;
        const double reference_overflow = found ? best_change.overflow : 0.0;
        for (auto& candidate : proposal.candidates[generation]) {
          const auto wire = candidate.wire;
          const auto wire_rejection = budget_.rejection(entry_wire_[i], current_wire_[i], wire, total_wire_);
          if (!wire_rejection.empty()) {
            if (wire_rejection == "total_wire_budget") {
              dependencies.rejectedByTotalBudget(budget_.entry_total + budget_.entry_total / 200 + current_wire_[i] - wire);
            }
            continue;
          }
          read_footprint(candidate.footprint);
          auto delta = ripped ? risk_.preview(i, candidate.footprint) : risk_.previewUnripped(i, candidate.footprint);
          if (delta.overflow > GRParams::kEpsilon || delta.total() >= -GRParams::kEpsilon) {
            continue;
          }
          if (guided
              && (wire > reference_wire || delta.native > reference_native + GRParams::kEpsilon || delta.overflow > reference_overflow + GRParams::kEpsilon)) {
            continue;
          }
          if (!candidate.connected) {
            continue;
          }
          if (!ripped) {
            ripup();
          }
          if (!isTreeFinite(grid_, net, search, candidate.tree, /*reject_nan=*/false)) {
            continue;
          }
          if (local && delta.overflow >= -GRParams::kEpsilon) {
            restricted_failure = true;
            continue;
          }
          if (!found || delta.total() < best_change.total() || (delta.total() == best_change.total() && wire < best_wire)) {
            found = true;
            best = std::move(candidate.tree);
            best_footprint = std::move(candidate.footprint);
            best_change = std::move(delta);
            best_wire = wire;
          }
        }
      }
      std::vector<GRWireEdgeId> changed_edges;
      if (found) {
        // Find owners of changed routing or AP demand before replacing this net's footprint in the owner index.
        affected.clear();
        ++affected_epoch;
        const bool live = policy.live();
        const bool erase_proposals = mega || !live;
        changed_edges = risk_.changedEdges(i, best_footprint);
        for (const auto& edge : changed_edges) {
          const auto& owners = risk_.owners(edge);
          for (size_t neighbor : owners) {
            if (seen[neighbor] != affected_epoch) {
              seen[neighbor] = affected_epoch;
              if (pending.contains(neighbor)) {
                affected.push_back(neighbor);
              } else if (erase_proposals && parallel.contains(neighbor, live)) {
                parallel.erase(neighbor, live);
              }
            }
          }
          dependencies.changed(edge.x, edge.y, edge.layer_idx);
        }
        usage_[i].assign(net, grid_, best);
        usage_[i].apply(grid_, params_.via_demand, 1.0);
        net.set_tree(std::move(best));
        dependencies.changedNet(i);
        risk_.commit(i, std::move(best_footprint));
        total_wire_ += best_wire - current_wire_[i];
        current_wire_[i] = best_wire;
        pressure_.native += best_change.native;
        pressure_.ap += best_change.ap;
        overflow_ += best_change.overflow;
        ++accepted;
        ++accepted_this_round;
        // Refresh pending owners now and revisit processed nets in the next full sweep.
        const bool parallel_refresh = affected.size() >= 64 && workers_.size() > 1;
        if (parallel_refresh) {
          affected_priorities.resize(affected.size());
          const size_t lanes = std::min(workers_.size(), affected.size() / 16);
          workers_.run(lanes, [&](size_t lane) {
            for (size_t k = affected.size() * lane / lanes; k < affected.size() * (lane + 1) / lanes; ++k) {
              affected_priorities[k] = priority(affected[k]);
            }
          });
        }
        for (size_t k = 0; k < affected.size(); ++k) {
          const size_t neighbor = affected[k];
          const double next = parallel_refresh ? affected_priorities[k] : priority(neighbor);
          if (next == priorities[neighbor]) {
            continue;
          }
          priorities[neighbor] = next;
          if (next > GRParams::kEpsilon) {
            pending.set(neighbor, -next);
          } else {
            pending.erase(neighbor);
            if (erase_proposals) {
              parallel.erase(neighbor, live);
            }
          }
        }
      } else {
        if (ripped) {
          usage_[i].apply(grid_, params_.via_demand, 1.0);
        }
        // Discard stale or window-limited failures before they can block a fresh search.
        if (rechecked_live || restricted_failure) {
          dependencies.changedNet(i);
        } else {
          dependencies.rememberFailure(i);
        }
      }
      if (ripped && shared_prices.refresh(changed_edges)) {
        parallel.demandDrifted();
      }
      log_progress();
    }
    parallel.clear(policy.live());
    const auto sweep_after = risk_.total();
    const double grid_overflow = grid_.getTotalOverflow();
    pressure_ = sweep_after;
    overflow_ = grid_overflow;
    RTLOG.info(Loc::current(), "GR refinement phase 1 sweep ", rounds, ": attempts=", attempts, ", accepted=", accepted, ", pressure=", entry_pressure, " -> ",
               pressure_.total(), ", overflow=", entry_overflow, " -> ", overflow_, ", wire_um=", double(total_wire_) / dbu_);
    stop_reason = {};
    if (!local) {
      stop_reason = termination.observe({sweep_before.native, sweep_before.ap}, {sweep_after.native, sweep_after.ap}, grid_overflow, accepted_this_round,
                                        previous_full.overflow);
    }
    const GRRefinementProgress now{pressure_.total(), overflow_, total_wire_};
    stop_reason = policy.finish(entry, before, now, previous_full, sweep_before, sweep_after, relative_tolerance, termination, stop_reason, grid_, risk_,
                                worker_count_);
    if (!local) {
      previous_full = now;
    }
    if (mega && stop_reason.empty()) {
      const double ovf_drop = before.overflow - now.overflow;
      const double press_gain = GRRefinementTermination::relativeGain(before.pressure, now.pressure);
      if (entry_overflow <= GRParams::kEpsilon && rounds >= 1) {
        stop_reason = "mega_scale_zero_overflow_cap";
      } else if (ovf_drop < 1.0 && press_gain < relative_tolerance) {
        stop_reason = "mega_scale_diminishing_returns";
      } else if (rounds >= 2) {
        stop_reason = "mega_scale_sweep_limit";
      }
    }
    if (!stop_reason.empty()) {
      break;
    }
    sweep_before = sweep_after;
  }

  pressure_ = risk_.total();
  overflow_ = grid_.getTotalOverflow();
  RTLOG.info(Loc::current(), "GR refinement phase 1 (congestion): rounds=", rounds, ", attempted=", attempts, ", accepted=", accepted,
             ", pressure=", entry_pressure, "->", pressure_.total(), ", overflow=", entry_overflow, "->", overflow_, ", stop=", stop_reason, ", ",
             monitor.getStatsInfo());
}

void GRRefiner::cleanOverflow()
{
  ensureScratch(1);
  const bool mega = grIsMegaScale(nets_.size(), grid_);
  constexpr size_t max_attempts = 20000;
  const auto seeds = collectSeeds(grid_, params_, workers_);
  auto& worker = *scratch_.front();
  std::vector<bool> tried(nets_.size());
  std::vector<GRWireEdgeId> deferred;
  size_t attempted = 0;
  size_t accepted = 0;
  auto owners = [&](const GRWireEdgeId& id) {
    std::vector<std::tuple<double, size_t, size_t>> result;
    const double excess = grid_.getWireEdge(id).getOverflow();
    if (excess <= GRParams::kEpsilon) {
      return result;
    }
    for (size_t i : risk_.owners(id)) {
      if (tried[i] || (mega && nets_[i].get_pin_list().size() > 64)) {
        continue;
      }
      const auto& tree = nets_[i].get_tree();
      const double use = grValueOrZero(risk_.get(i).regular, id);
      if (!tree.wire_list.empty() && use > GRParams::kEpsilon) {
        result.emplace_back(-std::min(excess, use), tree.wire_list.size() + tree.via_list.size(), i);
      }
    }
    return result;
  };
  auto attempt = [&](size_t i, const GRWireEdgeId& seed) {
    tried[i] = true;
    ++attempted;
    const std::vector<GRPatchBox> windows{patchWindow(grid_, seed)};
    const auto& net = nets_[i];
    const GRLocalPatchPlan plan(net, windows);
    if (plan.components.empty()) {
      return false;
    }
    const auto& edge = grid_.getWireEdge(seed);
    const double cap = edge.getUsableSupply();
    const double premium = congestionCost(params_, cap, edge.getDemand(), 0) - congestionCost(params_, cap, cap, 0);
    GRHotspotSearch feedback;
    feedback.addRound({{{seed.layer_idx, seed.x, seed.y}, std::max(0.0, premium)}});
    ripInOverlay(i, worker.demand);
    GRRefinementCosts costs{.hotspot_search = &feedback, .search_demand = &worker.demand};
    GRParams search = params_;
    search.refinement = &costs;
    GRTree patch;
    if (!buildLocalPatch(plan, net, grid_, grid_, search, windows, patch, true, {}, nullptr, &worker.capacity)) {
      return false;
    }
    const auto wire = length(patch);
    if (!budget_.rejection(entry_wire_[i], current_wire_[i], wire, total_wire_).empty()) {
      return false;
    }
    auto footprint = risk_.footprint(net, patch);
    const auto change = compareEdges(grid_, worker.demand, risk_.get(i).regular, footprint.regular);
    if (change.removed <= GRParams::kEpsilon || change.added > GRParams::kEpsilon) {
      return false;
    }
    const auto delta = risk_.preview(i, footprint, &worker.demand);
    costs.hotspot_search = nullptr;
    if (!(delta.total() < -GRParams::kEpsilon) || !isSingleTree(patch) || !(treeCost(grid_, net, search, patch) < GRParams::kInf)) {
      return false;
    }
    commit(i, std::move(patch), std::move(footprint), wire);
    pressure_.native += delta.native;
    pressure_.ap += delta.ap;
    ++accepted;
    return true;
  };

  for (const auto& seed : seeds) {
    if (mega && attempted >= max_attempts) {
      break;
    }
    const auto choices = owners(seed.edge);
    if (choices.empty()) {
      continue;
    }
    attempt(std::get<2>(*std::min_element(choices.begin(), choices.end())), seed.edge);
    if (choices.size() > 1 && grid_.getWireEdge(seed.edge).getOverflow() > GRParams::kEpsilon) {
      deferred.push_back(seed.edge);
    }
  }
  for (const auto& seed : deferred) {
    if (mega && attempted >= max_attempts) {
      break;
    }
    auto choices = owners(seed);
    std::sort(choices.begin(), choices.end());
    for (const auto& choice : choices) {
      if (attempt(std::get<2>(choice), seed) || (mega && attempted >= max_attempts)) {
        break;
      }
    }
  }
  overflow_ = grid_.getTotalOverflow();
  RTLOG.info(Loc::current(), "GR refinement phase 2 (residual cleanup): attempted=", attempted, ", accepted=", accepted, ", overflow=", overflow_);
}
std::vector<GRTree> GRRefiner::worstCandidates(size_t i, WorkerScratch& worker, SparseTrialState& trial, const WorstPlanarPrices& shared) const
{
  const auto& net = nets_[i];
  const auto wire = current_wire_[i];
  const bool mega = grIsMegaScale(nets_.size(), grid_);
  const bool congested_large_grid = static_cast<size_t>(grid_.getXSize()) * static_cast<size_t>(grid_.getYSize()) > 65536 && overflow_ > 500.0;
  std::optional<GRSearchBounds> bounds;
  if (!net.get_pin_list().empty()) {
    bounds = mazeSearchBounds(net.get_pin_list(), x_centers_, y_centers_, wire - 1, mega || congested_large_grid);
  }
  const auto* maze_bounds = bounds ? &*bounds : nullptr;
  ripInOverlay(i, worker.demand);
  GRRefinementCosts costs{.search_demand = &worker.demand};
  GRParams search = params_;
  search.refinement = &costs;
  auto ap = risk_.apSearch(i, &worker.ap_cache, &worker.demand);
  std::vector<std::pair<int64_t, GRTree>> ranked;
  std::set<GRTreeKey> seen;
  auto add = [&](GRTree tree) -> bool {
    const auto candidate_wire = length(tree);
    if (candidate_wire < wire && grTreeConnected(net.get_pin_list(), tree) && isTreeFinite(grid_, net, search, tree)
        && seen.insert(grTreeKey(tree, grid_)).second) {
      ranked.emplace_back(candidate_wire, std::move(tree));
      return true;
    }
    return false;
  };

  std::vector<std::vector<PlanarCoord>> paths;
  GRTree tree;
  const double weights[2] = {params_.initial_cost_weight, params_.cost_weight};
  for (size_t weight_idx = 0; weight_idx < 2; ++weight_idx) {
    if (weight_idx == 1 && weights[1] == weights[0]) {
      continue;
    }
    if (!worker.planar_prices) {
      worker.planar_prices = std::make_unique<GRPlanarPriceCache>();
    }
    auto& prices = *worker.planar_prices;
    const auto& background = *shared[weight_idx];
    prices.bind(background);
    for (const auto& edge : net.getExemptEdges()) {
      prices.exclude(background.key(edge));
    }
    for (const auto& edge : usage_[i].edges()) {
      prices.exclude(background.key(edge));
    }
    for (const auto& [edge, amount] : risk_.get(i).exempt) {
      prices.exclude(background.key(edge));
    }
    costs.planar_prices = &prices;
    GRParams native = search;
    native.cost_weight = weights[weight_idx];
    const double lw = cost_context_.getLengthWeight(native);
    const bool built = buildMazePathList(net, grid_, native, cost_context_, lw, worker.maze, paths, nullptr, maze_bounds)
                       && buildTreeFromPaths(net, grid_, native, paths, tree);
    const bool same_paths = built && unchangedPlanarCost(net, grid_, native, &ap, paths);
    const bool same_layers = same_paths && unchangedLayerCost(net, grid_, native, &ap, tree);
    if (built) {
      add(std::move(tree));
    }
    GRRefinementCosts guided_costs = costs;
    guided_costs.ap_search = &ap;
    GRParams guided = native;
    guided.refinement = &guided_costs;
    if (!same_layers && (same_paths || buildMazePathList(net, grid_, guided, cost_context_, lw, worker.maze, paths, nullptr, maze_bounds))
        && buildTreeFromPaths(net, grid_, guided, paths, tree)) {
      add(std::move(tree));
    }
  }
  costs.planar_prices = nullptr;
  GRParams compact = search;
  compact.cost_weight = params_.initial_cost_weight;
  if (buildPatternTree(net, grid_, compact, tree)) {
    add(std::move(tree));
  }
  const auto windows = grCapacityWireWindows(net.get_pin_list(), axis_, wire - 1);
  const GRNeighborhoodSearch soft{true, &windows, {}};
  if (!windows.empty()) {
    const auto& [lx, ly, ux, uy] = windows.front();
    const size_t grid_points = (size_t(ux) - lx + 1) * (size_t(uy) - ly + 1) * grActiveLayerCount(grid_);
    if ((!(mega || congested_large_grid) || grid_points <= 200000)
        && buildCapacityTree(net, grid_, grid_, search, tree, 0, true, 1.0, &soft, nullptr, nullptr, &worker.capacity)) {
      add(std::move(tree));
    }
  }

  if (ranked.empty()) {
    return {};
  }
  auto shorter = [](const auto& a, const auto& b) { return a.first < b.first; };
  std::stable_sort(ranked.begin(), ranked.end(), shorter);
  const size_t seed_count = 1;
  for (size_t seed_idx = 0; seed_idx < seed_count; ++seed_idx) {
    GRTree current = ranked[seed_idx].second;
    GRHotspotSearch feedback;
    for (size_t round = 0; round < 3; ++round) {
      trial.begin();
      trial.replace(i, current);
      const auto failed = trial.resources();
      if (failed.ok()) {
        break;
      }
      auto prices = grWorstHotspotPrices(failed, trial, grid_, risk_);
      if (prices.empty()) {
        break;
      }
      feedback.addRound(prices);
      ripInOverlay(i, worker.demand);
      GRRefinementCosts hotspot_costs = costs;
      hotspot_costs.ap_search = &ap;
      hotspot_costs.hotspot_search = &feedback;
      GRParams hotspot_guided = search;
      hotspot_guided.cost_weight = params_.initial_cost_weight;
      hotspot_guided.refinement = &hotspot_costs;
      const double lw = cost_context_.getLengthWeight(hotspot_guided);
      if (!buildMazePathList(net, grid_, hotspot_guided, cost_context_, lw, worker.maze, paths, nullptr, maze_bounds)
          || !buildTreeFromPaths(net, grid_, hotspot_guided, paths, tree) || length(tree) >= wire) {
        break;
      }
      current = tree;
      if (!add(std::move(tree))) {
        break;
      }
    }
  }
  std::stable_sort(ranked.begin(), ranked.end(), shorter);
  std::vector<GRTree> result;
  result.reserve(ranked.size());
  for (auto& [wire, candidate] : ranked) {
    result.push_back(std::move(candidate));
  }
  return result;
}

std::map<size_t, std::vector<GRPatchBox>> GRRefiner::invite(const GRWorstResources& resource, const SparseTrialState& trial, size_t remaining) const
{
  GRNetScratchMap<size_t> indices;
  indices.begin(resource.constraints.size());
  std::vector<GRWireEdgeId> ids;
  std::vector<GRReliefConstraint> constraints;
  for (const auto& constraint : resource.constraints) {
    auto& target = constraints.emplace_back(GRReliefConstraint{constraint.kind, constraint.limit, {}});
    for (const auto& edge : constraint.edges) {
      auto& slot = indices.getOrInsert(grEdgeIndex(grid_, edge));
      if (slot == 0) {
        ids.push_back(edge);
        slot = ids.size();
      }
      target.edges.push_back(slot - 1);
    }
  }

  std::vector<GRReliefEdge> ledger;
  ledger.reserve(ids.size());
  for (const auto& edge : ids) {
    auto& value = ledger.emplace_back(GRReliefEdge{grid_.getWireEdge(edge).getUsableSupply(), trial.demandAt(edge), trial.hiddenAt(edge), {}});
    risk_.forEachOwner(edge, [&](size_t i) {
      const size_t pins = nets_[i].get_pin_list().size();
      if (trial.members.contains(i) || pins < 2 || (grIsMegaScale(nets_.size(), grid_) && pins > 64)) {
        return;
      }
      const auto& fp = risk_.get(i);
      value.owners.emplace_back(i, GRReliefUsage{grValueOrZero(fp.regular, edge), grValueOrZero(fp.exempt, edge)});
    });
  }
  const auto plan = grPlanRelief(std::move(ledger), constraints, GRParams::kEpsilon, remaining);
  std::map<size_t, std::vector<GRPatchBox>> windows;
  for (size_t rank = 0; rank < plan.owners.size(); ++rank) {
    auto& boxes = windows[plan.owners[rank]];
    for (size_t index : plan.affected_edges[rank]) {
      const auto& edge = ids[index];
      boxes.push_back(
          {std::max(0, edge.x - 2), std::max(0, edge.y - 2), std::min(grid_.getXSize() - 1, edge.x + 3), std::min(grid_.getYSize() - 1, edge.y + 3)});
    }
  }
  return windows;
}

bool GRRefiner::routeNeighbor(size_t i, const std::vector<GRPatchBox>& windows, std::span<const size_t> pending, const GRWorstResources& targets,
                              SparseTrialState& trial, WorkerScratch& worker, bool pressure_first) const
{
  const auto& net = nets_[i];
  const auto& original = net.get_tree();
  const GRLocalPatchPlan plan(net, original, windows);

  // Restore pending neighbors' demand for scoring so temporary rip-ups earn no relief credit.
  GRNetScratchMap<GRReliefUsage> pending_delta;
  pending_delta.begin(64, true);
  for (size_t other : pending) {
    const auto& member = trial.members.at(other);
    visitGRUsageUnion(std::array{&member.original_fp.regular, &member.original_fp.exempt, &member.current_fp.regular, &member.current_fp.exempt},
                      [&](const auto& edge, const auto& amounts) {
                        if (amounts[0] != amounts[2] || amounts[1] != amounts[3]) {
                          auto& delta = pending_delta.getOrInsert(grEdgeIndex(grid_, edge));
                          delta.native += amounts[0] - amounts[2];
                          delta.ap += amounts[1] - amounts[3];
                        }
                      });
  }

  trial.replace(i, {});
  GRRefinementCosts costs{.search_demand = &worker.demand};
  GRParams search = params_;
  search.refinement = &costs;
  using Score = std::tuple<double, double, double, int64_t>;
  std::optional<Score> best;
  GRTree best_tree;
  auto consider = [&](const GRTree& tree, const GRRiskFootprint& fp) {
    if (!(treeCost(grid_, net, search, tree) < GRParams::kInf)) {
      return;
    }
    bool overflowing = false;
    double pressure_delta = 0;
    visitGRUsageUnion(std::array{&fp.regular, &fp.exempt}, [&](const auto& id, const auto& amounts) {
      const auto& edge = grid_.getWireEdge(id);
      const double cap = edge.getUsableSupply();
      const double demand = trial.demandAt(id);
      const double hidden = trial.hiddenAt(id);
      const double after = GRGridGraph::updatedDemand(demand, amounts[0], "neighbor trial");
      overflowing |= amounts[0] > 0 && std::max(0.0, after - cap) > edge.getOverflow() + GRParams::kEpsilon;
      pressure_delta += grReliefPressure(cap, after, hidden + amounts[1], GRWorstPressureKind::kCombined)
                        - grReliefPressure(cap, demand, hidden, GRWorstPressureKind::kCombined);
    });
    if (overflowing) {
      return;
    }

    double deficit = 0;
    for (const auto& target : targets.constraints) {
      double pressure = 0;
      for (const auto& id : target.edges) {
        const auto* pending_amount = pending_delta.find(grEdgeIndex(grid_, id));
        const GRReliefUsage candidate{grValueOrZero(fp.regular, id), grValueOrZero(fp.exempt, id)};
        const auto edge = grReliefCompletedEdge(grid_.getWireEdge(id).getUsableSupply(), {trial.demandAt(id), trial.hiddenAt(id)}, {},
                                                pending_amount ? *pending_amount : GRReliefUsage{}, candidate);
        pressure += grReliefPressure(edge, target.kind);
      }
      deficit += std::max(0.0, pressure - target.limit);
    }
    const auto wire = length(tree);
    const Score score = pressure_first ? Score{deficit, pressure_delta, double(wire), wire} : Score{deficit, double(wire), pressure_delta, wire};
    if (!best || score < *best) {
      best = score;
      best_tree = tree;
    }
  };
  consider(original, risk_.get(i));
  if (!plan.components.empty()) {
    bool diverged = false;
    GRTree patch;
    if (buildLocalPatch(plan, net, grid_, grid_, search, windows, patch, true, {}, &diverged, &worker.capacity)) {
      consider(patch, risk_.footprint(net, patch));
    }
    if (diverged && (!best || std::get<0>(*best) > GRParams::kEpsilon)
        && buildLocalPatch(plan, net, grid_, grid_, search, windows, patch, false, {}, nullptr, &worker.capacity)) {
      consider(patch, risk_.footprint(net, patch));
    }
  }
  if (!best) {
    return false;
  }
  trial.replace(i, std::move(best_tree));
  return true;
}

bool GRRefiner::relieve(SparseTrialState& trial, WorkerScratch& worker, GRWorstResources resource, bool pressure_first) const
{
  size_t invited = 0;
  for (size_t wave = 0; wave < kMaxReliefWaves && invited < kMaxReliefNeighbors; ++wave) {
    const auto windows = invite(resource, trial, kMaxReliefNeighbors - invited);
    if (windows.empty()) {
      break;
    }
    invited += windows.size();
    std::vector<size_t> newcomers;
    for (const auto& [i, boxes] : windows) {
      newcomers.push_back(i);
    }
    std::sort(newcomers.begin(), newcomers.end(), [&](size_t a, size_t b) {
      return std::tuple{!nets_[a].isClock(), -current_wire_[a], a} < std::tuple{!nets_[b].isClock(), -current_wire_[b], b};
    });

    for (size_t i : newcomers) {
      auto outside = patchEdges(nets_[i].get_tree());
      std::erase_if(outside, [&](const auto& edge) { return patchInside(edge, windows.at(i)); });
      trial.replace(i, patchTree(outside));
    }
    auto pending = std::span<const size_t>(newcomers);
    bool complete = true;
    for (size_t i : newcomers) {
      pending = pending.subspan(1);
      if (!routeNeighbor(i, windows.at(i), pending, resource, trial, worker, pressure_first)) {
        complete = false;
        break;
      }
    }
    if (!complete) {
      // Erase failed newcomers before replay to restore their committed routes.
      for (size_t i : newcomers) {
        trial.members.erase(i);
      }
      trial.replay();
      return false;
    }
    const auto before = resource.progress;
    trial.replay();
    resource = trial.resources();
    if (resource.ok()) {
      return true;
    }
    const auto after = resource.progress;
    if (after.overflow > before.overflow + GRParams::kEpsilon
        || (after.overflow >= before.overflow - GRParams::kEpsilon && after.pressure >= before.pressure - GRParams::kEpsilon)) {
      break;
    }
  }
  return false;
}

WorstProposal GRRefiner::evaluateTarget(size_t i, WorkerScratch& worker, const GRHotspotLimits& hotspot_limits, const std::vector<int64_t>& reference,
                                        const GRWorstWireLimits& wire_limits, const std::vector<int64_t>& worst_entry_wire, int64_t routing_pitch,
                                        const WorstPlanarPrices& shared, std::span<const GRHotspotPressure> committed) const
{
  SparseTrialState trial(grid_, risk_, nets_, usage_, params_.via_demand, hotspot_limits, worker.demand, committed);
  const auto candidates = worstCandidates(i, worker, trial, shared);
  WorstProposal best;
  auto considerTrial = [&](bool direct) -> bool {
    std::map<size_t, int64_t> changed;
    for (const auto& [net, member] : trial.members) {
      changed.emplace(net, length(member.tree));
    }
    const auto wire = evaluateWorstWireChange(i, current_wire_, reference, changed, wire_limits, worst_entry_wire, routing_pitch);
    if (!wire.allowed) {
      return false;
    }
    const bool connected = std::all_of(trial.members.begin(), trial.members.end(),
                                       [&](const auto& entry) { return grTreeConnected(nets_[entry.first].get_pin_list(), entry.second.tree); });
    if (!connected || (!direct && !finiteTrial(trial, worker.demand))) {
      return false;
    }
    if (best.members.empty() || std::tuple{wire.score(), wire.net_gain} > std::tuple{best.wire.score(), best.wire.net_gain}) {
      best.members.clear();
      for (auto& [net, member] : trial.members) {
        best.members.emplace(
            net, WorstProposal::WorstMember{std::move(member.tree), std::move(member.current_usage), std::move(member.current_fp), changed.at(net)});
      }
      best.wire = wire;
    }
    return true;
  };
  auto maxDirectScore = [&](int64_t cand_wire) {
    return double(current_wire_[i] - cand_wire)
           + (grWorstGrowthPenalty(current_wire_[i], worst_entry_wire[i], routing_pitch) - grWorstGrowthPenalty(cand_wire, worst_entry_wire[i], routing_pitch));
  };

  struct FailedCandidate
  {
    size_t rank;
    int64_t wire;
    GRWorstResources resources;
  };
  std::vector<FailedCandidate> failed;
  for (size_t rank = 0; rank < candidates.size(); ++rank) {
    const auto& candidate = candidates[rank];
    const int64_t cand_wire = length(candidate);
    trial.begin();
    trial.replace(i, candidate);
    auto resources = trial.resources();
    if (resources.ok()) {
      if (considerTrial(true)) {
        break;
      }
    } else {
      failed.push_back({rank, cand_wire, std::move(resources)});
    }
  }

  auto cannotBeatBest
      = [&](const FailedCandidate& entry) { return !best.members.empty() && maxDirectScore(entry.wire) <= best.wire.score() + GRParams::kEpsilon; };
  std::erase_if(failed, cannotBeatBest);
  if (failed.size() > kMaxReliefCandidates) {
    std::nth_element(failed.begin() + 1, failed.begin() + kMaxReliefCandidates, failed.end(), [](const auto& a, const auto& b) {
      return std::tuple{a.resources.progress.overflow, a.resources.progress.pressure, a.wire, a.rank}
             < std::tuple{b.resources.progress.overflow, b.resources.progress.pressure, b.wire, b.rank};
    });
    failed.resize(kMaxReliefCandidates);
    std::sort(failed.begin(), failed.end(), [](const auto& a, const auto& b) { return a.rank < b.rank; });
  }
  for (auto& entry : failed) {
    if (cannotBeatBest(entry)) {
      break;
    }
    trial.begin();
    trial.replace(i, candidates[entry.rank]);
    const bool wire_ok = relieve(trial, worker, entry.resources, false) && considerTrial(false);
    if (!wire_ok) {
      trial.begin();
      trial.replace(i, candidates[entry.rank]);
      if (relieve(trial, worker, std::move(entry.resources), true)) {
        considerTrial(false);
      }
    }
  }
  return best;
}

bool GRRefiner::finiteTrial(const SparseTrialState& trial, GRSearchDemand& demand) const
{
  // Validate each candidate against live trial demand, including sibling changes and earlier commits.
  GRRefinementCosts costs{.search_demand = &demand};
  GRParams search = params_;
  search.refinement = &costs;
  for (const auto& [net, member] : trial.members) {
    demand.applyUsage(grid_, member.current_usage, params_.via_demand, -1.0);
    const bool finite = isTreeFinite(grid_, nets_[net], search, member.tree);
    demand.applyUsage(grid_, member.current_usage, params_.via_demand, 1.0);
    if (!finite) {
      return false;
    }
  }
  return true;
}

void GRRefiner::repairWorstNets()
{
  ensureScratch(1);
  Monitor monitor;
  const bool mega = grIsMegaScale(nets_.size(), grid_);
  constexpr size_t max_attempts = 20000;
  const auto worst_entry_wire = current_wire_;
  const auto previous_total = total_wire_;
  std::vector<GRHotspotPressure> committed;
  GRHotspotLimits hotspot_limits;
  std::optional<GRSharedPlanarPrices> compact_prices;
  std::optional<GRSharedPlanarPrices> current_prices;
  auto refreshPressure = [&](const GRWireEdgeId& id) {
    const auto& edge = grid_.getWireEdge(id);
    const double capacity = edge.getUsableSupply();
    const double demand = edge.getDemand();
    const size_t index = grEdgeIndex(grid_, id);
    committed[index] = {grGlobalPressure(capacity, demand), grAPPressure(capacity, demand, risk_.hiddenDense()[index])};
  };
  const int64_t routing_pitch = RTDM.getOnlyPitch();
  const int64_t multipin_min = grPitchScaledLength(kMultiPinDetourPitches, routing_pitch, kMultiPinDetourMicrons, dbu_);
  const int64_t two_pin_min = grPitchScaledLength(kTwoPinDetourPitches, routing_pitch, kTwoPinDetourMicrons, dbu_);
  const int64_t min_thresh = std::min(multipin_min, two_pin_min);
  std::vector<int64_t> reference(nets_.size());
  std::vector<size_t> pin_counts(nets_.size());
  std::vector<uint8_t> tried(nets_.size());
  std::vector<uint8_t> attempt_count(nets_.size());
  grForEachNet(nets_.size(), &workers_, [&](size_t i) {
    pin_counts[i] = nets_[i].get_pin_list().size();
    tried[i] = mega && pin_counts[i] > 64;
    const bool skip_reference = tried[i] || pin_counts[i] < 2 || current_wire_[i] < min_thresh;
    reference[i] = skip_reference ? current_wire_[i] : grSteinerReferenceLength(nets_[i], x_centers_, y_centers_);
  });
  GRWorstWireRanking ranking(current_wire_, reference, kProtectedWireTail, &workers_);
  std::vector<uint8_t> failed_net(nets_.size(), 0);
  auto& demand = scratch_.front()->demand;
  SparseTrialState verifier(grid_, risk_, nets_, usage_, params_.via_demand, hotspot_limits, demand);
  size_t attempted = 0;
  size_t accepted = 0;
  size_t neighbors = 0;
  size_t retries = 0;
  size_t progress = 0;
  while (!mega || attempted < max_attempts) {
    const size_t batch_size = std::min<size_t>(worker_count_, 32) * 2;
    const auto targets = ranking.nextBatch(pin_counts, tried, multipin_min, two_pin_min, mega ? std::min(batch_size, max_attempts - attempted) : batch_size);
    if (targets.empty()) {
      break;
    }
    if (!compact_prices) {
      const size_t plane = size_t(grid_.getXSize()) * grid_.getYSize();
      committed.resize(plane * grActiveLayerCount(grid_));
      grForEachNet(committed.size(), &workers_, [&](size_t index) {
        const size_t cell = index % plane;
        const GRWireEdgeId id{int(cell / grid_.getYSize()), int(cell % grid_.getYSize()), grid_.getBottomLayerIdx() + int(index / plane)};
        if (grid_.hasWireEdge(id)) {
          refreshPressure(id);
        }
      });
      hotspot_limits = grWorstHotspotLimits(grid_, committed, kProtectedHotspotTail, workers_);
      GRParams compact = params_;
      compact.cost_weight = params_.initial_cost_weight;
      compact_prices.emplace(grid_, compact, risk_, &workers_);
      if (params_.cost_weight != compact.cost_weight) {
        current_prices.emplace(grid_, params_, risk_, &workers_);
      }
    }
    const WorstPlanarPrices shared{&*compact_prices, current_prices ? &*current_prices : &*compact_prices};
    for (size_t primary : targets) {
      ++attempt_count[primary];
    }
    attempted += targets.size();
    ensureScratch(targets.size());
    std::vector<WorstProposal> proposals(targets.size());
    searchNetBatch(targets, [&](size_t slot, WorkerScratch& worker) {
      proposals[slot] = evaluateTarget(targets[slot], worker, hotspot_limits, reference, ranking.limits(), worst_entry_wire, routing_pitch, shared, committed);
    });

    std::set<size_t> batch_modified_nets;
    std::vector<GRWireEdgeId> batch_dirty;
    auto retry = [&](size_t primary) {
      if (attempt_count[primary] >= kMaxTargetAttempts) {
        tried[primary] = 1;
        failed_net[primary] = 0;
      } else {
        ++retries;
      }
    };
    for (size_t slot = 0; slot < targets.size(); ++slot) {
      const size_t primary = targets[slot];
      auto& proposal = proposals[slot];
      if (proposal.members.empty()) {
        tried[primary] = 1;
        failed_net[primary] = attempt_count[primary] < kMaxTargetAttempts ? 1 : 0;
        continue;
      }
      if (std::any_of(proposal.members.begin(), proposal.members.end(), [&](const auto& item) { return batch_modified_nets.contains(item.first); })) {
        retry(primary);
        continue;
      }
      verifier.begin();
      std::map<size_t, int64_t> changed;
      for (auto& [net, member] : proposal.members) {
        changed.emplace(net, member.wire);
        verifier.replacePrecomputed(net, std::move(member.tree), std::move(member.usage), std::move(member.fp));
      }
      const auto wire = evaluateWorstWireChange(primary, current_wire_, reference, changed, ranking.limits(), worst_entry_wire, routing_pitch);
      if (!wire.allowed || !verifier.resources().ok() || !finiteTrial(verifier, demand)) {
        retry(primary);
        continue;
      }
      std::vector<GRWireEdgeId> changed_edges;
      for (const auto& [net, member] : verifier.members) {
        const auto edges = risk_.changedEdges(net, member.current_fp);
        changed_edges.insert(changed_edges.end(), edges.begin(), edges.end());
        for (const auto* usage : {&member.original_usage, &std::as_const(member.current_usage)}) {
          const auto& ids = usage->edges();
          batch_dirty.insert(batch_dirty.end(), ids.begin(), ids.end());
        }
      }
      batch_dirty.insert(batch_dirty.end(), changed_edges.begin(), changed_edges.end());
      for (auto& [net, member] : verifier.members) {
        commit(net, std::move(member.tree), std::move(member.current_fp), std::move(member.current_usage));
        total_wire_ += changed.at(net) - current_wire_[net];
        batch_modified_nets.insert(net);
      }
      ranking.commit(changed);
      tried[primary] = 1;
      failed_net[primary] = 0;
      sortEdges(changed_edges);
      for (const auto& edge : changed_edges) {
        risk_.forEachOwner(edge, [&](size_t nb) {
          if (failed_net[nb] && attempt_count[nb] < kMaxTargetAttempts) {
            tried[nb] = 0;
            failed_net[nb] = 0;
          }
        });
      }
      ++accepted;
      neighbors += changed.size() - 1;
    }
    sortEdges(batch_dirty);
    for (const auto& edge : batch_dirty) {
      refreshPressure(edge);
    }
    compact_prices->refresh(batch_dirty);
    if (current_prices) {
      current_prices->refresh(batch_dirty);
    }
    while (mega && progress < attempted * 100 / max_attempts) {
      ++progress;
      RTLOG.info(Loc::current(), "GR refinement phase 3 progress ", progress, "%: attempted=", attempted, ", max_attempts=", max_attempts,
                 ", accepted=", accepted);
    }
  }
  RTLOG.info(Loc::current(), "GR refinement phase 3 (worst-net repair): attempted=", attempted, ", accepted=", accepted, ", neighbors=", neighbors,
             ", retries=", retries, ", wire=", previous_total, "->", total_wire_, ", wire_um=", double(total_wire_) / dbu_,
             ", overflow=", grid_.getTotalOverflow(), ", ", monitor.getStatsInfo());
}

}

GRReliefPlan grPlanRelief(std::vector<GRReliefEdge> edges, const std::vector<GRReliefConstraint>& constraints, double epsilon, size_t max_owners)
{
  std::vector<size_t> owners;
  for (const auto& edge : edges) {
    for (const auto& [owner, usage] : edge.owners) {
      owners.push_back(owner);
    }
  }
  std::sort(owners.begin(), owners.end());
  owners.erase(std::unique(owners.begin(), owners.end()), owners.end());

  std::vector<std::vector<std::pair<size_t, GRReliefUsage>>> owner_edges(owners.size());
  for (size_t id = 0; id < edges.size(); ++id) {
    for (auto& [owner, usage] : edges[id].owners) {
      owner = std::lower_bound(owners.begin(), owners.end(), owner) - owners.begin();
      owner_edges[owner].emplace_back(id, usage);
    }
  }
  struct State
  {
    bool active = false;
    std::vector<std::pair<size_t, double>> credits;
  };
  std::vector<State> states(constraints.size());
  std::vector<std::vector<size_t>> owner_constraints(owners.size());
  for (size_t c = 0; c < constraints.size(); ++c) {
    for (size_t id : constraints[c].edges) {
      for (const auto& [owner, usage] : edges.at(id).owners) {
        auto& incidence = owner_constraints[owner];
        if (incidence.empty() || incidence.back() != c) {
          incidence.push_back(c);
          states[c].credits.emplace_back(owner, 0.0);
        }
      }
    }
  }

  std::vector<size_t> active_edges(edges.size());
  std::vector<bool> selected(owners.size());
  std::vector<double> reduction(owners.size());
  auto evaluate = [&](size_t c) {
    const auto& constraint = constraints[c];
    auto& state = states[c];
    double pressure = 0.0;
    for (size_t id : constraint.edges) {
      pressure += grReliefPressure(edges[id], constraint.kind);
    }
    const double excess = pressure - constraint.limit;
    const bool active = !(excess <= epsilon);
    if (active != state.active) {
      for (size_t id : constraint.edges) {
        if (active) {
          ++active_edges[id];
        } else {
          --active_edges[id];
        }
      }
      state.active = active;
    }
    if (!active) {
      return;
    }
    for (size_t id : constraint.edges) {
      const auto& edge = edges[id];
      const double before = grReliefPressure(edge, constraint.kind);
      for (const auto& [owner, usage] : edge.owners) {
        if (selected[owner]) {
          continue;
        }
        const double native = std::max(0.0, edge.native - usage.native);
        const double ap = std::max(0.0, edge.ap - usage.ap);
        reduction[owner] += std::max(0.0, before - grReliefPressure(edge.capacity, native, ap, constraint.kind));
      }
    }
    for (auto& [owner, credit] : state.credits) {
      credit = std::min(excess, reduction[owner]);
      reduction[owner] = 0.0;
    }
  };
  for (size_t c = 0; c < constraints.size(); ++c) {
    evaluate(c);
  }

  GRReliefPlan result;
  std::vector<double> benefit(owners.size());
  std::vector<bool> has_benefit(owners.size());
  while (result.owners.size() < max_owners) {
    std::fill(benefit.begin(), benefit.end(), 0.0);
    std::fill(has_benefit.begin(), has_benefit.end(), false);
    // Re-sum cached credits in constraint order to preserve rounding.
    for (const auto& state : states) {
      if (!state.active) {
        continue;
      }
      for (const auto& [owner, credit] : state.credits) {
        if (!selected[owner]) {
          benefit[owner] += credit;
          has_benefit[owner] = true;
        }
      }
    }
    size_t best = owners.size();
    for (size_t owner = 0; owner < owners.size(); ++owner) {
      if (has_benefit[owner] && (best == owners.size() || benefit[best] < benefit[owner])) {
        best = owner;
      }
    }
    if (best == owners.size() || benefit[best] <= epsilon) {
      break;
    }
    selected[best] = true;
    result.owners.push_back(owners[best]);
    auto& affected = result.affected_edges.emplace_back();
    for (const auto& [id, usage] : owner_edges[best]) {
      auto& edge = edges[id];
      if (active_edges[id] && (usage.native > 0 || usage.ap > 0)) {
        affected.push_back(id);
      }
      edge.native = std::max(0.0, edge.native - usage.native);
      edge.ap = std::max(0.0, edge.ap - usage.ap);
    }
    for (size_t c : owner_constraints[best]) {
      evaluate(c);
    }
  }
  return result;
}

GRWorstWireEvaluation evaluateWorstWireChange(size_t primary, const std::vector<int64_t>& before, const std::vector<int64_t>& reference,
                                              const std::map<size_t, int64_t>& changed, const GRWorstWireLimits& limits, const std::vector<int64_t>& entry_wire,
                                              int64_t length_floor)
{
  GRWorstWireEvaluation result;
  result.allowed = grWorstWireAllowed(primary, before, reference, changed, limits);
  for (const auto& [net, wire] : changed) {
    result.net_gain += before.at(net) - wire;
    result.growth_penalty_before += grWorstGrowthPenalty(before.at(net), entry_wire.at(net), length_floor);
    result.growth_penalty_after += grWorstGrowthPenalty(wire, entry_wire.at(net), length_floor);
  }
  if (result.allowed && result.score() <= 0) {
    result.allowed = false;
  }
  return result;
}

void refineGR(GRGridGraph& grid, std::vector<GRNet>& nets, const GRParams& params, const GRMazeCostContext& cost_context, GRMazeWorkspace& maze)
{
  if (!nets.empty()) {
    GRRefiner(grid, nets, params, cost_context, maze).run();
  }
}

}
