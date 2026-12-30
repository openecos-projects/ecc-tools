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
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "GRMaze.hpp"
#include "GRRefinementCore.hpp"

namespace irt {

void refineGR(GRGridGraph& grid, std::vector<GRNet>& nets, const GRParams& params, const GRMazeCostContext& cost_context, GRMazeWorkspace& maze);

// Inspect the heap in priority order without removing pending nets.
class GRPendingQueue
{
 public:
  using Entry = std::pair<double, uint32_t>;

  explicit GRPendingQueue(size_t nets) : positions_(nets, kMissing) {}
  bool empty() const { return heap_.empty(); }
  size_t size() const { return heap_.size(); }
  bool contains(size_t net) const { return positions_[net] != kMissing; }

  void clear()
  {
    for (const auto& entry : heap_) {
      positions_[entry.second] = kMissing;
    }
    heap_.clear();
  }

  void set(size_t net, double priority);
  void erase(size_t net);
  size_t pop();

  template <class Visitor>
  void visitOrdered(Visitor visit)
  {
    frontier_.clear();
    if (empty()) {
      return;
    }
    auto later = [&](uint32_t a, uint32_t b) { return heap_[a] > heap_[b]; };
    frontier_.push_back(0);
    while (!frontier_.empty()) {
      std::pop_heap(frontier_.begin(), frontier_.end(), later);
      const size_t slot = frontier_.back();
      frontier_.pop_back();
      if (!visit(heap_[slot].second)) {
        break;
      }
      for (size_t child = 2 * slot + 1; child < heap_.size() && child <= 2 * slot + 2; ++child) {
        frontier_.push_back(static_cast<uint32_t>(child));
        std::push_heap(frontier_.begin(), frontier_.end(), later);
      }
    }
  }

 private:
  static constexpr uint32_t kMissing = std::numeric_limits<uint32_t>::max();
  void repair(size_t slot);
  void swapSlots(size_t a, size_t b);

  std::vector<Entry> heap_;
  std::vector<uint32_t> positions_;
  std::vector<uint32_t> frontier_;
};

// Track every edge read by a search, including alternate corridors and via projections.
class GRSearchDependencies
{
 public:
  struct Tile
  {
    uint32_t index;
    uint64_t edges;
  };
  struct Witness
  {
    bool valid = false;
    mutable uint64_t snapshot = 0;
    std::vector<Tile> tiles;
    std::optional<int64_t> reopen_total;
  };

  GRSearchDependencies(size_t x, size_t y, int32_t layers, size_t nets) : GRSearchDependencies(x, y, 0, layers - 1, nets) {}

  GRSearchDependencies(size_t x, size_t y, int32_t bottom, int32_t top, size_t nets, bool cap_failures = true, size_t retained_tile_limit = 16000000)
      : tile_x_((x + 7) / 8),
        tile_y_((y + 7) / 8),
        bottom_(bottom),
        top_(top),
        cap_failures_(cap_failures),
        retained_tile_limit_(retained_tile_limit),
        tile_writes_(tileCount()),
        edge_writes_(tile_writes_.size() * 64),
        masks_(tile_writes_.size()),
        failed_(nets)
  {
  }

  explicit GRSearchDependencies(const GRSearchDependencies* source)
      : tile_x_(source->tile_x_), tile_y_(source->tile_y_), bottom_(source->bottom_), top_(source->top_), masks_(source->tile_writes_.size()), source_(source)
  {
  }

  void begin()
  {
    clearMasks();
    current_.tiles.clear();
    current_.valid = true;
    current_.snapshot = revisions().revision_;
    current_.reopen_total.reset();
  }

  void read(int x, int y, int layer)
  {
    const auto tile = tileIndex(x, y, layer);
    if (tile == kInvalidTile) {
      return;
    }
    readTile(tile, uint64_t{1} << grEdgeTileBitIndex(x, y));
  }

  void readLayers(int x, int y, std::span<const int32_t> layers)
  {
    if (x < 0 || y < 0 || size_t(x) / 8 >= tile_x_ || size_t(y) / 8 >= tile_y_) {
      return;
    }
    const size_t base = grEdgeTileIndex(tile_x_, tile_y_, x, y, 0);
    const size_t stride = tile_x_ * tile_y_;
    const uint64_t bit = uint64_t{1} << grEdgeTileBitIndex(x, y);
    for (int32_t layer : layers) {
      const int32_t active = grActiveLayer(layer, bottom_, top_);
      if (active >= 0) {
        readTile(static_cast<uint32_t>(base + active * stride), bit);
      }
    }
  }

  bool matchesLayerRange(int32_t bottom, int32_t top) const { return bottom_ == bottom && top_ == top; }

  void readActiveLayers(int x, int y, std::span<const int32_t> active_layers)
  {
    if (x < 0 || y < 0 || size_t(x) / 8 >= tile_x_ || size_t(y) / 8 >= tile_y_) {
      return;
    }
    const size_t base = grEdgeTileIndex(tile_x_, tile_y_, x, y, 0);
    const size_t stride = tile_x_ * tile_y_;
    const uint64_t bit = uint64_t{1} << grEdgeTileBitIndex(x, y);
    for (int32_t active : active_layers) {
      readTile(static_cast<uint32_t>(base + active * stride), bit);
    }
  }

  void changed(int x, int y, int layer)
  {
    const auto tile = tileIndex(x, y, layer);
    if (tile == kInvalidTile) {
      return;
    }
    ++revision_;
    tile_writes_[tile] = revision_;
    edge_writes_[size_t(tile) * 64 + grEdgeTileBitIndex(x, y)] = revision_;
  }

  void rejectedByTotalBudget(int64_t largest_feasible_total)
  {
    auto& total = current_.reopen_total;
    if (!total || largest_feasible_total > *total) {
      total = largest_feasible_total;
    }
  }

  // Move witness masks out of worker scratch so they can outlive the batch.
  Witness takeWitness()
  {
    for (auto& tile : current_.tiles) {
      tile.edges = masks_[tile.index];
      masks_[tile.index] = 0;
    }
    return std::exchange(current_, Witness{});
  }
  void rememberFailure(size_t net)
  {
    changedNet(net);
    auto witness = takeWitness();
    const size_t count = witness.tiles.size();
    if (!witness.valid || (cap_failures_ && (count > 2048 || count > retained_tile_limit_ - retained_tiles_))) {
      return;
    }
    retained_tiles_ += count;
    failed_[net] = std::move(witness);
  }

  void changedNet(size_t net) const
  {
    retained_tiles_ -= failed_[net].tiles.size();
    failed_[net] = {};
  }

  bool unchanged(const Witness& witness) const
  {
    if (!witness.valid) {
      return false;
    }
    const auto& live = revisions();
    if (witness.snapshot == live.revision_) {
      return true;
    }
    for (const Tile& tile : witness.tiles) {
      if (live.tile_writes_[tile.index] <= witness.snapshot) {
        continue;
      }
      for (uint64_t bits = tile.edges; bits; bits &= bits - 1) {
        if (live.edge_writes_[size_t(tile.index) * 64 + std::countr_zero(bits)] > witness.snapshot) {
          return false;
        }
      }
    }
    witness.snapshot = live.revision_;
    return true;
  }

  bool adopt(Witness witness)
  {
    begin();
    if (!unchanged(witness)) {
      current_.valid = false;
      return false;
    }
    // Merge acceptance reads into the witness only after rebasing it to a validated snapshot.
    current_.tiles = std::move(witness.tiles);
    current_.reopen_total = witness.reopen_total;
    for (const Tile& tile : current_.tiles) {
      masks_[tile.index] = tile.edges;
    }
    return true;
  }

  bool reusable(size_t net, int64_t total) const
  {
    auto& failure = failed_[net];
    if (!failure.valid) {
      return false;
    }
    if (!unchanged(failure)) {
      changedNet(net);
      return false;
    }
    return !failure.reopen_total || total > *failure.reopen_total;
  }

 private:
  static constexpr uint32_t kInvalidTile = std::numeric_limits<uint32_t>::max();

  size_t tileCount() const
  {
    const size_t layers = grActiveLayer(top_, bottom_, top_) + 1;
    if (layers && tile_x_ && tile_y_ > kInvalidTile / layers / tile_x_) {
      throw std::length_error("Too many GR search dependency tiles");
    }
    return tile_x_ * tile_y_ * layers;
  }

  uint32_t tileIndex(int x, int y, int layer) const
  {
    const auto active = grActiveLayer(layer, bottom_, top_);
    if (active < 0 || x < 0 || y < 0 || size_t(x) / 8 >= tile_x_ || size_t(y) / 8 >= tile_y_) {
      return kInvalidTile;
    }
    return static_cast<uint32_t>(grEdgeTileIndex(tile_x_, tile_y_, x, y, active));
  }

  void readTile(uint32_t tile, uint64_t bit)
  {
    auto& mask = masks_[tile];
    if (!mask) {
      current_.tiles.push_back({tile, 0});
    }
    mask |= bit;
  }

  const GRSearchDependencies& revisions() const { return source_ ? *source_ : *this; }
  void clearMasks()
  {
    for (const auto& tile : current_.tiles) {
      masks_[tile.index] = 0;
    }
  }
  size_t tile_x_;
  size_t tile_y_;
  int32_t bottom_;
  int32_t top_;
  bool cap_failures_ = true;
  size_t retained_tile_limit_ = 16000000;
  mutable size_t retained_tiles_ = 0;
  uint64_t revision_ = 0;
  std::vector<uint64_t> tile_writes_;
  std::vector<uint64_t> edge_writes_;
  std::vector<uint64_t> masks_;
  mutable std::vector<Witness> failed_;
  Witness current_;
  const GRSearchDependencies* source_ = nullptr;
};

// Workers read committed prices during a batch and the commit step refreshes them.
class GRSharedPlanarPrices
{
 public:
  GRSharedPlanarPrices(const GRGridGraph& grid, const GRParams& params, const GRGlobalRisk& risk, RoutingSearchWorkers* workers = nullptr);
  GRSharedPlanarPrices(const GRSharedPlanarPrices&) = delete;
  GRSharedPlanarPrices& operator=(const GRSharedPlanarPrices&) = delete;

  size_t size() const { return prices_.size(); }
  size_t key(const GRWireEdgeId& edge) const;
  double read(size_t key, int x, int y, bool horizontal, bool guided, GRSearchDependencies* dependencies) const;

  double read(size_t key, int x, int y, bool horizontal, bool guided, GRSearchDependencies& dependencies) const
  {
    return read(key, x, y, horizontal, guided, &dependencies);
  }

  void beforeRipup(const std::vector<GRWireEdgeId>& occupied);
  bool refresh(const std::vector<GRWireEdgeId>& changed);

 private:
  void update(size_t key);

  const GRGridGraph& grid_;
  const GRParams params_;
  GRAPSearchView background_ap_;
  const int32_t x_size_;
  const int32_t y_size_;
  std::array<std::vector<int32_t>, 2> layers_;
  std::array<std::vector<int32_t>, 2> active_layers_;
  std::vector<std::array<double, 2>> prices_;
  std::vector<std::pair<GRWireEdgeId, double>> before_ripup_;
  std::vector<size_t> dirty_;
};

// Cache prices for one net and snapshot, using private demand for edges in its footprint.
class GRPlanarPriceCache
{
 public:
  GRPlanarPriceCache() = default;
  explicit GRPlanarPriceCache(const GRSharedPlanarPrices& shared) : shared_(&shared), excluded_((shared.size() + 63) / 64) {}

  void bind(const GRSharedPlanarPrices& shared)
  {
    beginNet();
    shared_ = &shared;
    excluded_.resize((shared.size() + 63) / 64);
  }

  void beginNet()
  {
    for (size_t word : modified_words_) {
      excluded_[word] = 0;
    }
    modified_words_.clear();
    if (++epoch_ == 0) {
      for (auto& entry : slots_) {
        entry.epoch = 0;
      }
      epoch_ = 1;
    }
  }

  void exclude(size_t edge)
  {
    const size_t word = edge / 64;
    if (!excluded_[word]) {
      modified_words_.push_back(word);
    }
    excluded_[word] |= uint64_t{1} << (edge % 64);
  }

  const GRSharedPlanarPrices* sharedFor(size_t edge) const
  {
    if (shared_ && !(excluded_[edge / 64] & (uint64_t{1} << (edge % 64)))) {
      return shared_;
    }
    return nullptr;
  }

  template <class Compute>
  double lookup(size_t edge, bool guided, Compute compute)
  {
    auto& entry = slots_[(uint64_t(edge) * 0x9e3779b97f4a7c15ULL) >> 50];
    if (entry.epoch != epoch_ || entry.edge != edge) {
      entry.epoch = epoch_;
      entry.edge = edge;
      entry.values = {-1.0, -1.0};
    }
    auto& value = entry.values[guided];
    if (value < 0) {
      value = compute();
    }
    return value;
  }

 private:
  struct Entry
  {
    uint64_t epoch = 0;
    size_t edge = 0;
    std::array<double, 2> values{};
  };
  uint64_t epoch_ = 0;
  const GRSharedPlanarPrices* shared_ = nullptr;
  std::vector<uint64_t> excluded_;
  std::vector<size_t> modified_words_;
  // Recompute the price on a cache collision.
  std::array<Entry, 16384> slots_{};
};

class GRRefinementTermination
{
 public:
  using Pressure = std::array<double, 2>;  // Native and exempt AP pressure.
  explicit GRRefinementTermination(double tolerance) : tolerance_(tolerance) {}
  static double relativeGain(double before, double after) { return (before - after) / std::max(1.0, before); }
  std::string_view observe(const Pressure& before, const Pressure& after, double overflow, std::size_t accepted, double previous_overflow = -1.0)
  {
    if (accepted == 0) {
      return "converged";
    }
    const bool overflow_dropped = previous_overflow >= 0.0 && (previous_overflow - overflow > 1e-9);
    const bool overflow_improved
        = previous_overflow >= 0.0 ? (overflow_dropped && (overflow <= 1e-9 || relativeGain(previous_overflow, overflow) >= tolerance_)) : (overflow > 1e-9);
    if (tolerance_ == 0 || overflow_improved) {
      small_gain_sweeps_ = 0;
      return {};
    }
    const double total_before = before[0] + before[1];
    const double total_after = after[0] + after[1];
    bool small = relativeGain(total_before, total_after) < tolerance_;
    for (size_t i = 0; i < before.size(); ++i) {
      if (before[i] >= tolerance_ * total_before) {
        small = small && relativeGain(before[i], after[i]) < tolerance_;
      }
    }
    small_gain_sweeps_ = small ? small_gain_sweeps_ + 1 : 0;
    return small_gain_sweeps_ >= 2 ? "relative_stagnation" : std::string_view{};
  }

 private:
  double tolerance_;
  std::size_t small_gain_sweeps_ = 0;
};

class GRMegaSweepStagnation
{
 public:
  GRMegaSweepStagnation(double pressure, double overflow) : sweep_start_pressure_(pressure), chunk_pressure_(pressure), chunk_overflow_(overflow) {}

  bool observe(size_t prev_progress, size_t progress, double pressure, double overflow)
  {
    const size_t step = progress - prev_progress;
    const double ovf_drop = (chunk_overflow_ - overflow) / double(step);
    const double press_drop = (chunk_pressure_ - pressure) / double(step);
    chunk_pressure_ = pressure;
    chunk_overflow_ = overflow;
    if (progress < 10) {
      return false;
    }
    if (ovf_drop < 1.0 && press_drop < std::max(1.0, sweep_start_pressure_) * 0.0005) {
      ++stagnant_chunks_;
    } else {
      stagnant_chunks_ = 0;
    }
    return stagnant_chunks_ >= 5;
  }

 private:
  double sweep_start_pressure_;
  double chunk_pressure_;
  double chunk_overflow_;
  size_t stagnant_chunks_ = 0;
};

enum class GRRefinementPhase
{
  Live,
  Exact,
  Owners,
  Review
};

struct GRRefinementProgress
{
  double pressure;
  double overflow;
  int64_t wire;

  bool diminishingSince(const GRRefinementProgress& previous, const GRRefinementProgress& entry) const
  {
    auto small
        = [](double start, double last, double current) { return std::abs(last - current) <= 0.10 * std::max(0.0, start - current) + GRParams::kEpsilon; };
    const int64_t wire_gain = std::max<int64_t>(0, entry.wire - wire);
    const int64_t wire_change = std::abs(previous.wire - wire);
    const int64_t wire_tol = std::max<int64_t>(wire_gain / 10, entry.wire / 10000);
    return small(entry.pressure, previous.pressure, pressure) && small(entry.overflow, previous.overflow, overflow) && wire_change <= wire_tol;
  }
};

inline bool grLowComponentGain(const GRRiskCost& before, const GRRiskCost& after, double tolerance)
{
  const double total_before = before.total();
  if (GRRefinementTermination::relativeGain(total_before, after.total()) >= tolerance) {
    return false;
  }
  const bool native_small = before.native < tolerance * total_before || GRRefinementTermination::relativeGain(before.native, after.native) < tolerance;
  const bool ap_small = before.ap < tolerance * total_before || GRRefinementTermination::relativeGain(before.ap, after.ap) < tolerance;
  return native_small && ap_small;
}

// Estimate local sweep work from full-sweep reads and a one-GCell detour around each overloaded edge.
class GRRefinementScope
{
 public:
  void beginFull(size_t nets) { work_.assign(nets, 0); }

  void record(size_t net, const GRSearchDependencies::Witness& reads)
  {
    size_t edges = 1;
    for (const auto& tile : reads.tiles) {
      edges += std::popcount(tile.edges);
    }
    work_[net] += edges;
  }

  bool select(const GRGridGraph& grid, const GRGlobalRisk& risk, size_t workers)
  {
    const int nx = grid.getXSize();
    const int ny = grid.getYSize();
    owners_.assign(work_.size(), 0);
    std::vector<bool> nearby(work_.size());
    std::vector<bool> visited(size_t(nx) * ny * grActiveLayerCount(grid));
    size_t owners = 0;
    for (int z = grid.getBottomLayerIdx(); z <= grid.getTopLayerIdx(); ++z) {
      const auto& map = grid.getEdgeMap(z);
      for (int x = 0; x < map.get_x_size(); ++x) {
        for (int y = 0; y < map.get_y_size(); ++y) {
          const double excess = map[x][y].getOverflow();
          if (excess <= 0) {
            continue;
          }
          const GRWireEdgeId edge{x, y, z};
          for (size_t net : risk.owners(edge)) {
            const auto& regular = risk.get(net).regular;
            auto it = regular.find(edge);
            if (it != regular.end() && it->second > 0) {
              owners_[net] = 1;
            }
          }
          const bool horizontal = grid.isHorizontalLayer(z);
          const int lx = std::max(0, x - 1);
          const int ly = std::max(0, y - 1);
          const int hx = std::min(nx - 1, x + int(horizontal) + 1);
          const int hy = std::min(ny - 1, y + int(!horizontal) + 1);
          for (int layer = grid.getBottomLayerIdx(); layer <= grid.getTopLayerIdx(); ++layer) {
            const bool h = grid.isHorizontalLayer(layer);
            for (int xx = lx; xx <= hx - int(h); ++xx) {
              for (int yy = ly; yy <= hy - int(!h); ++yy) {
                const size_t key = grEdgeIndex(grid, {xx, yy, layer});
                if (visited[key]) {
                  continue;
                }
                visited[key] = true;
                for (size_t net : risk.owners({xx, yy, layer})) {
                  nearby[net] = true;
                }
              }
            }
          }
        }
      }
    }
    double sum = 0;
    double tail = 0;
    double local_sum = 0;
    double local_tail = 0;
    for (size_t i = 0; i < work_.size(); ++i) {
      const double work = work_[i];
      sum += work;
      tail = std::max(tail, work);
      if (owners_[i]) {
        ++owners;
      }
      if (nearby[i]) {
        local_sum += work;
        local_tail = std::max(local_tail, work);
      }
    }
    const double full = sum / workers + tail;
    const double local = local_sum / workers + local_tail;
    return owners > 0 && 2 * local < full;
  }

  bool ownsOverflow(size_t net) const { return owners_[net] != 0; }

 private:
  std::vector<size_t> work_;
  std::vector<unsigned char> owners_;
};

class GRFastRefinement
{
 public:
  bool live() const { return phase_ == GRRefinementPhase::Live; }
  bool local() const { return phase_ == GRRefinementPhase::Owners; }
  bool visits(size_t net) const { return !local() || scope_.ownsOverflow(net); }

  void begin(const GRRefinementProgress& before, size_t nets)
  {
    sampling_ = phase_ == GRRefinementPhase::Exact && before.overflow > GRParams::kEpsilon;
    if (sampling_) {
      scope_.beginFull(nets);
    }
  }

  void record(size_t net, const GRSearchDependencies::Witness& witness)
  {
    if (sampling_) {
      scope_.record(net, witness);
    }
  }

  std::string_view finish(const GRRefinementProgress& entry, const GRRefinementProgress& before, const GRRefinementProgress& now,
                          const GRRefinementProgress& previous_full, const GRRiskCost& pressure_before, const GRRiskCost& pressure_after, double tolerance,
                          GRRefinementTermination& termination, std::string_view ordinary_stop, const GRGridGraph& grid, const GRGlobalRisk& risk,
                          size_t workers)
  {
    if (live()) {
      if (!ordinary_stop.empty() || grLowComponentGain(pressure_before, pressure_after, tolerance)) {
        // When overflow is clear, weak progress triggers a fresh global review that can reopen full sweeps.
        const bool clear_and_weak = now.overflow <= GRParams::kEpsilon && now.diminishingSince(previous_full, entry);
        phase_ = clear_and_weak ? GRRefinementPhase::Review : GRRefinementPhase::Exact;
        // Preserve a single stagnant live sweep in termination so one exact verification sweep
        // suffices when the design has already plateaued; an improving exact sweep resets it.
        if (!ordinary_stop.empty()) {
          termination = GRRefinementTermination(tolerance);
        }
      }
      return {};
    }
    if (local()) {
      const bool progress = now.overflow < before.overflow - GRParams::kEpsilon;
      if (!progress || now.overflow <= GRParams::kEpsilon || !scope_.select(grid, risk, workers)) {
        phase_ = GRRefinementPhase::Review;
      }
      return {};
    }
    if (!ordinary_stop.empty()) {
      return ordinary_stop;
    }
    const bool weak = now.diminishingSince(previous_full, entry);
    if (phase_ == GRRefinementPhase::Review) {
      if (weak) {
        return "reviewed_diminishing_returns";
      }
      phase_ = GRRefinementPhase::Exact;
    } else if (weak) {
      const bool use_owners = sampling_ && now.overflow > GRParams::kEpsilon && scope_.select(grid, risk, workers);
      phase_ = use_owners ? GRRefinementPhase::Owners : GRRefinementPhase::Review;
    }
    return {};
  }

 private:
  GRRefinementPhase phase_ = GRRefinementPhase::Live;
  bool sampling_ = false;
  GRRefinementScope scope_;
};

struct GRWorstWireLimits
{
  int64_t tail_excess = 0;
  int64_t longest_wire = 0;
};

// Rank by committed geometry and keep both length limits fixed throughout a transaction.
class GRWorstWireRanking
{
 public:
  GRWorstWireRanking(std::vector<int64_t>& wire, const std::vector<int64_t>& reference, size_t protected_tail, RoutingSearchWorkers* workers = nullptr);

  const GRWorstWireLimits& limits() const { return limits_; }

  std::vector<size_t> nextBatch(const std::vector<size_t>& pins, const std::vector<uint8_t>& tried, int64_t multipin_minimum, int64_t two_pin_minimum,
                                size_t max_count) const;
  void commit(const std::map<size_t, int64_t>& lengths);

 private:
  struct RankLess
  {
    const std::vector<int64_t>& wire;
    const std::vector<int64_t>& reference;
    bool operator()(size_t a, size_t b) const;
  };

  template <class Visit>
  void visitRanked(int64_t minimum, Visit&& visit) const
  {
    for (size_t i : order_) {
      if (wire_[i] - reference_[i] < minimum || !visit(i)) {
        return;
      }
    }
    if (minimum <= 0) {
      std::vector<size_t> rest;
      for (size_t i = 0; i < wire_.size(); ++i) {
        const auto excess = wire_[i] - reference_[i];
        if (excess <= 0 && excess >= minimum) {
          rest.push_back(i);
        }
      }
      std::sort(rest.begin(), rest.end(), order_.key_comp());
      for (size_t i : rest) {
        if (!visit(i)) {
          return;
        }
      }
    }
  }

  void updateLimits();

  std::vector<int64_t>& wire_;
  const std::vector<int64_t>& reference_;
  size_t protected_tail_;
  std::set<size_t, RankLess> order_;
  std::map<int64_t, int64_t> wire_counts_;
  std::map<int64_t, int64_t> excess_counts_;
  GRWorstWireLimits limits_;
};

struct GRWorstWireEvaluation
{
  bool allowed = false;
  int64_t net_gain = 0;
  double growth_penalty_before = 0;
  double growth_penalty_after = 0;
  double score() const { return double(net_gain) - (growth_penalty_after - growth_penalty_before); }
};

// Use stage-entry wirelength with a routing-pitch floor so growth penalties accumulate across edits.
inline double grWorstGrowthPenalty(int64_t wire, int64_t entry_wire, int64_t length_floor)
{
  const double growth = double(std::max(int64_t(0), wire - entry_wire));
  return growth * growth / double(std::max(entry_wire, length_floor));
}

GRWorstWireEvaluation evaluateWorstWireChange(size_t primary, const std::vector<int64_t>& before, const std::vector<int64_t>& reference,
                                              const std::map<size_t, int64_t>& changed, const GRWorstWireLimits& limits, const std::vector<int64_t>& entry_wire,
                                              int64_t length_floor);

enum class GRWorstPressureKind
{
  kCombined,
  kNative,
  kAP,
  kOverflow
};
struct GRReliefUsage
{
  double native = 0;
  double ap = 0;
};
struct GRReliefEdge
{
  double capacity = 0;
  double native = 0;
  double ap = 0;
  std::vector<std::pair<size_t, GRReliefUsage>> owners;
};
struct GRReliefConstraint
{
  GRWorstPressureKind kind;
  double limit = 0;
  std::vector<size_t> edges;
};
struct GRReliefPlan
{
  std::vector<size_t> owners;
  std::vector<std::vector<size_t>> affected_edges;
};

inline double grReliefPressure(double capacity, double native, double ap, GRWorstPressureKind kind)
{
  if (kind == GRWorstPressureKind::kOverflow) {
    return std::max(0.0, native - capacity);
  }
  const double native_pressure = kind == GRWorstPressureKind::kAP ? 0 : grGlobalPressure(capacity, native);
  const double ap_pressure = kind == GRWorstPressureKind::kNative ? 0 : grAPPressure(capacity, native, ap);
  return native_pressure + ap_pressure;
}

inline double grReliefPressure(const GRReliefEdge& edge, GRWorstPressureKind kind)
{
  return grReliefPressure(edge.capacity, edge.native, edge.ap, kind);
}

// Score with pending neighbors' committed occupancy and the candidate net ripped up.
inline GRReliefEdge grReliefCompletedEdge(double capacity, GRReliefUsage live, GRReliefUsage current, GRReliefUsage pending_delta, GRReliefUsage candidate)
{
  return {capacity,
          std::max(0.0, live.native - current.native + pending_delta.native + candidate.native),
          std::max(0.0, live.ap - current.ap + pending_delta.ap + candidate.ap),
          {}};
}

// Select owners with the shadow ledger and validate the rebuilt routes before committing.
GRReliefPlan grPlanRelief(std::vector<GRReliefEdge> edges, const std::vector<GRReliefConstraint>& constraints, double epsilon,
                          size_t max_owners = std::numeric_limits<size_t>::max());

}
