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
#include <atomic>
#include <bit>
#include <bitset>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <set>
#include <span>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "GRCost.hpp"
#include "GRGridGraph.hpp"
#include "GRNet.hpp"
#include "GRParams.hpp"
#include "refinement/RefinementToolkit.hpp"

namespace irt {

class ScaleAxis;

inline constexpr double grMazeIterationCostWeight(int32_t iteration, double initial_cost_weight, double max_cost_weight)
{
  constexpr std::array ramp{0.40, 0.65, 0.85, 1.00};
  return std::min(ramp[std::clamp(iteration, 0, 3)] * initial_cost_weight, max_cost_weight);
}

inline constexpr double grMazeHistoryStep(int32_t iteration)
{
  return iteration < 2 ? 1.5 : 3.0;
}

inline constexpr size_t grScaledCleanupMaxNetNum(size_t total_net_num, int32_t floor_limit)
{
  if (floor_limit <= 0) {
    return 0;
  }
  return std::max<size_t>(static_cast<size_t>(floor_limit), total_net_num / 10);
}

inline constexpr size_t kGRInvalidEdgeIndex = std::numeric_limits<size_t>::max();
inline constexpr size_t kGRMegaNetThreshold = 200000;
inline constexpr size_t kGRMegaGridCellThreshold = 250000;

inline bool grIsMegaScale(size_t net_count, const GRGridGraph& grid)
{
  const size_t x = grid.getXSize() > 0 ? static_cast<size_t>(grid.getXSize()) : 0;
  const size_t y = grid.getYSize() > 0 ? static_cast<size_t>(grid.getYSize()) : 0;
  return net_count > kGRMegaNetThreshold || x * y > kGRMegaGridCellThreshold;
}

inline int32_t grActiveLayer(int32_t layer, int32_t bottom, int32_t top)
{
  return bottom >= 0 && layer >= bottom && layer <= top ? layer - bottom : -1;
}

inline size_t grActiveLayerCount(const GRGridGraph& grid)
{
  return size_t(grActiveLayer(grid.getTopLayerIdx(), grid.getBottomLayerIdx(), grid.getTopLayerIdx()) + 1);
}

inline size_t grEdgeIndex(const GRGridGraph& grid, const GRWireEdgeId& edge)
{
  const auto layer = grActiveLayer(edge.layer_idx, grid.getBottomLayerIdx(), grid.getTopLayerIdx());
  if (layer < 0 || edge.x < 0 || edge.x >= grid.getXSize() || edge.y < 0 || edge.y >= grid.getYSize()) {
    return kGRInvalidEdgeIndex;
  }
  return (size_t(layer) * grid.getXSize() + edge.x) * grid.getYSize() + edge.y;
}

inline size_t grEdgeTileIndex(size_t tiles_x, size_t tiles_y, int x, int y, int layer)
{
  return (size_t(layer) * tiles_x + size_t(x) / 8) * tiles_y + size_t(y) / 8;
}

inline unsigned grEdgeTileBitIndex(int x, int y)
{
  return unsigned((x & 7) * 8 + (y & 7));
}

template <class Map>
double grValueOrZero(const Map& values, const typename Map::key_type& key)
{
  auto found = values.find(key);
  return found == values.end() ? 0.0 : found->second;
}

// Scope scratch values to the current net's footprint and reset them by epoch.
template <class Value, class Key = size_t>
class GRNetScratchMap
{
 public:
  void begin(size_t expected, bool keep_capacity = false)
  {
    const size_t needed = std::bit_ceil(std::max(size_t{8}, expected * 2));
    ++epoch_;
    if (epoch_ == 0 || needed > slots_.size() || (!keep_capacity && slots_.size() > 256 && slots_.size() / needed > 8)) {
      std::vector<Slot>(needed).swap(slots_);
      if (epoch_ == 0) {
        epoch_ = 1;
      }
    }
    size_ = 0;
  }

  Value& getOrInsert(Key key)
  {
    size_t i = position(key);
    if (slots_[i].epoch == epoch_) {
      return slots_[i].value;
    }
    if (size_ >= slots_.size() / 2) {
      std::vector<Slot> old(slots_.size() * 2);
      old.swap(slots_);
      for (const auto& slot : old) {
        if (slot.epoch == epoch_) {
          slots_[position(slot.key)] = slot;
        }
      }
      i = position(key);
    }
    ++size_;
    slots_[i] = {key, epoch_, {}};
    return slots_[i].value;
  }

  const Value* find(Key key) const
  {
    if (slots_.empty()) {
      return nullptr;
    }
    const auto& slot = slots_[position(key)];
    return slot.epoch == epoch_ ? &slot.value : nullptr;
  }

 private:
  struct Slot
  {
    Key key{};
    uint64_t epoch{};
    Value value{};
  };
  size_t position(Key key) const
  {
    const size_t mask = slots_.size() - 1;
    uint64_t hash = uint64_t(key) * 0x9e3779b97f4a7c15ULL;
    size_t i = (hash ^ (hash >> 32)) & mask;
    while (slots_[i].epoch == epoch_ && slots_[i].key != key) {
      i = (i + 1) & mask;
    }
    return i;
  }
  std::vector<Slot> slots_;
  uint64_t epoch_ = 0;
  size_t size_ = 0;
};

// Visit the union of usage maps in sorted edge order to preserve accumulation order.
template <size_t N, typename Usage, typename Visitor>
void visitGRUsageUnion(const std::array<const Usage*, N>& maps, Visitor visit)
{
  std::array<typename Usage::const_iterator, N> positions;
  std::array<typename Usage::const_iterator, N> ends;
  for (size_t i = 0; i < N; ++i) {
    positions[i] = maps[i]->begin();
    ends[i] = maps[i]->end();
  }
  while (true) {
    size_t first = N;
    for (size_t i = 0; i < N; ++i) {
      if (positions[i] != ends[i] && (first == N || positions[i]->first < positions[first]->first)) {
        first = i;
      }
    }
    if (first == N) {
      return;
    }
    const auto key = positions[first]->first;
    std::array<typename Usage::mapped_type, N> values{};
    constexpr bool track_presence = std::is_invocable_v<Visitor&, decltype(key), decltype(values)&, const std::bitset<N>&>;
    std::bitset<N> present;
    for (size_t i = 0; i < N; ++i) {
      if (positions[i] == ends[i] || key < positions[i]->first) {
        continue;
      }
      if constexpr (track_presence) {
        present[i] = true;
      }
      values[i] = positions[i]->second;
      ++positions[i];
    }
    if constexpr (track_presence) {
      visit(key, values, present);
    } else {
      visit(key, values);
    }
  }
}

// Apply wire and via updates in order, with a near-zero clamp after each update.
class GRCommittedUsage
{
 public:
  void assign(const GRNet& net, const GRGridGraph& grid, const GRTree& tree)
  {
    edges_.clear();
    wires_ = 0;
    net.visitUsage(
        grid, tree,
        [&](const auto& e) {
          edges_.push_back(e);
          ++wires_;
        },
        [&](const auto& e) { edges_.push_back(e); });
  }

  template <class Visit>
  void visit(double via_demand, Visit apply) const
  {
    for (size_t i = 0; i < wires_; ++i) {
      apply(edges_[i], 1.0, "wire edge");
    }
    for (size_t i = wires_; i < edges_.size(); ++i) {
      apply(edges_[i], via_demand, "via projection");
    }
  }

  const std::vector<GRWireEdgeId>& edges() const { return edges_; }

  void apply(GRGridGraph& grid, double via_demand, double sign) const
  {
    visit(via_demand, [&](const auto& edge, double amount, const char* kind) { grid.addDemand(edge, sign * amount, kind); });
  }

 private:
  std::vector<GRWireEdgeId> edges_;
  size_t wires_ = 0;
};

// Workers share a read-only committed grid and keep private demand for modified tiles.
class GRSearchDemand
{
 public:
  explicit GRSearchDemand(const GRGridGraph& grid)
      : tiles_x_((size_t(grid.getXSize()) + 7) / 8),
        tiles_y_((size_t(grid.getYSize()) + 7) / 8),
        bottom_(grid.getBottomLayerIdx()),
        top_(grid.getTopLayerIdx()),
        directory_(tiles_x_ * tiles_y_ * grActiveLayerCount(grid))
  {
  }

  void begin()
  {
    for (const auto& page : pages_) {
      directory_[page.tile] = 0;
    }
    pages_.clear();
  }

  void add(const GRWireEdgeId& edge, double background, double delta, const char* kind)
  {
    const auto layer = grActiveLayer(edge.layer_idx, bottom_, top_);
    if (layer < 0) {
      return;
    }
    const size_t tile = grEdgeTileIndex(tiles_x_, tiles_y_, edge.x, edge.y, layer);
    size_t& page_index = directory_[tile];
    if (page_index == 0) {
      pages_.emplace_back(tile);
      page_index = pages_.size();
    }
    auto& page = pages_[page_index - 1];
    const unsigned offset = grEdgeTileBitIndex(edge.x, edge.y);
    const uint64_t bit = uint64_t{1} << offset;
    double before = (page.present & bit) ? page.demand[offset] : background;
    page.demand[offset] = GRGridGraph::updatedDemand(before, delta, kind);
    page.present |= bit;
  }

  void subtract(const GRWireEdgeId& edge, double background, double amount, const char* kind) { add(edge, background, -amount, kind); }

  void applyUsage(const GRGridGraph& grid, const GRCommittedUsage& usage, double via_demand, double sign)
  {
    usage.visit(via_demand, [&](const auto& edge, double amount, const char* kind) { add(edge, grid.getWireEdge(edge).getDemand(), sign * amount, kind); });
  }

  double get(const GRWireEdgeId& edge, double background) const
  {
    const auto layer = grActiveLayer(edge.layer_idx, bottom_, top_);
    if (layer < 0) {
      return background;
    }
    const size_t i = directory_[grEdgeTileIndex(tiles_x_, tiles_y_, edge.x, edge.y, layer)];
    if (i == 0) {
      return background;
    }
    const auto& page = pages_[i - 1];
    const unsigned offset = grEdgeTileBitIndex(edge.x, edge.y);
    return (page.present & (uint64_t{1} << offset)) ? page.demand[offset] : background;
  }

 private:
  struct Page
  {
    explicit Page(size_t id) : tile(id) {}
    Page(const Page& other) noexcept { *this = other; }
    Page& operator=(const Page& other) noexcept
    {
      tile = other.tile;
      present = other.present;
      for (uint64_t bits = present; bits; bits &= bits - 1) {
        const auto offset = std::countr_zero(bits);
        demand[offset] = other.demand[offset];
      }
      return *this;
    }
    size_t tile;
    uint64_t present = 0;
    std::array<double, 64> demand;
  };
  size_t tiles_x_;
  size_t tiles_y_;
  int32_t bottom_;
  int32_t top_;
  std::vector<size_t> directory_;
  std::vector<Page> pages_;
};

// Overlay partial-tree demand on the background grid or demand view.
class GRCapacityDemand
{
 public:
  explicit GRCapacityDemand(const GRGridGraph& grid, const GRCapacityDemand* background = nullptr, const GRSearchDemand* search_demand = nullptr)
      : grid_(grid), background_(background), search_demand_(search_demand)
  {
  }

  void setSearchDemand(const GRSearchDemand* search_demand) { search_demand_ = search_demand; }

  void assign(const GRNet& net, const GRParams& params, const GRTree& tree, std::span<const GRPin> pins_override = {})
  {
    values_.begin(tree.wire_list.size() + tree.via_list.size());
    auto add = [&](const GRWireEdgeId& edge, double delta, const char* kind) {
      const auto key = grEdgeIndex(grid_, edge);
      if (key == kGRInvalidEdgeIndex) {
        return;
      }
      const double value = read(edge, key, nullptr);
      values_.getOrInsert(key) = GRGridGraph::updatedDemand(value, delta, kind);
    };
    net.visitUsage(
        grid_, tree, [&](const auto& edge) { add(edge, 1.0, "wire edge"); }, [&](const auto& edge) { add(edge, params.via_demand, "via projection"); },
        [](const GRWireEdgeId&) {}, pins_override);
  }

  double get(const GRWireEdgeId& edge) const { return read(edge, grEdgeIndex(grid_, edge), nullptr); }

 private:
  double read(const GRWireEdgeId& edge, size_t key, const GRSearchDemand* overlay) const
  {
    if (key == kGRInvalidEdgeIndex) {
      return 0.0;
    }
    if (auto value = values_.find(key)) {
      return *value;
    }
    if (!overlay) {
      overlay = search_demand_;
    }
    if (background_) {
      return background_->read(edge, key, overlay);
    }
    const double committed = grid_.getWireEdge(edge).getDemand();
    return overlay ? overlay->get(edge, committed) : committed;
  }
  const GRGridGraph& grid_;
  const GRCapacityDemand* background_;
  const GRSearchDemand* search_demand_ = nullptr;
  GRNetScratchMap<double> values_;
};

// Scale exempt AP pressure by at least one track to keep it finite at zero capacity.
inline double grAPPressure(double capacity, double native_demand, double exempt_demand)
{
  const double scale = std::max(1.0, capacity);
  return exempt_demand * (2.0 * native_demand + exempt_demand) / (scale * scale);
}

// Apply a soft pressure increase above 90% utilization and check overflow separately.
inline double grGlobalPressure(double supply, double demand)
{
  demand = std::max(0.0, demand);
  if (supply <= 0.0) {
    return demand * demand;
  }
  const double utilization = demand / supply;
  const double square = utilization * utilization;
  const double hotspot = std::max(0.0, (utilization - 0.9) / 0.1);
  return square * square + hotspot * hotspot;
}

struct GRGlobalWireBudget
{
  int64_t entry_total;
  int64_t net_growth_limit;

  // Measure growth from stage entry and round the 0.5% total allowance down to whole DBU.
  std::string_view rejection(int64_t entry_net, int64_t current_net, int64_t candidate_net, int64_t current_total) const
  {
    if (candidate_net - entry_net > net_growth_limit) {
      return "net_wire_budget";
    }
    if (current_total - current_net + candidate_net - entry_total > entry_total / 200) {
      return "total_wire_budget";
    }
    return {};
  }
};

enum class GRAPSearchUse : std::size_t
{
  Planar,
  Wire,
  Via
};

// Charge only increases in AP pressure relative to the net's current footprint.
inline double grAPSearchPositiveChange(double capacity, double demand, double hidden, double own_hidden, double own_native, double amount, bool exempt,
                                       GRAPSearchUse use)
{
  if (own_hidden < 0 || hidden < own_hidden || own_native < 0 || amount < 0) {
    throw std::logic_error("Invalid incremental AP search occupancy");
  }
  const double new_native = demand + (exempt ? 0.0 : amount);
  const double new_hidden = hidden - own_hidden + (exempt && use != GRAPSearchUse::Via ? amount : 0.0);
  return std::max(0.0, grAPPressure(capacity, new_native, new_hidden) - grAPPressure(capacity, demand + own_native, hidden));
}

struct GRAPOwnUsage
{
  double native = 0;
  double exempt = 0;
};
// Validate the full edge tag and query amount before reusing a cached price.
class GRAPSearchCache
{
 public:
  explicit GRAPSearchCache(size_t edges) : prices_(std::bit_ceil(std::clamp(edges, size_t{1}, kMaxPriceSlots))) {}

  uint64_t beginNet(size_t expected_own_edges = 0)
  {
    if (++epoch_ == 0) {
      std::fill(prices_.begin(), prices_.end(), Entry{});
      epoch_ = 1;
    }
    own_.begin(expected_own_edges);
    return epoch_;
  }

  void addOwnUsage(size_t edge, uint64_t epoch, double native, double exempt)
  {
    assert(epoch == epoch_);
    auto& value = own_.getOrInsert(edge);
    value.native += native;
    value.exempt += exempt;
  }
  GRAPOwnUsage ownUsage(size_t edge, uint64_t epoch) const
  {
    const auto* value = epoch == epoch_ ? own_.find(edge) : nullptr;
    return value ? *value : GRAPOwnUsage{};
  }

  template <class Compute>
  double lookup(size_t edge, size_t mode, double amount, uint64_t epoch, Compute&& compute)
  {
    assert(mode < 6 && epoch == epoch_);
    const uint64_t hash = uint64_t(edge) * 0x9e3779b97f4a7c15ULL + mode * 0xd6e8feb86659fd93ULL;
    auto& slot = prices_[(hash ^ (hash >> 32)) & (prices_.size() - 1)];
    const bool hit = slot.epoch == epoch && slot.edge == edge && slot.mode == mode && slot.amount == amount;
    if (!hit) {
      const auto price = compute();
      slot = {epoch, edge, amount, price, static_cast<uint8_t>(mode)};
    }
    return slot.cost;
  }

 private:
  static constexpr size_t kMaxPriceSlots = 4096;
  struct Entry
  {
    uint64_t epoch{};
    size_t edge{};
    double amount{};
    double cost{};
    uint8_t mode{};
  };
  uint64_t epoch_ = 0;
  std::vector<Entry> prices_;
  GRNetScratchMap<GRAPOwnUsage> own_;
};

class GRFlatEdgeMap
{
 public:
  using key_type = GRWireEdgeId;
  using mapped_type = double;
  using value_type = std::pair<key_type, mapped_type>;
  using const_iterator = std::vector<value_type>::const_iterator;

  const_iterator begin() const { return entries_.begin(); }
  const_iterator end() const { return entries_.end(); }
  bool empty() const { return entries_.empty(); }
  size_t size() const { return entries_.size(); }
  void clear() { entries_.clear(); }
  void reserve(size_t size) { entries_.reserve(size); }

  const_iterator find(const key_type& edge) const
  {
    auto pos = lowerBound(edge);
    return pos != end() && grSameEdge(pos->first, edge) ? pos : end();
  }
  bool contains(const key_type& edge) const { return find(edge) != end(); }
  double& operator[](const key_type& edge)
  {
    auto pos = lowerBound(edge);
    if (pos == end() || !grSameEdge(pos->first, edge)) {
      return entries_.emplace(pos, edge, 0.0)->second;
    }
    return entries_[pos - begin()].second;
  }

  void appendSorted(const key_type& edge, double amount)
  {
    assert(entries_.empty() || entries_.back().first < edge);
    entries_.emplace_back(edge, amount);
  }
  void mergeVias(std::vector<GRWireEdgeId>& vias, double amount);

 private:
  const_iterator lowerBound(const key_type& edge) const
  {
    return std::lower_bound(begin(), end(), edge, [](const auto& entry, const auto& key) { return entry.first < key; });
  }
  std::vector<value_type> entries_;
};

using GRRiskUsage = GRFlatEdgeMap;

// Borrow the view for one synchronous search with the net ripped out of routing demand and present in the shadow ledger.
class GRAPSearchView
{
 public:
  using Usage = GRRiskUsage;
  GRAPSearchView(const GRGridGraph& grid, const std::vector<double>& hidden, const Usage& own, const Usage& own_native, GRAPSearchCache* cache = nullptr,
                 const GRSearchDemand* demand = nullptr)
      : grid_(grid), hidden_(hidden), own_(own), own_native_(own_native), cache_(cache), demand_(demand), epoch_(cache ? cache->beginNet(own.size()) : 0)
  {
    if (cache_) {
      for (const auto& [id, amount] : own_native_) {
        const size_t edge_index = grEdgeIndex(grid_, id);
        if (edge_index != kGRInvalidEdgeIndex && hidden_[edge_index] > 0.0) {
          cache_->addOwnUsage(edge_index, epoch_, amount, 0);
        }
      }
      for (const auto& [id, amount] : own_) {
        const auto index = grEdgeIndex(grid_, id);
        if (index != kGRInvalidEdgeIndex) {
          cache_->addOwnUsage(index, epoch_, 0, amount);
        }
      }
    }
  }

  double increment(const GRWireEdgeId& id, double amount, bool exempt, GRAPSearchUse use) const
  {
    const size_t edge_index = grEdgeIndex(grid_, id);
    if (edge_index == kGRInvalidEdgeIndex || (!exempt && hidden_[edge_index] == 0.0)) {
      return 0.0;
    }
    auto compute = [&]() {
      const double hidden = hidden_[edge_index];
      const auto own = cache_ ? cache_->ownUsage(edge_index, epoch_) : GRAPOwnUsage{hidden > 0 ? grValueOrZero(own_native_, id) : 0.0, grValueOrZero(own_, id)};
      const auto& edge = grid_.getWireEdge(id);
      const double demand = demand_ ? demand_->get(id, edge.getDemand()) : edge.getDemand();
      return grAPSearchPositiveChange(edge.getUsableSupply(), demand, hidden, own.exempt, hidden > 0 ? own.native : 0.0, amount, exempt, use);
    };
    if (!cache_) {
      return compute();
    }
    // Share cache tags for planar and wire pricing, with separate tags for via projections.
    const size_t mode = (use == GRAPSearchUse::Via ? 2 : 0) + exempt;
    return cache_->lookup(edge_index, mode, amount, epoch_, compute);
  }

 private:
  const GRGridGraph& grid_;
  const std::vector<double>& hidden_;
  const Usage& own_;
  const Usage& own_native_;
  GRAPSearchCache* cache_;
  const GRSearchDemand* demand_;
  uint64_t epoch_;
};

struct GRRiskFootprint
{
  GRRiskUsage regular;
  GRRiskUsage exempt;
};

struct GRRiskCost
{
  double native = 0;
  double ap = 0;
  double total() const { return native + ap; }
};

struct GRRiskChange : GRRiskCost
{
  double overflow = 0;
};

template <class Visit>
void grForEachNet(size_t count, RoutingSearchWorkers* workers, Visit&& visit)
{
  constexpr size_t chunk = 1024;
  const size_t lanes = workers ? std::min(workers->size(), (count + chunk - 1) / chunk) : 1;
  if (lanes <= 1) {
    for (size_t i = 0; i < count; ++i) {
      visit(i);
    }
    return;
  }
  std::atomic<size_t> next{lanes * chunk};
  workers->run(lanes, [&](size_t lane) {
    for (size_t start = lane * chunk; start < count; start = next.fetch_add(chunk, std::memory_order_relaxed)) {
      const size_t end = std::min(count, start + chunk);
      for (size_t i = start; i < end; ++i) {
        visit(i);
      }
    }
  });
}

// Track shadow AP pressure separately from routing legality and overflow.
class GRGlobalRisk
{
 public:
  GRGlobalRisk(const GRGridGraph& grid, const GRParams& params, const std::vector<GRNet>& nets, RoutingSearchWorkers* workers = nullptr);
  GRRiskFootprint footprint(const GRNet& net, const GRTree& tree) const;
  const GRRiskFootprint& get(size_t i) const { return footprints_.at(i); }
  double hiddenAt(const GRWireEdgeId& edge) const
  {
    const auto index = grEdgeIndex(grid_, edge);
    return index == kGRInvalidEdgeIndex ? 0.0 : hidden_dense_[index];
  }
  const std::vector<double>& hiddenDense() const { return hidden_dense_; }
  const std::vector<uint32_t>& owners(const GRWireEdgeId& edge) const
  {
    static const std::vector<uint32_t> empty;
    const auto index = grEdgeIndex(grid_, edge);
    return index != kGRInvalidEdgeIndex && grid_.hasWireEdge(edge) ? edge_watchers_[index] : empty;
  }
  template <class Fn>
  void forEachOwner(const GRWireEdgeId& edge, Fn&& fn) const
  {
    for (size_t owner : owners(edge)) {
      fn(owner);
    }
  }
  GRAPSearchView apSearch(size_t i, GRAPSearchCache* cache = nullptr, const GRSearchDemand* own_removal = nullptr) const
  {
    return GRAPSearchView(grid_, hidden_dense_, get(i).exempt, get(i).regular, cache, own_removal);
  }
  GRAPSearchView backgroundAPSearch() const
  {
    static const GRRiskUsage empty;
    return GRAPSearchView(grid_, hidden_dense_, empty, empty);
  }
  double priority(size_t i, bool filter = false, bool overflow_only = false) const;
  // Preview with the net ripped up in the demand view and still present in the shadow ledger.
  GRRiskChange preview(size_t i, const GRRiskFootprint& candidate, const GRSearchDemand* ripped = nullptr) const;
  GRRiskChange previewUnripped(size_t i, const GRRiskFootprint& candidate) const;
  std::vector<GRWireEdgeId> changedEdges(size_t i, const GRRiskFootprint& candidate) const;
  void commit(size_t i, GRRiskFootprint candidate);
  GRRiskCost total() const;

 private:
  GRRiskChange previewImpl(size_t owner, const GRRiskFootprint& candidate, bool unripped, const GRSearchDemand* ripped) const;
  void updateOwner(size_t index, uint32_t owner, bool add);
  const GRGridGraph& grid_;
  double via_demand_;
  int reduction_threads_;
  std::vector<GRRiskFootprint> footprints_;
  std::vector<double> hidden_dense_;
  std::vector<std::vector<uint32_t>> edge_watchers_;
};

class GRHotspotSearch
{
 public:
  using Key = std::tuple<int, int, int>;
  using Prices = std::map<Key, double>;

  static double contribution(double excess, double positive_increase, double edge_increase, double added_demand)
  {
    if (excess <= 0 || positive_increase <= 0 || edge_increase <= 0 || added_demand <= 0) {
      return 0;
    }
    return std::min(1.0, excess / positive_increase) * edge_increase / added_demand;
  }

  // Use the strongest price where hotspot windows overlap.
  void addRound(const Prices& evidence) { addEvidence(evidence); }
  void addRound(std::span<const std::pair<Key, double>> evidence) { addEvidence(evidence); }

 private:
  template <class Evidence>
  void addEvidence(const Evidence& evidence)
  {
    if (prices_.empty() && !evidence.empty()) {
      fast_prices_.begin(evidence.size());
    }
    for (const auto& [key, value] : evidence) {
      const auto [layer, x, y] = key;
      const bool masked_layer = layer >= 0 && layer < 64;
      double* fast = masked_layer && grCanPackCoord(x, y, layer) ? &fast_prices_.getOrInsert(grPackCoord(x, y, layer)) : nullptr;
      const double price = prices_[key] += value;
      if (fast) {
        *fast = price;
      }
      min_x_ = std::min(min_x_, x);
      max_x_ = std::max(max_x_, x);
      min_y_ = std::min(min_y_, y);
      max_y_ = std::max(max_y_, y);
      if (masked_layer) {
        layer_mask_ |= uint64_t{1} << layer;
      }
    }
  }

 public:
  double price(int layer, int x, int y) const
  {
    if (x < min_x_ || x > max_x_ || y < min_y_ || y > max_y_) {
      return 0.0;
    }
    if (layer >= 0 && layer < 64) {
      if (!(layer_mask_ & (uint64_t{1} << layer))) {
        return 0.0;
      }
      if (grCanPackCoord(x, y, layer)) {
        const auto* value = fast_prices_.find(grPackCoord(x, y, layer));
        return value ? *value : 0.0;
      }
    }
    return grValueOrZero(prices_, {layer, x, y});
  }
  const Prices& values() const { return prices_; }

 private:
  Prices prices_;
  int min_x_ = std::numeric_limits<int>::max();
  int max_x_ = std::numeric_limits<int>::min();
  int min_y_ = std::numeric_limits<int>::max();
  int max_y_ = std::numeric_limits<int>::min();
  uint64_t layer_mask_ = 0;
  GRNetScratchMap<double, uint64_t> fast_prices_;
};

class GRSearchDependencies;
class GRPlanarPriceCache;

// Search-specific overlays borrow a frozen view of routing resources. A worker owns its demand and cache.
struct GRRefinementCosts
{
  const GRAPSearchView* ap_search = nullptr;
  const GRHotspotSearch* hotspot_search = nullptr;
  GRSearchDependencies* search_dependencies = nullptr;
  const GRSearchDemand* search_demand = nullptr;
  GRPlanarPriceCache* planar_prices = nullptr;
};
double refinedEdgeCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRWireEdgeId& edge_id, double amount, GRAPSearchUse use);
double refinedWireMoveCost(const GRGridGraph& grid, const GRNet& net, const GRParams& params, int32_t x, int32_t y, bool horizontal);

std::pair<int64_t, int64_t> grTreeGeometry(const GRTree& tree);
std::pair<int64_t, int64_t> grTreeGeometry(const GRTree& tree, std::span<const int32_t> x_centers, std::span<const int32_t> y_centers);
bool grTreeConnected(std::span<const GRPin> pins, const GRTree& tree);

inline constexpr int64_t kMultiPinDetourMicrons = 30;
inline constexpr int64_t kTwoPinDetourMicrons = 15;
inline constexpr int64_t kRefinementNetGrowthPitches = 50;
inline constexpr int64_t kMultiPinDetourPitches = 150;
inline constexpr int64_t kTwoPinDetourPitches = 75;
inline constexpr int64_t kCleanupMinExcessPitches = 100;

inline int64_t grPitchScaledLength(int64_t pitches, int64_t routing_pitch, int64_t fallback_microns, int64_t dbu)
{
  return routing_pitch > 0 ? pitches * routing_pitch : fallback_microns * dbu;
}

inline bool grMeetsGroupedExcess(size_t pin_count, int64_t excess, int64_t multipin_minimum, int64_t two_pin_minimum)
{
  return pin_count >= 2 && excess >= (pin_count == 2 ? two_pin_minimum : multipin_minimum);
}

// Measure pin positions at GCell centers in physical DBU.
int64_t grSteinerReferenceLength(const GRNet& net, ScaleAxis& axis);
int64_t grSteinerReferenceLength(const GRNet& net, std::span<const int32_t> x_centers, std::span<const int32_t> y_centers);

struct GRMazeQueueNode
{
  double priority = 0.0;
  int32_t state = -1;
  uint16_t x = 0;
  uint16_t y = 0;
  bool operator<(const GRMazeQueueNode& other) const { return priority > other.priority; }
};

static_assert(sizeof(GRMazeQueueNode) == 16);

// Borrow the priority queue's backing storage and return it empty.
class GRReusableMazeQueue : public std::priority_queue<GRMazeQueueNode>
{
 public:
  explicit GRReusableMazeQueue(std::vector<GRMazeQueueNode>& storage)
      : std::priority_queue<GRMazeQueueNode>(std::less<GRMazeQueueNode>{}, std::move(storage)), storage_(storage)
  {
  }
  ~GRReusableMazeQueue()
  {
    this->c.clear();
    storage_ = std::move(this->c);
  }
  GRReusableMazeQueue(const GRReusableMazeQueue&) = delete;
  GRReusableMazeQueue& operator=(const GRReusableMazeQueue&) = delete;

 private:
  std::vector<GRMazeQueueNode>& storage_;
};

// Cap the AP-guided reweighted maze search in integer DBU.
class GRMazeWireLimit
{
 public:
  GRMazeWireLimit(const std::vector<int32_t>& x_centers, const std::vector<int32_t>& y_centers, int64_t limit_dbu)
      : x_centers_(x_centers), y_centers_(y_centers), limit_dbu_(limit_dbu)
  {
  }

  void begin(const PlanarCoord& root)
  {
    const auto start = center(root);
    tree_ = pins_ = PlanarRect(start, start);
    wire_dbu_ = 0;
  }

  void begin(const PlanarCoord& root, const std::vector<PlanarCoord>& terminals)
  {
    begin(root);
    for (const auto& pin : terminals) {
      includePin(pin);
    }
  }

  void includePin(const PlanarCoord& pin) { include(pins_, center(pin)); }

  void addEdge(const PlanarCoord& from, const PlanarCoord& to)
  {
    const auto first = center(from);
    const auto second = center(to);
    wire_dbu_ += std::abs(int64_t(first.get_x()) - second.get_x()) + std::abs(int64_t(first.get_y()) - second.get_y());
    include(tree_, second);
  }

  bool exceeds() const
  {
    // Connected pins already lie inside the tree box, so only remaining pins can extend it.
    const int64_t remaining = extension(tree_.get_ll_x(), tree_.get_ur_x(), pins_.get_ll_x(), pins_.get_ur_x())
                              + extension(tree_.get_ll_y(), tree_.get_ur_y(), pins_.get_ll_y(), pins_.get_ur_y());
    return wire_dbu_ + remaining > limit_dbu_;
  }

  bool exceedsAfter(const std::vector<PlanarCoord>& branch)
  {
    for (size_t i = 1; i < branch.size(); ++i) {
      addEdge(branch[i - 1], branch[i]);
    }
    return exceeds();
  }

 private:
  PlanarCoord center(const PlanarCoord& point) const { return {x_centers_[point.get_x()], y_centers_[point.get_y()]}; }

  static void include(PlanarRect& box, const PlanarCoord& point)
  {
    box.set_ll(std::min(box.get_ll_x(), point.get_x()), std::min(box.get_ll_y(), point.get_y()));
    box.set_ur(std::max(box.get_ur_x(), point.get_x()), std::max(box.get_ur_y(), point.get_y()));
  }

  static int64_t extension(int32_t low, int32_t high, int32_t pin_low, int32_t pin_high)
  {
    return std::max<int64_t>(0, int64_t(low) - pin_low) + std::max<int64_t>(0, int64_t(pin_high) - high);
  }

  const std::vector<int32_t>& x_centers_;
  const std::vector<int32_t>& y_centers_;
  int64_t limit_dbu_;
  int64_t wire_dbu_ = 0;
  PlanarRect tree_;
  PlanarRect pins_;
};

template <class T>
class GRLayerTable
{
 public:
  GRLayerTable() = default;
  GRLayerTable(size_t nodes, size_t layers, T initial) { reset(nodes, layers, initial); }
  void reset(size_t nodes, size_t layers, T initial)
  {
    layers_ = layers;
    values_.assign(nodes * layers, initial);
  }
  T* operator[](size_t node) { return values_.data() + node * layers_; }
  const T* operator[](size_t node) const { return values_.data() + node * layers_; }

 private:
  size_t layers_ = 0;
  std::vector<T> values_;
};

class GRChildLayerTable
{
  template <class T>
  struct NodeView
  {
    T* values;
    size_t children;
    T* operator[](size_t layer) const { return values + layer * children; }
  };

 public:
  GRChildLayerTable() = default;
  template <class ChildCount>
  GRChildLayerTable(size_t nodes, size_t layers, ChildCount&& count)
  {
    reset(nodes, layers, count);
  }
  template <class ChildCount>
  void reset(size_t nodes, size_t layers, ChildCount&& count)
  {
    layers_ = layers;
    offsets_.resize(nodes + 1);
    offsets_[0] = 0;
    for (size_t node = 0; node < nodes; ++node) {
      offsets_[node + 1] = offsets_[node] + count(node);
    }
    values_.assign(offsets_.back() * layers, -1);
  }
  NodeView<int32_t> operator[](size_t node)
  {
    assert(offsets_[node + 1] > offsets_[node]);
    return {values_.data() + offsets_[node] * layers_, offsets_[node + 1] - offsets_[node]};
  }
  NodeView<const int32_t> operator[](size_t node) const
  {
    assert(offsets_[node + 1] > offsets_[node]);
    return {values_.data() + offsets_[node] * layers_, offsets_[node + 1] - offsets_[node]};
  }

 private:
  size_t layers_ = 0;
  std::vector<size_t> offsets_;
  std::vector<int32_t> values_;
};

using GRPatchBox = std::array<int, 4>;
using GRPatchPoint = std::array<int, 3>;
using GRPatchEdge = std::pair<GRPatchPoint, GRPatchPoint>;
inline GRPatchPoint patchPoint(const LayerCoord& p)
{
  return {p.get_x(), p.get_y(), p.get_layer_idx()};
}
inline LayerCoord patchCoord(const GRPatchPoint& p)
{
  return LayerCoord(p[0], p[1], p[2]);
}
inline GRPatchEdge patchEdge(GRPatchPoint a, GRPatchPoint b)
{
  return a < b ? GRPatchEdge{a, b} : GRPatchEdge{b, a};
}
inline bool patchInside(const GRPatchPoint& p, const std::vector<GRPatchBox>& boxes)
{
  for (const auto& b : boxes) {
    if (b[0] <= p[0] && p[0] <= b[2] && b[1] <= p[1] && p[1] <= b[3]) {
      return true;
    }
  }
  return false;
}
inline bool patchInside(const GRPatchEdge& e, const std::vector<GRPatchBox>& boxes)
{
  for (const auto& b : boxes) {
    if (b[0] <= e.first[0] && e.first[0] <= b[2] && b[1] <= e.first[1] && e.first[1] <= b[3] && b[0] <= e.second[0] && e.second[0] <= b[2]
        && b[1] <= e.second[1] && e.second[1] <= b[3]) {
      return true;
    }
  }
  return false;
}
inline std::vector<GRPatchEdge> patchEdges(const GRTree& tree)
{
  std::vector<GRPatchEdge> out;
  auto add = [&](GRPatchPoint a, const GRPatchPoint& b) {
    while (a != b) {
      auto n = a;
      for (int d = 0; d < 3; ++d) {
        if (a[d] != b[d]) {
          n[d] += (b[d] > a[d] ? 1 : -1);
          break;
        }
      }
      out.push_back(patchEdge(a, n));
      a = n;
    }
  };
  for (const auto& w : tree.wire_list) {
    add(patchPoint(w.first), patchPoint(w.second));
  }
  for (const auto& v : tree.via_list) {
    add({v.coord.get_x(), v.coord.get_y(), v.bottom_layer_idx}, {v.coord.get_x(), v.coord.get_y(), v.top_layer_idx});
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}
bool isSingleTree(const GRTree& tree);

inline GRTree patchTree(const std::vector<GRPatchEdge>& edges)
{
  GRTree tree;
  for (const auto& [a, b] : edges) {
    if (a[2] == b[2]) {
      tree.wire_list.push_back({patchCoord(a), patchCoord(b)});
    } else {
      tree.via_list.push_back({PlanarCoord(a[0], a[1]), std::min(a[2], b[2]), std::max(a[2], b[2])});
    }
  }
  return tree;
}
inline std::set<GRPatchPoint> patchBoundary(const std::vector<GRPatchEdge>& edges, const std::vector<GRPatchBox>& boxes)
{
  std::set<GRPatchPoint> inside;
  for (const auto& edge : edges) {
    if (patchInside(edge, boxes)) {
      inside.insert(edge.first);
      inside.insert(edge.second);
    }
  }
  std::set<GRPatchPoint> boundary;
  if (inside.empty()) {
    return boundary;
  }
  for (const auto& edge : edges) {
    const bool first = inside.contains(edge.first);
    const bool second = inside.contains(edge.second);
    if ((!first && !second) || patchInside(edge, boxes)) {
      continue;
    }
    if (first) {
      boundary.insert(edge.first);
    }
    if (second) {
      boundary.insert(edge.second);
    }
  }
  return boundary;
}

struct GRSpeculativeTarget
{
  const std::atomic<size_t>* first_winner = nullptr;
  size_t position = 0;

  bool superseded() const { return first_winner && position > first_winner->load(std::memory_order_relaxed); }
};

struct GRNeighborhoodSearch
{
  bool borrow_movable_capacity = true;
  const std::vector<GRPatchBox>* windows = nullptr;
  GRSpeculativeTarget target;
};

// Return no search window when the pin span exceeds the physical wire budget.
std::vector<GRPatchBox> grCapacityWireWindows(const std::vector<GRPin>& pins, const ScaleAxis& axis, int64_t max_wire_dbu);

namespace gr_detail {

inline constexpr size_t kEpochPageSize = 256;

// Allocate search pages on demand and reset their state at each connection's epoch.
template <class Page>
class EpochPages
{
 public:
  explicit EpochPages(size_t count) : pages_((count + kEpochPageSize - 1) / kEpochPageSize) {}
  void reserve(size_t count)
  {
    const size_t pages = (count + kEpochPageSize - 1) / kEpochPageSize;
    if (pages > pages_.size()) {
      pages_.resize(pages);
    }
  }
  void begin() { ++epoch_; }

  void trimPages(size_t retained = 256)
  {
    while (allocated_.size() > retained) {
      pages_[allocated_.back()].reset();
      allocated_.pop_back();
    }
  }

  Page* find(size_t id) const { return pages_[id / kEpochPageSize].get(); }

  Page& page(size_t id)
  {
    const size_t index = id / kEpochPageSize;
    auto& page = pages_[index];
    if (!page) {
      auto fresh = std::make_unique_for_overwrite<Page>();
      allocated_.push_back(index);
      page = std::move(fresh);
    }
    return *page;
  }

  Page& current(size_t id)
  {
    auto& entry = page(id);
    if (entry.epoch != epoch_) {
      entry.reset();
      entry.epoch = epoch_;
    }
    return entry;
  }

  static size_t offset(size_t id) { return id % kEpochPageSize; }

 private:
  std::vector<std::unique_ptr<Page>> pages_;
  std::vector<size_t> allocated_;
  uint64_t epoch_ = 0;
};

}

class CapacitySearchWorkspace
{
 public:
  CapacitySearchWorkspace();
  ~CapacitySearchWorkspace();

  struct Storage;

 private:
  friend bool buildCapacityTree(const GRNet&, const GRGridGraph&, const GRGridGraph&, const GRParams&, GRTree&, double, bool, double,
                                const GRNeighborhoodSearch*, const GRCapacityDemand*, bool*, CapacitySearchWorkspace*, std::span<const GRPin>);
  std::unique_ptr<Storage> storage;
};

// Search with this net ripped up and reference-grid limits, flagging the first query where borrowing changes the result.
bool buildCapacityTree(const GRNet& net, const GRGridGraph& current, const GRGridGraph& original, const GRParams& params, GRTree& result, double reserve = 0.0,
                       bool track_via_state = false, double pressure_weight = 0.0, const GRNeighborhoodSearch* neighborhood = nullptr,
                       const GRCapacityDemand* outside_demand = nullptr, bool* diverged_from_borrow = nullptr, CapacitySearchWorkspace* workspace = nullptr,
                       std::span<const GRPin> pins_override = {});

struct GRPatchComponent
{
  std::vector<GRPatchEdge> edges;
  std::vector<GRPin> pins;
  std::vector<GRPatchBox> windows;
};

struct GRLocalPatchPlan
{
  GRLocalPatchPlan(const GRNet& net, const std::vector<GRPatchBox>& windows) : GRLocalPatchPlan(net, net.get_tree(), windows) {}
  GRLocalPatchPlan(const GRNet& net, const GRTree& original_tree, const std::vector<GRPatchBox>& windows, std::span<const GRPin> pins_override = {});

  std::vector<GRPatchEdge> original;
  std::vector<GRPatchComponent> components;
};

bool buildLocalPatch(const GRLocalPatchPlan& plan, const GRNet& net, const GRGridGraph& without_net, const GRGridGraph& original, const GRParams& params,
                     const std::vector<GRPatchBox>& windows, GRTree& result, bool preserve_capacity, const GRSpeculativeTarget& target,
                     bool* diverged_from_borrow = nullptr, CapacitySearchWorkspace* workspace = nullptr);

}
