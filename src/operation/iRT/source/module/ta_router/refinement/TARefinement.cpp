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
#include "TARefinement.hpp"

#include <cmath>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "RoutingLayer.hpp"
#include "TARouter.hpp"

namespace irt {

namespace {
constexpr double kCostEps = 1e-5;
constexpr int kNoOwner = std::numeric_limits<int>::min();

constexpr double desiredTrackWeight(bool from_pin)
{
  return from_pin ? 0.25 : 0.1;
}

template <typename Index>
class DisjointSets
{
 public:
  DisjointSets() = default;
  explicit DisjointSets(size_t size) { reset(size); }

  void reset(size_t size)
  {
    parents_.resize(size);
    std::iota(parents_.begin(), parents_.end(), Index{0});
  }

  Index root(Index node)
  {
    while (parents_[node] != node) {
      parents_[node] = parents_[parents_[node]];
      node = parents_[node];
    }
    return node;
  }

  void link(Index first, Index second) { parents_[root(first)] = root(second); }

 private:
  std::vector<Index> parents_;
};

void clusterTouchingRects(const std::vector<TAConflictRect>& rects, DisjointSets<size_t>& sets)
{
  sets.reset(rects.size());
  for (size_t i = 0; i < rects.size(); ++i) {
    const auto& a = rects[i];
    for (size_t j = i + 1; j < rects.size() && rects[j][0] <= a[2]; ++j) {
      const auto& b = rects[j];
      if (a[1] <= b[3] && b[1] <= a[3]) {
        sets.link(i, j);
      }
    }
  }
}

int costDenominator(bool routing, int layer)
{
  auto& db = RTDM.getDatabase();
  int width = 0;
  int gap = 0;
  if (routing) {
    auto& metal = db.get_routing_layer_list()[layer];
    width = metal.get_min_width();
    gap = metal.getPRLSpacing(width);
  } else {
    gap = db.get_cut_layer_list()[layer].get_curr_spacing();
    for (auto& masters : db.get_layer_via_master_list()) {
      if (masters.empty() || masters.front().get_cut_layer_idx() != layer) {
        continue;
      }
      for (const auto& cut : masters.front().get_cut_shape_list()) {
        if (width == 0 || cut.getWidth() < width) {
          width = cut.getWidth();
        }
      }
    }
  }
  return std::max(1, width + gap);
}

template <typename Edge>
void appendEdgePlanShapes(const Edge& e, const PlanarCoord& a, const PlanarCoord& b, int track, std::vector<TAPlanShape>& shapes)
{
  auto& db = RTDM.getDatabase();
  auto& layers = db.get_routing_layer_list();
  auto& masters = db.get_layer_via_master_list();
  if (e.is_via) {
    auto& via = masters[e.layer_idx].front();
    for (const auto* enc : {&via.get_below_enclosure(), &via.get_above_enclosure()}) {
      shapes.push_back({true, enc->get_layer_idx(), RTUTIL.getOffsetRect(*enc, a)});
    }
    for (const auto& cut : via.get_cut_shape_list()) {
      shapes.push_back({false, via.get_cut_layer_idx(), RTUTIL.getOffsetRect(cut, a)});
    }
  } else {
    int half = layers[e.layer_idx].get_min_width() / 2;

    auto rect = layers[e.layer_idx].isPreferH() ? PlanarRect(std::min(a.get_x(), b.get_x()), track - half, std::max(a.get_x(), b.get_x()), track + half)
                                                : PlanarRect(track - half, std::min(a.get_y(), b.get_y()), track + half, std::max(a.get_y(), b.get_y()));
    if (rect.getXSpan() > 0 && rect.getYSpan() > 0) {
      shapes.push_back({true, e.layer_idx, rect});
    }
  }
}

template <typename Net, typename Edge>
void appendEdgePlanShapes(const Net& net, const Edge& edge, std::vector<TAPlanShape>& shapes)
{
  appendEdgePlanShapes(edge, net.node_list[edge.first_node_idx].real_coord.get_planar_coord(),
                       net.node_list[edge.second_node_idx].real_coord.get_planar_coord(), edge.track_coord, shapes);
}

TAConflictRect rectKey(const PlanarRect& r)
{
  return {r.get_ll_x(), r.get_ll_y(), r.get_ur_x(), r.get_ur_y()};
}

PlanarRect shapeBounds(std::span<const TAPlanShape> shapes)
{
  PlanarRect bounds(INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN);
  for (const auto& shape : shapes) {
    const auto& rect = shape.rect;
    bounds.set_ll(std::min(bounds.get_ll_x(), rect.get_ll_x()), std::min(bounds.get_ll_y(), rect.get_ll_y()));
    bounds.set_ur(std::max(bounds.get_ur_x(), rect.get_ur_x()), std::max(bounds.get_ur_y(), rect.get_ur_y()));
  }
  return bounds;
}

struct TAOverlayBounds
{
  int64_t x0 = INT64_MAX;
  int64_t y0 = INT64_MAX;
  int64_t x1 = INT64_MIN;
  int64_t y1 = INT64_MIN;

  bool overlaps(const PlanarRect& rect) const { return rect.get_ll_x() < x1 && rect.get_ur_x() > x0 && rect.get_ll_y() < y1 && rect.get_ur_y() > y0; }
};

using TAOverlayLayers = TASmallMap<std::pair<bool, int>, TAOverlayBounds>;

struct TACostOverlay
{
  int net;
  const TAPlanIndex& replacement;
  const TAOverlayLayers& layers;
};

// Visit a shape only at the first shared bin and index very large shapes in an R-tree.
class TALocalNeighborhood
{
  struct Span
  {
    int x0;
    int y0;
    int x1;
    int y1;
  };
  enum class BinLevel : uint8_t
  {
    kFine,
    kCoarse,
    kLarge
  };
  struct Item
  {
    PlanarRect rect;
    int owner;
    uint32_t shape;
    int spacing;
    Span bins;
    BinLevel level = BinLevel::kFine;
  };
  struct Grid
  {
    int nx = 1;
    int ny = 1;
    int shift = 0;

    Grid coarsen(int bits) const { return {((nx - 1) >> bits) + 1, ((ny - 1) >> bits) + 1, shift + bits}; }
    size_t size() const { return size_t(nx) * ny; }

    Span span(const PlanarRect& a, int x, int y, int64_t halo = 0) const
    {
      auto idx = [&](int64_t v, int origin, int size) { return int(std::clamp<int64_t>((v - origin) >> shift, 0, size - 1)); };
      return {idx(a.get_ll_x() - halo, x, nx), idx(a.get_ll_y() - halo, y, ny), idx(a.get_ur_x() + halo, x, nx), idx(a.get_ur_y() + halo, y, ny)};
    }

    template <class Visitor>
    bool visit(Span s, Visitor&& fn) const
    {
      for (int y = s.y0; y <= s.y1; ++y) {
        for (int x = s.x0; x <= s.x1; ++x) {
          if (!fn(size_t(y) * nx + x, x, y)) {
            return false;
          }
        }
      }
      return true;
    }
  };
  static constexpr size_t max_cached_large_changes = 16;

  struct Layer
  {
    using Value = std::pair<BGRectInt, uint32_t>;
    using Tree = bgi::rtree<Value, bgi::quadratic<16>>;
    Tree fixed_large;
    Tree movable_large;
    Grid fine_grid;
    Grid coarse_grid;
    std::vector<size_t> fixed_bin_offsets;
    std::vector<uint32_t> fixed_bin_ids;
    std::vector<std::vector<uint32_t>> movable_bins;
    std::vector<std::vector<uint32_t>> coarse_bins;
    std::vector<uint64_t> fine_revisions;
    std::vector<uint64_t> coarse_revisions;
    std::vector<uint64_t> wave_revisions;
    size_t coarse_count = 0;
    uint64_t coarse_revision_generation = 0;
    struct LargeChange
    {
      uint64_t generation;
      PlanarRect rect;
    };
    std::array<LargeChange, max_cached_large_changes> large_changes{};
    uint64_t large_change_count = 0;
    uint64_t discarded_large_generation = 0;
    std::vector<LargeChange> wave_large_changes;
    uint64_t generation = 0;
    bool initialized = false;
    std::vector<Item> items;
    std::vector<uint32_t> unused;
    int denominator = 1;
    int min_width = 0;
    int min_width_spacing = 0;
    int cut_spacing = 0;
    int x = 0;
    int y = 0;
    int max_spacing = 0;
    int max_movable_spacing = 0;

    void init(const PlanarRect& die, size_t count, int spacing_limit, int pitch)
    {
      x = die.get_ll_x();
      y = die.get_ll_y();
      max_spacing = spacing_limit;
      const int64_t w = int64_t(die.get_ur_x()) - x + 1;
      const int64_t h = int64_t(die.get_ur_y()) - y + 1;
      const double target = std::max(double(std::max(1, pitch)) * 3, std::sqrt(double(w) * h / std::max<size_t>(1, count / 3)));
      int shift = 0;
      while (shift < 30 && (int64_t(1) << shift) < target) {
        ++shift;
      }
      // Keep validation bins fixed so proposal retries and commits remain deterministic.
      fine_grid = {int((w - 1) >> shift) + 1, int((h - 1) >> shift) + 1, shift};
      coarse_grid = fine_grid.coarsen(3);
      movable_bins.resize(fine_grid.size());
      coarse_bins.resize(coarse_grid.size());
      fine_revisions.resize(fine_grid.size());
      coarse_revisions.resize(coarse_grid.size());
      wave_revisions.resize(fine_grid.size());
    }
    static bool overflow(Span a) { return int64_t(a.x1 - a.x0 + 1) * (a.y1 - a.y0 + 1) > 64; }

    void placeMovable(Item& item) const
    {
      item.bins = fine_grid.span(item.rect, x, y);
      item.level = BinLevel::kFine;
      if (overflow(item.bins)) {
        item.bins = coarse_grid.span(item.rect, x, y);
        item.level = overflow(item.bins) ? BinLevel::kLarge : BinLevel::kCoarse;
      }
    }

    void buildFixed()
    {
      if (items.empty()) {
        return;
      }
      std::vector<Value> large;
      fixed_bin_offsets.resize(fine_grid.size() + 1);
      for (uint32_t id = 0; id < items.size(); ++id) {
        const auto& e = items[id];
        if (overflow(e.bins)) {
          large.emplace_back(RTUTIL.convertToBGRectInt(e.rect), id);
        } else {
          fine_grid.visit(e.bins, [&](size_t cell, int, int) {
            ++fixed_bin_offsets[cell + 1];
            return true;
          });
        }
      }
      std::partial_sum(fixed_bin_offsets.begin(), fixed_bin_offsets.end(), fixed_bin_offsets.begin());
      fixed_bin_ids.resize(fixed_bin_offsets.back());
      auto cursor = fixed_bin_offsets;
      for (uint32_t id = 0; id < items.size(); ++id) {
        if (!overflow(items[id].bins)) {
          fine_grid.visit(items[id].bins, [&](size_t cell, int, int) {
            fixed_bin_ids[cursor[cell]++] = id;
            return true;
          });
        }
      }
      fixed_large = Tree(large.begin(), large.end());
    }

    static bool intersects(const PlanarRect& rect, const PlanarRect& other, int64_t reach = 0)
    {
      return int64_t(rect.get_ll_x()) - reach <= other.get_ur_x() && int64_t(rect.get_ur_x()) + reach >= other.get_ll_x()
             && int64_t(rect.get_ll_y()) - reach <= other.get_ur_y() && int64_t(rect.get_ur_y()) + reach >= other.get_ll_y();
    }
    bool cacheHasLargeChangeSince(uint64_t since, const PlanarRect& rect) const
    {
      if (since < discarded_large_generation) {
        return true;
      }
      for (size_t offset = 0; offset < std::min<uint64_t>(large_change_count, large_changes.size()); ++offset) {
        const auto& change = large_changes[(large_change_count - 1 - offset) % large_changes.size()];
        if (change.generation <= since) {
          break;
        }
        if (intersects(rect, change.rect)) {
          return true;
        }
      }
      return false;
    }
    void index(uint32_t id, bool add)
    {
      const auto& e = items[id];
      ++generation;
      if (initialized && e.level != BinLevel::kFine) {
        wave_large_changes.push_back({generation, e.rect});
      }
      if (e.level == BinLevel::kLarge) {
        if (initialized) {
          auto& slot = large_changes[large_change_count++ % large_changes.size()];
          discarded_large_generation = slot.generation;
          slot = {generation, e.rect};
        }
        Value value{RTUTIL.convertToBGRectInt(e.rect), id};
        if (add) {
          movable_large.insert(value);
        } else {
          movable_large.remove(value);
        }
        return;
      }
      const bool coarse = e.level == BinLevel::kCoarse;
      if (coarse) {
        if (add) {
          ++coarse_count;
        } else {
          --coarse_count;
        }
        coarse_revision_generation = generation;
      }
      const auto& grid = coarse ? coarse_grid : fine_grid;
      auto& bins = coarse ? coarse_bins : movable_bins;
      auto& revisions = coarse ? coarse_revisions : fine_revisions;
      grid.visit(e.bins, [&](size_t cell, int, int) {
        revisions[cell] = generation;
        if (initialized && !coarse) {
          wave_revisions[cell] = generation;
        }
        auto& bucket = bins[cell];
        if (add) {
          bucket.push_back(id);
        } else {
          auto it = std::find(bucket.begin(), bucket.end(), id);
          if (it == bucket.end()) {
            throw std::logic_error("missing TA geometry entry");
          }
          *it = bucket.back();
          bucket.pop_back();
        }
        return true;
      });
    }
    uint32_t add(int owner, uint32_t shape, const PlanarRect& r, int gap)
    {
      uint32_t id;
      const bool fixed = shape == UINT32_MAX;
      Item item{r, owner, shape, gap, {}};
      if (fixed) {
        item.bins = fine_grid.span(r, x, y);
      } else {
        placeMovable(item);
      }
      if (unused.empty()) {
        if (items.size() == UINT32_MAX) {
          throw std::length_error("too many TA geometry entries on a layer");
        }
        id = static_cast<uint32_t>(items.size());
        items.push_back(item);
      } else {
        id = unused.back();
        unused.pop_back();
        items[id] = item;
      }
      if (!fixed) {
        index(id, true);
      }
      return id;
    }

    template <class Visitor>
    bool visit(const PlanarRect& range, Span fine, Span coarse, Visitor&& fn) const
    {
      auto first_common = [](Span query, Span item, int x, int y) { return (x == query.x0 || x == item.x0) && (y == query.y0 || y == item.y0); };
      if (!fine_grid.visit(fine, [&](size_t cell, int x, int y) {
            if (!fixed_bin_offsets.empty()) {
              for (size_t i = fixed_bin_offsets[cell]; i < fixed_bin_offsets[cell + 1]; ++i) {
                const auto& e = items[fixed_bin_ids[i]];
                if (first_common(fine, e.bins, x, y) && !fn(e)) {
                  return false;
                }
              }
            }
            for (uint32_t id : movable_bins[cell]) {
              if (first_common(fine, items[id].bins, x, y) && !fn(items[id])) {
                return false;
              }
            }
            return true;
          })) {
        return false;
      }
      if (coarse_count != 0 && !coarse_grid.visit(coarse, [&](size_t cell, int x, int y) {
            for (uint32_t id : coarse_bins[cell]) {
              if (first_common(coarse, items[id].bins, x, y) && intersects(range, items[id].rect) && !fn(items[id])) {
                return false;
              }
            }
            return true;
          })) {
        return false;
      }
      auto visit_large = [&](const Tree& tree) {
        if (!tree.empty()) {
          for (auto it = tree.qbegin(bgi::intersects(RTUTIL.convertToBGRectInt(range))); it != tree.qend(); ++it) {
            if (!fn(items[it->second])) {
              return false;
            }
          }
        }
        return true;
      };
      return visit_large(fixed_large) && visit_large(movable_large);
    }
  };
  std::array<std::vector<Layer>, 2> layers_;
  std::array<std::vector<bool>, 2> active_layers_;
  std::vector<std::vector<uint32_t>> handles_;
  std::vector<std::vector<TAPlanShape>>& plans_;
  size_t max_owner_shapes_ = 0;
  // Update geometry only after the batch's readers finish.
  static constexpr unsigned cache_slot_bits = 13;
  static constexpr size_t max_cached_neighbors = 24;
  static constexpr size_t max_cached_tiles = 16;
  inline static std::atomic<uint64_t> next_instance_{0};
  const uint64_t instance_ = ++next_instance_;
  struct NeighborSlot
  {
    uint64_t instance = 0;
    uint64_t revision = 0;
    uint64_t checked_generation = 0;
    Span fine_footprint;
    Span coarse_footprint;
    PlanarRect rect;
    PlanarRect range;
    int layer = -1;
    bool routing = false;
    unsigned count = 0;
    std::array<uint32_t, max_cached_neighbors> entries;
  };
  static auto& localSlots()
  {
    static thread_local std::array<NeighborSlot, size_t{1} << cache_slot_bits> slots;
    return slots;
  }
  static bool active(const TAPlanShape& shape) { return shape.rect.getXSpan() > 0 && shape.rect.getYSpan() > 0; }
  uint32_t addMovable(int owner, size_t index, const TAPlanShape& shape)
  {
    if (!active(shape)) {
      return UINT32_MAX;
    }
    if (index >= UINT32_MAX) {
      throw std::length_error("too many shapes for a TA net");
    }
    return layers_[shape.routing][shape.layer].add(owner, static_cast<uint32_t>(index), shape.rect, fastShapeSpacing(shape.routing, shape.layer, shape.rect));
  }
  void eraseMovable(const TAPlanShape& shape, uint32_t id)
  {
    if (id == UINT32_MAX) {
      return;
    }
    auto& layer = layers_[shape.routing][shape.layer];
    layer.index(id, false);
    layer.unused.push_back(id);
  }

 public:
  TALocalNeighborhood(std::vector<std::vector<TAPlanShape>>& plans, const std::vector<int32_t>& pos_by_net_idx, std::vector<bool> routing_layers,
                      RoutingSearchWorkers& workers)
      : plans_(plans)
  {
    auto& db = RTDM.getDatabase();
    auto& metals = db.get_routing_layer_list();
    auto& cuts = db.get_cut_layer_list();
    layers_[1].resize(metals.size());
    layers_[0].resize(cuts.size());
    active_layers_[1] = std::move(routing_layers);
    active_layers_[0].resize(cuts.size(), false);
    struct ShapeRef
    {
      int32_t owner;
      uint32_t index;
    };
    std::array<std::vector<std::vector<ShapeRef>>, 2> by_layer;
    for (int k : {0, 1}) {
      by_layer[k].resize(layers_[k].size());
    }

    for (const auto& shapes : plans) {
      max_owner_shapes_ = std::max(max_owner_shapes_, shapes.size());
    }
    handles_.resize(plans.size());
    constexpr size_t kHandleBlock = 256;
    runDynamicWorkers(workers, (plans.size() + kHandleBlock - 1) / kHandleBlock, [&](size_t block) {
      const size_t end = std::min(plans.size(), (block + 1) * kHandleBlock);
      for (size_t pos = block * kHandleBlock; pos < end; ++pos) {
        handles_[pos].resize(plans[pos].size());
      }
    });

    // Keep shapes in net and shape order within each layer, with disjoint handle writes across workers.
    for (size_t owner = 0; owner < pos_by_net_idx.size(); ++owner) {
      const int32_t pos = pos_by_net_idx[owner];
      if (pos < 0) {
        continue;
      }
      const auto& shapes = plans[pos];
      if (shapes.size() >= UINT32_MAX) {
        throw std::length_error("too many shapes for a TA net");
      }
      for (uint32_t i = 0; i < shapes.size(); ++i) {
        const auto& s = shapes[i];
        active_layers_[s.routing][s.layer] = true;
        by_layer[s.routing][s.layer].push_back({static_cast<int32_t>(owner), i});
      }
    }
    std::vector<std::pair<bool, int>> jobs;
    for (int k : {0, 1}) {
      for (size_t l = 0; l < layers_[k].size(); ++l) {
        if (active_layers_[k][l]) {
          jobs.emplace_back(k, l);
        }
      }
    }
    const auto& fixed = db.get_type_layer_fixed_rect_rtree_map();
    runDynamicWorkers(workers, jobs.size(), [&](size_t job) {
      const auto [routing, l] = jobs[job];
      auto& layer = layers_[routing][l];
      int max_gap = 0;
      int pitch = 1;
      if (routing) {
        const auto& m = metals[l];
        const auto& table = m.get_prl_spacing_table();
        const auto& lookup = table.get_width_parallel_length_map();
        const auto& widths = table.get_width_list();
        layer.min_width = m.get_min_width();
        layer.min_width_spacing = m.getPRLSpacing(layer.min_width);
        pitch = layer.min_width + layer.min_width_spacing;
        // Bound movable wire widths by twice the integer half-width, including wires grown from stubs.
        const int wire_width = 2 * (layer.min_width / 2);
        for (size_t i = 0; i < widths.size(); ++i) {
          const int gap = lookup[i].back();
          max_gap = std::max(max_gap, gap);
          if (wire_width > 0 && (i == 0 || widths[i] < wire_width)) {
            layer.max_movable_spacing = std::max(layer.max_movable_spacing, gap);
          }
        }
      } else {
        max_gap = layer.cut_spacing = layer.max_movable_spacing = cuts[l].get_curr_spacing();
        pitch = std::max(1, max_gap * 2);
      }
      const auto& refs = by_layer[routing][l];
      const auto tree = fixed[routing].find(l);
      const size_t fixed_count = tree == fixed[routing].end() ? 0 : tree->second.size();
      layer.denominator = costDenominator(routing, l);
      layer.init(db.get_die().get_real_rect(), refs.size() + fixed_count, max_gap, pitch);
      layer.items.reserve(refs.size() + fixed_count);
      if (fixed_count != 0) {
        for (const auto& entry : tree->second) {
          const auto [owner, f] = entry.second;
          const auto& rect = f->get_real_rect();
          layer.add(owner, UINT32_MAX, rect, fastShapeSpacing(routing, l, rect));
        }
      }
      layer.buildFixed();
      for (const auto& [owner, index] : refs) {
        const auto pos = pos_by_net_idx[owner];
        const auto& shape = plans[pos][index];
        handles_[pos][index] = addMovable(owner, index, shape);
        if (active(shape)) {
          layer.max_movable_spacing = std::max(layer.max_movable_spacing, layer.items.back().spacing);
        }
      }
      layer.initialized = true;
    });
  }
  static constexpr size_t linear_overlay_limit = 32;
  struct GenerationSnapshot
  {
    std::array<std::vector<uint64_t>, 2> generations;
  };

  GenerationSnapshot snapshotGenerations() const
  {
    GenerationSnapshot snapshot;
    for (int routing : {0, 1}) {
      auto& generations = snapshot.generations[routing];
      generations.reserve(layers_[routing].size());
      for (const auto& layer : layers_[routing]) {
        generations.push_back(layer.generation);
      }
    }
    return snapshot;
  }

  bool hasLargeLayerChangeSince(const GenerationSnapshot& snapshot, const TAPlanShape& shape) const
  {
    const auto& changes = layers_[shape.routing][shape.layer].wave_large_changes;
    return !changes.empty() && changes.back().generation > snapshot.generations[shape.routing][shape.layer];
  }

  bool isCleanSince(const GenerationSnapshot& snapshot, const TAPlanShape& shape) const
  {
    const auto& layer = layers_[shape.routing][shape.layer];
    const uint64_t base = snapshot.generations[shape.routing][shape.layer];
    if (layer.generation == base) {
      return true;
    }
    // Use unclipped query reach because nominal spacing can exceed the detection distance.
    const int64_t detection = RTDM.getDatabase().get_detection_distance();
    const int64_t reach
        = detection > layer.max_spacing ? detection : std::max(detection, int64_t(fastShapeSpacing(shape.routing, shape.layer, shape.rect)) + 1);
    for (auto it = layer.wave_large_changes.rbegin(); it != layer.wave_large_changes.rend() && it->generation > base; ++it) {
      if (Layer::intersects(shape.rect, it->rect, reach)) {
        return false;
      }
    }
    return layer.fine_grid.visit(layer.fine_grid.span(shape.rect, layer.x, layer.y, reach),
                                 [&](size_t cell, int, int) { return layer.wave_revisions[cell] <= base; });
  }

  void finishWave()
  {
    for (auto& layers : layers_) {
      for (auto& layer : layers) {
        layer.wave_large_changes.clear();
      }
    }
  }

  int layerMaxSpacing(bool routing, int l) const { return layers_[routing][l].max_spacing; }
  int cachedDenominator(bool routing, int l) const { return layers_[routing][l].denominator; }
  int fastShapeSpacing(bool routing, int l, const PlanarRect& rect) const
  {
    const auto& layer = layers_[routing][l];
    if (!routing) {
      return layer.cut_spacing;
    }
    const int width = rect.getWidth();
    return width == layer.min_width ? layer.min_width_spacing : RTDM.getDatabase().get_routing_layer_list()[l].getPRLSpacing(width);
  }

  template <class Visitor>
  void visit(const TAPlanShape& s, int owner, int skip, int gap, Visitor&& fn) const
  {
    const auto& layer = layers_[s.routing][s.layer];
    auto selected = [&](const Item& item) {
      bool fixed = item.shape == UINT32_MAX;
      return item.owner == owner || (!fixed && item.owner == skip) || fn(fixed, item.owner, item.shape, item.rect, item.spacing);
    };
    uint64_t hash = uint32_t(s.rect.get_ll_x()) * 11400714819323198485ull;
    hash ^= uint32_t(s.rect.get_ll_y()) * 14029467366897019727ull;
    hash ^= uint32_t(s.rect.get_ur_x()) * 1609587929392839161ull;
    hash ^= uint32_t(s.rect.get_ur_y()) * 9650029242287828579ull;
    hash ^= (2 * s.layer + s.routing) * 7046029254386353131ull;
    auto& slot = localSlots()[hash >> (64 - cache_slot_bits)];
    auto revision = [&](Span fine, Span coarse) {
      uint64_t newest = 0;
      layer.fine_grid.visit(fine, [&](size_t cell, int, int) {
        newest = std::max(newest, layer.fine_revisions[cell]);
        return true;
      });
      if (layer.coarse_count != 0) {
        layer.coarse_grid.visit(coarse, [&](size_t cell, int, int) {
          newest = std::max(newest, layer.coarse_revisions[cell]);
          return true;
        });
      }
      return newest;
    };
    // Invalidate stale entries when the last coarse shape is removed, even though coarse bins are now skipped.
    if (slot.instance == instance_ && slot.layer == s.layer && slot.routing == s.routing && slot.rect == s.rect
        && (slot.checked_generation == layer.generation
            || ((layer.coarse_count != 0 || layer.coarse_revision_generation <= slot.checked_generation)
                && slot.revision == revision(slot.fine_footprint, slot.coarse_footprint)
                && !layer.cacheHasLargeChangeSince(slot.checked_generation, slot.range)))) {
      slot.checked_generation = layer.generation;
      for (unsigned i = 0; i < slot.count; ++i) {
        if (!selected(layer.items[slot.entries[i]])) {
          break;
        }
      }
      return;
    }
    auto& db = RTDM.getDatabase();
    int base = std::max(gap + 1, db.get_detection_distance());
    const int detection = db.get_detection_distance();
    const int64_t fixed_bound = int64_t(base) + detection;
    const int limit = std::min<int64_t>(int64_t(layer.max_spacing) + 1, fixed_bound);
    const auto tight = RTUTIL.getEnlargedRect(s.rect, limit);
    // Apply closed bounds to fixed shapes and open bounds to movable shapes before testing contact distance.
    auto close = [&](const Item& e) {
      const auto& a = s.rect;
      const auto& b = e.rect;
      const int64_t separation = std::max({int64_t(b.get_ll_x()) - a.get_ur_x(), int64_t(a.get_ll_x()) - b.get_ur_x(), int64_t(b.get_ll_y()) - a.get_ur_y(),
                                           int64_t(a.get_ll_y()) - b.get_ur_y()});
      const bool fixed = e.shape == UINT32_MAX;
      if (fixed ? separation > fixed_bound : separation >= base) {
        return false;
      }
      const int64_t spacing = std::max(gap, e.spacing);
      const int64_t reach = std::max(spacing, 2 * ((spacing + 1) / 2));
      return separation < reach || (fixed && e.owner < 0 && separation < 0);
    };
    const auto region = layer.fine_grid.span(tight, layer.x, layer.y);
    const auto coarse_region = layer.coarse_grid.span(tight, layer.x, layer.y);
    const auto cells = int64_t(region.x1 - region.x0 + 1) * (region.y1 - region.y0 + 1);
    // Limit cached query size while still visiting every relevant shape.
    if (cells > int64_t(max_cached_tiles)) {
      layer.visit(tight, region, coarse_region, [&](const Item& e) { return !close(e) || selected(e); });
      return;
    }
    const uint64_t epoch = revision(region, coarse_region);
    unsigned count = 0;
    bool fits = true;
    const bool complete = layer.visit(tight, region, coarse_region, [&](const Item& e) {
      if (!close(e)) {
        return true;
      }
      if (count < slot.entries.size()) {
        slot.entries[count++] = static_cast<uint32_t>(&e - layer.items.data());
      } else {
        fits = false;
      }
      return selected(e);
    });
    slot.instance = fits && complete ? instance_ : 0;
    slot.rect = s.rect;
    slot.revision = epoch;
    slot.fine_footprint = region;
    slot.coarse_footprint = coarse_region;
    slot.range = tight;
    slot.checked_generation = layer.generation;
    slot.layer = s.layer;
    slot.routing = s.routing;
    slot.count = count;
  }
  std::pair<double, double> contactLimits(const std::vector<TAPlanShape>& shapes) const
  {
    double groups = 0;
    double pair_cost = 0;
    for (const auto& shape : shapes) {
      const auto& layer = layers_[shape.routing][shape.layer];
      const auto& r = shape.rect;
      const int64_t halo = int64_t(std::max(layer.max_spacing, fastShapeSpacing(shape.routing, shape.layer, r))) + 1;
      const double width = double(int64_t(r.get_ur_x()) - r.get_ll_x() + halo);
      const double height = double(int64_t(r.get_ur_y()) - r.get_ll_y() + halo);
      // Bound each owner's contact count by its shape count per trial shape and its union by the trial halos.
      groups += layer.items.size();
      pair_cost += 1000.0 * max_owner_shapes_ + 20.0 * width * height / layer.denominator;
    }
    return {groups, pair_cost};
  }

  bool hasSymmetricSweepQueries() const { return spacingBelowDetection(&Layer::max_movable_spacing); }

  bool hasSymmetricSweepQueriesForAllWidths() const { return spacingBelowDetection(&Layer::max_spacing); }

  void replace(size_t pos, int owner, std::vector<TAPlanShape>&& next)
  {
    auto& old = plans_[pos];
    auto& ids = handles_[pos];
    max_owner_shapes_ = std::max(max_owner_shapes_, next.size());
    // Rebuild the owner's index entries when moving a stub changes its shape count.
    bool stable = old.size() == next.size();
    if (stable) {
      for (size_t i = 0; i < old.size(); ++i) {
        if (old[i].routing != next[i].routing || old[i].layer != next[i].layer) {
          stable = false;
          break;
        }
      }
    }
    if (!stable) {
      for (size_t i = 0; i < old.size(); ++i) {
        eraseMovable(old[i], ids[i]);
      }
      ids.clear();
      for (size_t i = 0; i < next.size(); ++i) {
        const auto& s = next[i];
        ids.push_back(addMovable(owner, i, s));
      }
    } else {
      for (size_t i = 0; i < next.size(); ++i) {
        const auto prior = old[i];
        replaceShape(pos, owner, i, next[i]);
        next[i] = prior;
      }
      return;
    }
    old.swap(next);
  }

  void replaceShape(size_t pos, int owner, size_t index, const TAPlanShape& shape)
  {
    auto& old = plans_[pos][index];
    if (old.rect == shape.rect) {
      return;
    }
    auto& id = handles_[pos][index];
    if (id == UINT32_MAX || !active(shape)) {
      eraseMovable(old, id);
      id = addMovable(owner, index, shape);
    } else {
      auto& layer = layers_[shape.routing][shape.layer];
      auto& item = layer.items[id];
      layer.index(id, false);
      item.rect = shape.rect;
      layer.placeMovable(item);
      item.spacing = fastShapeSpacing(shape.routing, shape.layer, shape.rect);
      layer.index(id, true);
    }
    old = shape;
  }

 private:
  bool spacingBelowDetection(int Layer::*spacing) const
  {
    const int detection = RTDM.getDatabase().get_detection_distance();
    for (size_t k = 0; k < layers_.size(); ++k) {
      for (size_t l = 0; l < layers_[k].size(); ++l) {
        if (active_layers_[k][l] && detection <= layers_[k][l].*spacing) {
          return false;
        }
      }
    }
    return true;
  }
};
}

// Sweep half-open intervals so endpoint touches add no area and same-net shapes do not conflict.
TAFlatTrackConflicts findTAFlatTrackConflicts(const std::vector<TATrackInterval>& intervals)
{
  struct Event
  {
    int32_t coord;
    int32_t net;
    int delta;
    uint32_t owner = 0;
  };
  TAFlatTrackConflicts result;
  if (intervals.size() < 2) {
    return result;
  }
  std::vector<Event> events;
  events.reserve(2 * intervals.size());
  for (const auto& interval : intervals) {
    if (interval.begin < interval.end) {
      events.push_back({interval.begin, interval.net_idx, 1});
      events.push_back({interval.end, interval.net_idx, -1});
    }
  }
  std::sort(events.begin(), events.end(), [](const Event& a, const Event& b) { return a.net < b.net; });
  struct Owner
  {
    int32_t net;
    uint32_t count = 0;
    uint32_t slot = 0;
    bool marked = false;
  };
  std::vector<Owner> owners;
  for (auto& event : events) {
    if (owners.empty() || owners.back().net != event.net) {
      owners.push_back({event.net});
    }
    event.owner = static_cast<uint32_t>(owners.size() - 1);
  }
  if (owners.size() < 2) {
    return result;
  }
  std::sort(events.begin(), events.end(), [](const Event& a, const Event& b) { return a.coord < b.coord; });

  size_t active_count = 0;
  std::vector<uint32_t> unmarked;
  for (size_t i = 0; i < events.size();) {
    const int32_t coord = events[i].coord;
    do {
      const auto& event = events[i++];
      auto& owner = owners[event.owner];
      const uint32_t previous = owner.count;
      owner.count += event.delta;
      if (previous == 0 && owner.count != 0) {
        ++active_count;
        if (!owner.marked) {
          owner.slot = static_cast<uint32_t>(unmarked.size());
          unmarked.push_back(event.owner);
        }
      } else if (owner.count == 0) {
        --active_count;
        if (!owner.marked) {
          unmarked[owner.slot] = unmarked.back();
          owners[unmarked.back()].slot = owner.slot;
          unmarked.pop_back();
        }
      }
    } while (i < events.size() && events[i].coord == coord);
    if (i == events.size() || active_count < 2) {
      continue;
    }
    for (uint32_t owner : unmarked) {
      owners[owner].marked = true;
    }
    unmarked.clear();
    if (!result.regions.empty() && result.regions.back().second == coord) {
      result.regions.back().second = events[i].coord;
    } else {
      result.regions.emplace_back(coord, events[i].coord);
    }
  }
  for (const auto& owner : owners) {
    if (owner.marked) {
      result.nets.push_back(owner.net);
    }
  }
  return result;
}

TARegionMeasure measureConflictRegions(std::span<const TAConflictRect> input)
{
  auto small = [](std::span<const TAConflictRect> rects) -> std::optional<TARegionMeasure> {
    if (rects.empty()) {
      return TARegionMeasure{};
    }
    if (rects.size() > 2 || std::any_of(rects.begin(), rects.end(), [](const auto& r) { return r[0] >= r[2] || r[1] >= r[3]; })) {
      return std::nullopt;
    }
    auto area = [](const TAConflictRect& r) { return (int64_t(r[2]) - r[0]) * (int64_t(r[3]) - r[1]); };
    if (rects.size() == 1) {
      return TARegionMeasure{area(rects.front()), 1};
    }
    const auto& a = rects[0];
    const auto& b = rects[1];
    int64_t dx = int64_t(std::min(a[2], b[2])) - std::max(a[0], b[0]);
    int64_t dy = int64_t(std::min(a[3], b[3])) - std::max(a[1], b[1]);
    // Closed edge/corner contact joins components but adds no overlap area.
    return TARegionMeasure{area(a) + area(b) - std::max(int64_t(0), dx) * std::max(int64_t(0), dy), size_t(dx >= 0 && dy >= 0 ? 1 : 2)};
  };
  if (auto result = small(input)) {
    return *result;
  }
  thread_local std::vector<TAConflictRect> rects;
  rects.assign(input.begin(), input.end());
  rects.erase(std::remove_if(rects.begin(), rects.end(), [](const auto& r) { return r[0] >= r[2] || r[1] >= r[3]; }), rects.end());
  std::sort(rects.begin(), rects.end());
  rects.erase(std::unique(rects.begin(), rects.end()), rects.end());
  if (auto result = small(rects)) {
    return *result;
  }
  TARegionMeasure result;
  thread_local DisjointSets<size_t> sets;
  const bool sweep_components = rects.size() > 16;
  if (sweep_components) {
    sets.reset(rects.size());
    result.components = rects.size();
  } else {
    clusterTouchingRects(rects, sets);
    for (size_t i = 0; i < rects.size(); ++i) {
      if (sets.root(i) == i) {
        ++result.components;
      }
    }
  }
  constexpr size_t no_component = std::numeric_limits<size_t>::max();
  struct Event
  {
    int32_t x;
    size_t low;
    size_t high;
    size_t rect;
    int delta;
  };
  struct Coverage
  {
    int64_t length = 0;
    size_t count = 0;
    size_t component = no_component;
    bool active = false;
  };
  thread_local std::vector<Event> events;
  thread_local std::vector<int32_t> ys;
  thread_local std::vector<Coverage> tree;
  thread_local std::vector<size_t> component_sizes;
  if (sweep_components) {
    component_sizes.assign(rects.size(), 1);
  }
  events.clear();
  ys.clear();
  for (const auto& r : rects) {
    ys.push_back(r[1]);
    ys.push_back(r[3]);
  }
  std::sort(ys.begin(), ys.end());
  ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
  const size_t segments = sweep_components ? 2 * ys.size() - 1 : ys.size() - 1;
  for (size_t i = 0; i < rects.size(); ++i) {
    const auto& r = rects[i];
    size_t low = std::lower_bound(ys.begin(), ys.end(), r[1]) - ys.begin();
    size_t high = std::lower_bound(ys.begin(), ys.end(), r[3]) - ys.begin();
    if (sweep_components) {
      // Represent closed interval endpoints separately from the gaps so point contacts add no area.
      low *= 2;
      high = 2 * high + 1;
    }
    events.push_back({r[0], low, high, i, 1});
    events.push_back({r[2], low, high, i, -1});
  }
  std::sort(events.begin(), events.end(), [](const Event& a, const Event& b) { return a.x == b.x ? a.delta > b.delta : a.x < b.x; });
  tree.assign(4 * segments, {});
  auto join = [&](size_t a, size_t b) {
    a = sets.root(a);
    b = sets.root(b);
    if (a == b) {
      return;
    }
    if (component_sizes[a] > component_sizes[b]) {
      std::swap(a, b);
    }
    component_sizes[b] += component_sizes[a];
    sets.link(a, b);
    --result.components;
  };
  // A homogeneous subtree's component representative remains valid after its rectangle leaves the sweep.
  auto connect = [&](auto&& self, size_t node, size_t rect) -> void {
    auto& covered = tree[node];
    if (!covered.active) {
      return;
    }
    if (covered.component != no_component) {
      join(rect, covered.component);
    } else {
      self(self, 2 * node, rect);
      self(self, 2 * node + 1, rect);
    }
    covered.component = rect;
  };
  auto update = [&](auto&& self, size_t node, size_t lo, size_t hi, const Event& e) -> void {
    auto& covered = tree[node];
    const size_t mid = lo + (hi - lo) / 2;
    const bool leaf = hi - lo == 1;
    if (e.low <= lo && hi <= e.high) {
      if (sweep_components && e.delta > 0) {
        connect(connect, node, e.rect);
        covered.component = e.rect;
      }
      covered.count += e.delta;
    } else {
      if (sweep_components && e.delta > 0 && covered.count) {
        join(e.rect, covered.component);
      }
      if (e.low < mid) {
        self(self, 2 * node, lo, mid, e);
      }
      if (mid < e.high) {
        self(self, 2 * node + 1, mid, hi, e);
      }
    }
    const auto y = [&](size_t i) { return ys[sweep_components ? i / 2 : i]; };
    covered.length = covered.count ? int64_t(y(hi)) - y(lo) : (leaf ? 0 : tree[2 * node].length + tree[2 * node + 1].length);
    if (!sweep_components) {
      return;
    }
    const bool left_active = !leaf && tree[2 * node].active;
    const bool right_active = !leaf && tree[2 * node + 1].active;
    covered.active = covered.count || left_active || right_active;
    if (!covered.active) {
      covered.component = no_component;
    } else if (!covered.count && e.delta > 0 && (covered.component == no_component || sets.root(covered.component) != sets.root(e.rect))) {
      const size_t left = left_active ? tree[2 * node].component : no_component;
      const size_t right = right_active ? tree[2 * node + 1].component : no_component;
      covered.component = !left_active                                                                           ? right
                          : !right_active                                                                        ? left
                          : left != no_component && right != no_component && sets.root(left) == sets.root(right) ? left
                                                                                                                 : no_component;
    }
  };
  int32_t last = events.front().x;
  for (const auto& e : events) {
    result.area += (int64_t(e.x) - last) * tree[1].length;
    update(update, 1, 0, segments, e);
    last = e.x;
  }
  return result;
}

bool taConflictRegionsContained(std::span<const TAConflictRect> outer, std::span<const TAConflictRect> inner)
{
  if (std::all_of(inner.begin(), inner.end(), [&](const auto& r) {
        return r[0] >= r[2] || r[1] >= r[3] || std::any_of(outer.begin(), outer.end(), [&](const auto& container) {
                 return container[0] <= r[0] && container[1] <= r[1] && r[2] <= container[2] && r[3] <= container[3];
               });
      })) {
    return true;
  }
  std::vector<TAConflictRect> combined(outer.begin(), outer.end());
  combined.insert(combined.end(), inner.begin(), inner.end());
  return measureConflictRegions(combined).area == measureConflictRegions(outer).area;
}

void TAPlanIndex::build()
{
  std::map<std::pair<bool, int>, std::vector<Value>> values;
  for (const auto& [net, ss] : shapes) {
    for (size_t i = 0; i < ss.size(); ++i) {
      const auto& s = ss[i];
      if (s.rect.getXSpan() > 0 && s.rect.getYSpan() > 0) {
        values[{s.routing, s.layer}].push_back({RTUTIL.convertToBGRectInt(s.rect), {net, i}});
      }
    }
  }
  for (const auto& [key, vv] : values) {
    trees[key] = Tree(vv.begin(), vv.end());
  }
}

bool TALocalCost::preservesHardObstacles(const TALocalCost& before) const
{
  if (outside_die) {
    return false;
  }
  for (const auto& [key, regions] : hard_contacts) {
    auto found = before.hard_contacts.find(key);
    if (found == before.hard_contacts.end() || !taConflictRegionsContained(found->second, regions)) {
      return false;
    }
  }
  return true;
}

void TALocalCost::replaceDynamicPair(int net, const std::array<TALocalCostTerm, 2>& replacement)
{
  std::array<TALocalCostTerm, 2> old{};
  if (auto found = dynamic_pairs.find(net); found != dynamic_pairs.end()) {
    old = found->second;
  }
  for (size_t i = 0; i < 2; ++i) {
    auto& total = terms[1 + 2 * i];
    total.equivalent_length += replacement[i].equivalent_length - old[i].equivalent_length;
    total.components = total.components - old[i].components + replacement[i].components;
  }
  if (replacement[0].components == 0 && replacement[1].components == 0) {
    dynamic_pairs.erase(net);
  } else {
    dynamic_pairs[net] = replacement;
  }
}

std::array<TALocalCostTerm, 2> TALocalCost::getDynamicPair(int net) const
{
  auto found = dynamic_pairs.find(net);
  return found == dynamic_pairs.end() ? std::array<TALocalCostTerm, 2>{} : found->second;
}

double TALocalCost::costReplacingDynamicPair(int net, const std::array<TALocalCostTerm, 2>& replacement) const
{
  TALocalCost scalar;
  scalar.terms = terms;
  const auto old = getDynamicPair(net);
  for (size_t i = 0; i < 2; ++i) {
    auto& total = scalar.terms[1 + 2 * i];
    total.equivalent_length += replacement[i].equivalent_length - old[i].equivalent_length;
    total.components = total.components - old[i].components + replacement[i].components;
  }
  return scalar.cost();
}

namespace {
uint64_t contactKey(int category, int layer, int owner)
{
  // Flip the owner sign bit to order negative fixed owners before nonnegative net indices.
  return (uint64_t(category) << 62) | (uint64_t(uint32_t(layer)) << 32) | (uint32_t(owner) ^ 0x80000000u);
}

struct TAContactGroup
{
  uint64_t key;
  int category;
  int owner;
  TARegionMeasure measure;
  int denominator;
  double length;
  uint32_t rect_begin = 0;
  uint32_t rect_end = 0;

  bool dynamic() const { return category % 2 != 0; }

  void addPair(TALocalCost& cost) const
  {
    auto& pair = cost.dynamic_pairs[owner][category / 2];
    pair.equivalent_length += length;
    pair.components += measure.components;
  }

  void addTo(TALocalCost& cost, bool include_pairs) const
  {
    cost.terms[category].equivalent_length += length;
    cost.terms[category].components += measure.components;
    if (include_pairs && dynamic()) {
      addPair(cost);
    }
  }
};

struct TAContactGroups
{
  std::vector<TAContactGroup> groups;
  std::vector<TAConflictRect> rects;
  bool retain_rects = true;

  std::span<const TAConflictRect> regions(const TAContactGroup& group) const
  {
    return std::span<const TAConflictRect>(rects).subspan(group.rect_begin, group.rect_end - group.rect_begin);
  }
};

struct TAContactSummary
{
  TALocalCost cost;
  TAContactGroups contacts;
};

// Merge unique contact keys in key order and compute a rectangle union only for shared keys.
TALocalCost mergeContacts(const TALocalCost& flags, const TAContactGroups& first, const TAContactGroups& second, TAContactGroups* measured = nullptr)
{
  TALocalCost result;
  result.outside_die = flags.outside_die;
  result.hard_contacts = flags.hard_contacts;
  if (measured) {
    measured->groups.clear();
    measured->rects.clear();
  }
  thread_local std::vector<TAConflictRect> combined;
  auto a = first.groups.begin();
  auto b = second.groups.begin();
  while (a != first.groups.end() || b != second.groups.end()) {
    TAContactGroup group;
    if (b == second.groups.end() || (a != first.groups.end() && a->key < b->key)) {
      group = *a++;
    } else if (a == first.groups.end() || b->key < a->key) {
      group = *b++;
    } else {
      const auto left = first.regions(*a);
      const auto right = second.regions(*b);
      combined.assign(left.begin(), left.end());
      combined.insert(combined.end(), right.begin(), right.end());
      group = *a++;
      ++b;
      group.measure = measureConflictRegions(combined);
      group.length = double(group.measure.area) / group.denominator;
    }
    group.addTo(result, true);
    if (measured) {
      group.rect_begin = group.rect_end = 0;
      measured->groups.push_back(group);
    }
  }
  return result;
}

using CompetitorShapes = std::vector<std::pair<int, uint32_t>>;

struct TAContactBound
{
  enum class Rejection : uint8_t
  {
    kNone,
    kHard,
    kCost
  };

  double ceiling;
  double ceiling_scale;
  bool bail_on_hard_contact;
  bool drop_one_dynamic = false;
  Rejection rejection = Rejection::kNone;

  bool ruledOut() const { return rejection != Rejection::kNone; }
};

template <typename Float>
struct ContactLowerSums
{
  struct Term
  {
    uint64_t key;
    Float value;
  };
  boost::container::small_vector<Term, 8> terms;
  boost::container::small_vector<std::pair<int, Float>, 4> dynamic_by_owner;
  Float fixed = 0;
  Float total_dynamic = 0;
  Float max_dynamic = 0;

  void clear()
  {
    terms.clear();
    dynamic_by_owner.clear();
    fixed = total_dynamic = max_dynamic = 0;
  }

  bool add(uint64_t key, int64_t area, int denominator, bool drop_one_dynamic)
  {
    const bool is_fixed = (key >> 62) % 2 == 0;
    const Float value = (is_fixed ? 2 : 1) * (Float{1000} + Float{20} * (static_cast<Float>(area) / denominator));
    auto term = std::find_if(terms.begin(), terms.end(), [&](const auto& entry) { return entry.key == key; });
    const Float old = term == terms.end() ? 0 : term->value;
    if (value <= old) {
      return false;
    }
    if (term == terms.end()) {
      terms.push_back({key, value});
    } else {
      term->value = value;
    }
    const Float increase = value - old;
    if (is_fixed) {
      fixed += increase;
    } else {
      total_dynamic += increase;
      if (drop_one_dynamic) {
        const int owner = int32_t(uint32_t(key) ^ 0x80000000u);
        auto pair = std::find_if(dynamic_by_owner.begin(), dynamic_by_owner.end(), [&](const auto& entry) { return entry.first == owner; });
        if (pair == dynamic_by_owner.end()) {
          dynamic_by_owner.emplace_back(owner, 0);
          pair = std::prev(dynamic_by_owner.end());
        }
        pair->second += increase;
        max_dynamic = std::max(max_dynamic, pair->second);
      }
    }
    return true;
  }

  Float effective() const { return fixed + (total_dynamic - max_dynamic); }
};

int64_t contactArea(const TAConflictRect& r)
{
  return r[2] > r[0] && r[3] > r[1] ? (int64_t(r[2]) - r[0]) * (int64_t(r[3]) - r[1]) : 0;
}

TALocalCost evaluateInTANeighborhood(int net, const std::vector<TAPlanShape>& shapes, const TALocalNeighborhood& neighborhood,
                                     TAContactGroups* measured = nullptr, CompetitorShapes* competitors = nullptr, TAContactBound* bound = nullptr,
                                     int skip_owner = kNoOwner, const TACostOverlay* overlay = nullptr)
{
  auto& db = RTDM.getDatabase();
  const auto& die = db.get_die().get_real_rect();
  struct Contact
  {
    uint64_t key;
    TAConflictRect rect;
  };
  thread_local std::vector<Contact> contacts;
  thread_local std::vector<TAConflictRect> rects;
  contacts.clear();
  if (measured) {
    measured->groups.clear();
    measured->rects.clear();
  }
  if (competitors) {
    competitors->clear();
  }
  TALocalCost result;
  // Each contact group has at least one component and at least its largest single intersection area.
  thread_local ContactLowerSums<double> lower;
  ContactLowerSums<long double>* exact = nullptr;
  if (bound) {
    lower.clear();
  }
  std::optional<std::pair<double, double>> limits;
  auto exceeds_bound = [&](uint64_t key, int64_t area, int denominator) {
    if (!exact) {
      lower.add(key, area, denominator, bound->drop_one_dynamic);
      // Scale the rounding margin by contact count and total cost to cover cancellation when dropping an owner.
      const double error_rate = 32 * (static_cast<double>(contacts.size()) + 16) * std::numeric_limits<double>::epsilon();
      const double margin = error_rate * (lower.fixed + lower.total_dynamic);
      if (error_rate < 0.25 && lower.effective() + margin < bound->ceiling) {
        return false;
      }

      // Replay contacts in order once, then keep the higher-precision sums for the remaining contacts.
      thread_local ContactLowerSums<long double> exact_sums;
      exact = &exact_sums;
      exact->clear();
      for (const auto& contact : contacts) {
        const int64_t previous_area = contactArea(contact.rect);
        if (previous_area > 0) {
          const int layer = int((contact.key >> 32) & 0x3fffffff);
          const int divisor = neighborhood.cachedDenominator((contact.key >> 62) < 2, layer);
          exact->add(contact.key, previous_area, divisor, bound->drop_one_dynamic);
        }
      }
    }
    if (!exact->add(key, area, denominator, bound->drop_one_dynamic)) {
      return false;
    }
    const long double effective_lower = exact->effective();
    const long double guarded_ceiling = bound->ceiling + kCostEps + 1e-6 + 1e-12L * std::abs(effective_lower);
    if (!(effective_lower > guarded_ceiling)) {
      return false;
    }
    if (!limits) {
      limits = neighborhood.contactLimits(shapes);
    }
    const auto [max_groups, max_pair_cost] = *limits;
    // Allow for sum reordering and cancellation when subtracting the displaced owner's cost.
    const long double error_rate
        = 32 * ((max_groups + 1) * std::numeric_limits<double>::epsilon() + (contacts.size() + 1) * std::numeric_limits<long double>::epsilon());
    const long double error = error_rate * (effective_lower + 2 * max_pair_cost + bound->ceiling_scale);
    return error_rate < 0.25L && effective_lower > guarded_ceiling + error;
  };
  for (const auto& shape : shapes) {
    const auto& rect = shape.rect;
    if (overlay) {
      const auto layer = overlay->layers.find({shape.routing, shape.layer});
      if (layer == overlay->layers.end() || !layer->second.overlaps(rect)) {
        continue;
      }
    }
    if (rect.get_ll_x() < die.get_ll_x() || rect.get_ll_y() < die.get_ll_y() || rect.get_ur_x() > die.get_ur_x() || rect.get_ur_y() > die.get_ur_y()) {
      result.outside_die = true;
      if (bound) {
        bound->rejection = TAContactBound::Rejection::kHard;
        return result;
      }
    }
    const int nominal_gap = neighborhood.fastShapeSpacing(shape.routing, shape.layer, rect);
    auto record = [&](bool fixed, int owner, const PlanarRect& foreign, int foreign_gap) {
      if (bound && bound->ruledOut()) {
        return;
      }
      if (fixed && owner < 0 && RTUTIL.isOpenOverlap(rect, foreign)) {
        if (bound && bound->bail_on_hard_contact) {
          bound->rejection = TAContactBound::Rejection::kHard;
          return;
        }
        result.hard_contacts[{shape.routing, shape.layer}].push_back(rectKey(RTUTIL.getOverlap(rect, foreign)));
      }
      const int gap = shape.routing ? std::max(nominal_gap, foreign_gap) : nominal_gap;
      // Round symmetric halo halves up, clamp lower coordinates at zero, and require strict intersection.
      const int half = (gap + 1) / 2;
      const int ax0 = std::max(0, rect.get_ll_x() - half);
      const int ay0 = std::max(0, rect.get_ll_y() - half);
      const int ax1 = rect.get_ur_x() + half;
      const int ay1 = rect.get_ur_y() + half;
      const int bx0 = std::max(0, foreign.get_ll_x() - half);
      const int by0 = std::max(0, foreign.get_ll_y() - half);
      const int bx1 = foreign.get_ur_x() + half;
      const int by1 = foreign.get_ur_y() + half;
      if (ax0 >= bx1 || bx0 >= ax1 || ay0 >= by1 || by0 >= ay1) {
        return;
      }
      const int category = (shape.routing ? 0 : 2) + (fixed ? 0 : 1);
      const uint64_t key = contactKey(category, shape.layer, owner);
      if (contacts.empty()) {
        contacts.reserve(shapes.size());
      }
      TAConflictRect r{std::max(ax0, bx0), std::max(ay0, by0), std::min(ax1, bx1), std::min(ay1, by1)};
      if (r[0] > r[2] || r[1] > r[3]) {
        r = {};
      }
      if (bound) {
        const int64_t area = contactArea(r);
        if (area > 0 && exceeds_bound(key, area, neighborhood.cachedDenominator(shape.routing, shape.layer))) {
          bound->rejection = TAContactBound::Rejection::kCost;
          return;
        }
      }
      contacts.push_back({key, r});
    };
    if (!overlay) {
      neighborhood.visit(shape, net, skip_owner, nominal_gap, [&](bool fixed, int owner, uint32_t index, const PlanarRect& foreign, int gap) {
        if (competitors && !fixed && RTUTIL.isOpenOverlap(rect, RTUTIL.getEnlargedRect(foreign, std::max(nominal_gap, gap)))) {
          competitors->emplace_back(owner, index);
        }
        record(fixed, owner, foreign, gap);
        return !bound || !bound->ruledOut();
      });
    }
    if (bound && bound->ruledOut()) {
      return result;
    }
    if (overlay) {
      const auto range = RTUTIL.getEnlargedRect(rect, std::max(db.get_detection_distance(), nominal_gap + 1));
      auto record_replacement
          = [&](int owner, const PlanarRect& foreign) { record(false, owner, foreign, neighborhood.fastShapeSpacing(shape.routing, shape.layer, foreign)); };
      const auto& replacements = overlay->replacement.shapes;
      if (replacements.size() == 1 && replacements.begin()->first == overlay->net
          && replacements.begin()->second.size() <= TALocalNeighborhood::linear_overlay_limit) {
        for (const auto& other : replacements.begin()->second) {
          if (other.routing == shape.routing && other.layer == shape.layer && other.rect.getXSpan() > 0 && other.rect.getYSpan() > 0
              && RTUTIL.isOpenOverlap(range, other.rect)) {
            record_replacement(overlay->net, other.rect);
          }
        }
      } else {
        overlay->replacement.visit(shape.routing, shape.layer, net, range,
                                   [&](int owner, size_t index) { record_replacement(owner, replacements.at(owner)[index].rect); });
      }
    }
    if (bound && bound->ruledOut()) {
      return result;
    }
  }
  std::sort(contacts.begin(), contacts.end(), [](const Contact& a, const Contact& b) { return a.key < b.key; });
  for (size_t first = 0; first < contacts.size();) {
    const auto key = contacts[first].key;
    rects.clear();
    do {
      rects.push_back(contacts[first++].rect);
    } while (first < contacts.size() && contacts[first].key == key);
    const int category = int(key >> 62);
    const int layer = int((key >> 32) & 0x3fffffff);
    const int owner = int32_t(uint32_t(key) ^ 0x80000000u);
    const int denominator = neighborhood.cachedDenominator(category < 2, layer);
    const auto measure = measureConflictRegions(rects);
    TAContactGroup group{key, category, owner, measure, denominator, double(measure.area) / denominator};
    group.addTo(result, true);
    if (measured) {
      if (measured->retain_rects) {
        if (rects.size() > UINT32_MAX - measured->rects.size()) {
          throw std::length_error("too many rectangles in a TA contact summary");
        }
        group.rect_begin = static_cast<uint32_t>(measured->rects.size());
        measured->rects.insert(measured->rects.end(), rects.begin(), rects.end());
        group.rect_end = static_cast<uint32_t>(measured->rects.size());
      }
      measured->groups.push_back(group);
    }
  }
  return result;
}

TAOverlayLayers expandedOverlayBounds(std::span<const TAPlanShape> shapes, const TALocalNeighborhood& neighborhood)
{
  TAOverlayLayers layers;
  for (const auto& shape : shapes) {
    const auto& r = shape.rect;
    if (r.getXSpan() <= 0 || r.getYSpan() <= 0) {
      continue;
    }
    auto& bounds = layers[{shape.routing, shape.layer}];
    // Each rectangle expands by ceil(gap / 2), bounding any possible overlap.
    const int64_t gap = neighborhood.layerMaxSpacing(shape.routing, shape.layer);
    const int64_t halo = 2 * ((gap + 1) / 2);
    bounds.x0 = std::min(bounds.x0, int64_t(r.get_ll_x()) - halo);
    bounds.y0 = std::min(bounds.y0, int64_t(r.get_ll_y()) - halo);
    bounds.x1 = std::max(bounds.x1, int64_t(r.get_ur_x()) + halo);
    bounds.y1 = std::max(bounds.y1, int64_t(r.get_ur_y()) + halo);
  }
  return layers;
}

void evaluateOverlayContacts(int net, const std::vector<TAPlanShape>& shapes, const PlanarRect& bounds, const TALocalNeighborhood& neighborhood,
                             TAContactGroups& contacts, const TACostOverlay& overlay)
{
  // Reject distant nets by whole-net bbox before per-layer checks.
  if (std::none_of(overlay.layers.begin(), overlay.layers.end(), [&](const auto& layer) { return layer.second.overlaps(bounds); })) {
    contacts.groups.clear();
    contacts.rects.clear();
    return;
  }
  evaluateInTANeighborhood(net, shapes, neighborhood, &contacts, nullptr, nullptr, kNoOwner, &overlay);
}

}

class TARefiner
{
 public:
  explicit TARefiner(TARouter& router) : router_(router) {}
  void run();

 private:
  using Net = TARouter::TANet;
  struct AffectedEdge
  {
    int edge;
    bool is_wire;
    bool first_moves;
    bool second_moves;
    bool horizontal;
    int desired_track = 0;
    double desired_weight = 1.0;
  };
  struct Variable
  {
    size_t net;
    int axis;
    std::vector<int> nodes;
    std::vector<int> wires;
    std::vector<int> affected;
    std::vector<int> tracks;
    std::vector<int> pin_nodes;
    std::vector<AffectedEdge> edges;
  };
  struct Candidate
  {
    size_t variable;
    int track;
    double pure_geometry;
    double geometry;
    double history;
    TALocalCost cost;
  };
  struct HistorySpan
  {
    std::pair<int, int> key;
    int begin;
    int end;
  };
  struct HistoryGroup
  {
    std::pair<int, int> key;
    size_t begin;
    size_t end;
    double cost;
  };
  struct UnmovedSummary
  {
    bool ready = false;
    TAContactSummary base;
    PlanarRect bounds;
    std::vector<TAPlanShape> shapes;
    std::vector<HistorySpan> spans;
    std::vector<HistoryGroup> history;
  };
  struct JointTrackBase
  {
    enum class State : uint8_t
    {
      kEmpty,
      kHardRuledOut,
      kPruned,
      kFull
    };

    State state = State::kEmpty;
    bool geometry_initialized = false;
    bool geometry_eligible = false;
    double geometry_delta = 0.0;
    double pure_geometry = 0.0;
    double pruned_ceiling = -std::numeric_limits<double>::infinity();
    double pruned_ceiling_scale = 0.0;
    TAContactSummary moved;
    std::optional<TAContactSummary> full;
    double full_history = 0.0;
  };
  struct JointBase
  {
    std::vector<TAPlanShape> before_shapes;
    std::optional<TAContactSummary> before;
    double before_history = 0.0;
    std::unique_ptr<UnmovedSummary> unmoved;
    std::vector<JointTrackBase> tracks;
  };
  struct SearchContext
  {
    const Net& original;
    const Variable& variable;
    const TALocalCost& local_before;
    double old_history;
    double full_before;
    bool allow_exact_cost;
    UnmovedSummary unmoved{};
    std::unordered_map<size_t, JointBase> joint_bases{};
  };
  struct JointProbe
  {
    size_t variable;
    int other;
    TALocalCost before;
    double history;
    double full_before;
    JointBase* base;
    std::optional<TAContactGroups> overlay_unmoved;
  };
  struct TrackSearch
  {
    double first_delta = 0;
    std::optional<double> single_delta;
    size_t local = 0;
    size_t full = 0;
    std::optional<Candidate> first;
    std::optional<TAPlanIndex> replacement;
    TAOverlayLayers overlay_bounds;
    std::vector<JointProbe> probes;
  };
  struct JointResult
  {
    std::optional<Candidate> second;
    double delta = 0;
    size_t full = 0;
    size_t joint = 0;
  };
  struct TrialGeometry
  {
    std::vector<TAPlanShape> shapes;
    std::vector<int> shape_edges;
    std::vector<HistorySpan> spans;
    PlanarRect bounds;
    double history = 0;
  };
  struct WaveResult
  {
    size_t local = 0;
    size_t full = 0;
    size_t joint = 0;
    std::optional<Candidate> best;
    std::optional<Candidate> partner_best;
    std::optional<TrialGeometry> best_geometry;
    std::optional<TrialGeometry> partner_geometry;
    double best_delta = 0;
  };
  void buildVariables(size_t position, const Net& net, std::vector<Variable>& variables) const;
  static std::vector<TAPlanShape> getNetPlanShapes(const TARouter::TANet& net, std::vector<int>* owners = nullptr);
  static void move(Net& net, const Variable& variable, int track);
  static bool unchanged(const Net& net, const Variable& variable, int track);
  static PlanarCoord movedCoord(const LayerCoord& coord, bool moves, int axis, int track);
  static bool validGeometryForTrack(const Net& net, const Variable& variable, int track);
  static void appendMovedEdgeShapes(const Net& net, const AffectedEdge& affected, int axis, int track, std::vector<TAPlanShape>& shapes);
  void buildAffectedShapesForTrack(const Net& net, const Variable& variable, int track, TrialGeometry& out, bool record_all_edges = false) const;
  std::vector<TAPlanShape> affectedShapes(const Net& net, const Variable& variable) const;
  double geometry(const Net& net) const;
  static double geometryDeltaForTrack(const Net& net, const Variable& variable, int track);
  double geometryForTrack(const Variable& variable, double delta) const;
  const TrialGeometry& trialGeometry(const Net& net, const Variable& variable, int track) const;
  void collectHistorySpans(const std::vector<TAPlanShape>& shapes, std::vector<HistorySpan>& out) const;
  double historyCost(std::pair<int, int> key, std::span<const HistorySpan> first, std::span<const HistorySpan> second = {}) const;
  double history(const std::vector<TAPlanShape>& shapes) const;
  double history(std::span<const HistorySpan> spans) const;
  static size_t historyGroupEnd(std::span<const HistorySpan> spans, size_t begin);
  double fullHistory(const UnmovedSummary& unmoved, const TrialGeometry& moved) const;
  void summarizeUnmoved(UnmovedSummary& out, const Variable& var, int skip_owner = kNoOwner) const;
  static TALocalCost evaluateIncrementalFullCost(const UnmovedSummary& unmoved, const TALocalCost& moved_cost, const TAContactGroups& moved,
                                                 TAContactGroups* measured = nullptr);
  std::vector<TAPlanShape> replacementShapes(const Variable& variable, const TrialGeometry& projected) const;
  TrackSearch prepareTrack(SearchContext& context, int track, double delta) const;
  JointResult searchJoint(const TrackSearch& search, JointProbe& probe, size_t ti, double best_delta) const;
  WaveResult evaluateVariable(size_t vi, bool spatial_history, bool allow_skip_cost, bool allow_skip_track) const;
  bool isWaveResultClean(size_t vi, const WaveResult& result, const TALocalNeighborhood::GenerationSnapshot& snapshot) const;
  void commit(Candidate candidate, const TrialGeometry& projected);

  size_t posOf(int net_idx) const
  {
    const int32_t pos = pos_by_net_idx_.at(net_idx);
    if (pos < 0) {
      throw std::logic_error("missing TA net position");
    }
    return static_cast<size_t>(pos);
  }

  TARouter& router_;
  std::vector<std::vector<TAPlanShape>> occupied_;
  std::unique_ptr<TALocalNeighborhood> neighborhood_;
  std::vector<int32_t> pos_by_net_idx_;
  std::vector<TALocalCost> costs_;
  std::vector<Variable> variables_;
  std::vector<std::vector<std::vector<size_t>>> edge_variables_;
  std::vector<std::vector<int>> shape_edges_;
  std::vector<double> pure_geometry_;
  std::vector<double> geometry_;
  std::vector<double> history_cost_;
  std::vector<uint8_t> costs_exact_;
  bool symmetric_contacts_ = false;
  std::vector<uint64_t> net_versions_;
  std::vector<uint64_t> net_touch_epoch_;
  std::vector<int> commit_neighbors_;
  std::vector<int> commit_shape_edges_;
  std::vector<TAPlanShape> commit_shapes_;
  uint64_t sweep_id_ = 0;
  uint64_t commit_epoch_ = 0;
};

void TARefiner::buildVariables(size_t position, const Net& net, std::vector<Variable>& variables) const
{
  const auto& layers = RTDM.getDatabase().get_routing_layer_list();
  for (int axis : {0, 1}) {
    DisjointSets<int> sets(net.node_list.size());
    for (const auto& edge : net.edge_list) {
      if (edge.is_via || int(layers[edge.layer_idx].isPreferH()) == axis) {
        sets.link(edge.first_node_idx, edge.second_node_idx);
      }
    }
    std::map<int, Variable> groups;
    std::set<int> via_roots;
    for (int ei = 0; ei < static_cast<int>(net.edge_list.size()); ++ei) {
      const auto& edge = net.edge_list[ei];
      if (edge.is_via) {
        via_roots.insert(sets.root(edge.first_node_idx));
        continue;
      }
      if (int(layers[edge.layer_idx].isPreferH()) == axis) {
        groups[sets.root(edge.first_node_idx)].wires.push_back(ei);
      }
    }
    if (!via_roots.empty()) {
      // A stack can slide along an incident wire when its component has no wire on this axis.
      for (const auto& edge : net.edge_list) {
        if (edge.is_via || int(layers[edge.layer_idx].isPreferH()) == axis) {
          continue;
        }
        for (int node : {edge.first_node_idx, edge.second_node_idx}) {
          const int root = sets.root(node);
          if (via_roots.contains(root)) {
            groups.try_emplace(root);
          }
        }
      }
    }
    for (int ni = 0; ni < static_cast<int>(net.node_list.size()); ++ni) {
      auto found = groups.find(sets.root(ni));
      if (found != groups.end()) {
        found->second.nodes.push_back(ni);
      }
    }
    for (auto& entry : groups) {
      auto& group = entry.second;
      group.net = position;
      group.axis = axis;
      bool first = true;
      for (int ei : group.wires) {
        const auto& edge = net.edge_list[ei];
        const auto& layer = layers[edge.layer_idx];
        auto tracks = axis ? RTUTIL.getScaleList(edge.guide_rect.get_ll_y(), edge.guide_rect.get_ur_y(), layer.getYTrackGridList())
                           : RTUTIL.getScaleList(edge.guide_rect.get_ll_x(), edge.guide_rect.get_ur_x(), layer.getXTrackGridList());
        if (first) {
          group.tracks = std::move(tracks);
          first = false;
        } else {
          std::vector<int> intersection;
          std::set_intersection(group.tracks.begin(), group.tracks.end(), tracks.begin(), tracks.end(), std::back_inserter(intersection));
          group.tracks = std::move(intersection);
        }
      }
      std::set<int> affected;
      for (int ni : group.nodes) {
        for (int ei : net.node_list[ni].edge_idx_list) {
          affected.insert(ei);
        }
      }
      group.affected.assign(affected.begin(), affected.end());
      int32_t lo = std::numeric_limits<int32_t>::lowest();
      int32_t hi = std::numeric_limits<int32_t>::max();
      for (int ei : group.affected) {
        const auto& edge = net.edge_list[ei];
        if (!edge.is_via) {
          continue;
        }
        lo = std::max(lo, axis ? edge.guide_rect.get_ll_y() : edge.guide_rect.get_ll_x());
        hi = std::min(hi, axis ? edge.guide_rect.get_ur_y() : edge.guide_rect.get_ur_x());
      }
      if (lo > hi)
        continue;
      if (group.wires.empty()) {
        group.tracks = router_.getViaStackTracks(net, group.nodes, axis == 0, lo, hi);
        std::erase_if(group.tracks, [lo, hi](int track) { return track <= lo || track >= hi; });
      } else {
        // A wire can use any of its legal tracks in the guide, even off the other stack layers' grids.
        std::erase_if(group.tracks, [lo, hi](int track) { return track < lo || track > hi; });
      }
      if (group.tracks.empty()) {
        continue;
      }
      for (int ni : group.nodes) {
        if (!net.node_list[ni].pin_ap_list.empty()) {
          group.pin_nodes.push_back(ni);
        }
      }
      group.edges.reserve(group.affected.size());
      for (int ei : group.affected) {
        const auto& e = net.edge_list[ei];
        const bool horizontal = !e.is_via && layers[e.layer_idx].isPreferH();
        const auto desired = e.is_via ? TARouter::DesiredTrack{} : router_.getDesiredTrackInfo(net, e, horizontal);
        group.edges.push_back(
            {ei, std::binary_search(group.wires.begin(), group.wires.end(), ei), std::binary_search(group.nodes.begin(), group.nodes.end(), e.first_node_idx),
             std::binary_search(group.nodes.begin(), group.nodes.end(), e.second_node_idx), horizontal, desired.coord, desiredTrackWeight(desired.from_pin)});
      }
      variables.push_back(std::move(group));
    }
  }
}

void TARefiner::move(Net& net, const Variable& variable, int track)
{
  for (int ni : variable.nodes) {
    if (variable.axis) {
      net.node_list[ni].real_coord.set_y(track);
    } else {
      net.node_list[ni].real_coord.set_x(track);
    }
  }
  for (int ei : variable.wires) {
    net.edge_list[ei].track_coord = track;
  }
}

bool TARefiner::unchanged(const Net& net, const Variable& variable, int track)
{
  for (int ei : variable.wires) {
    if (net.edge_list[ei].track_coord != track) {
      return false;
    }
  }
  for (int ni : variable.nodes) {
    const auto& p = net.node_list[ni].real_coord;
    if ((variable.axis ? p.get_y() : p.get_x()) != track) {
      return false;
    }
  }
  return true;
}

PlanarCoord TARefiner::movedCoord(const LayerCoord& coord, bool moves, int axis, int track)
{
  return PlanarCoord(moves && !axis ? track : coord.get_x(), moves && axis ? track : coord.get_y());
}

bool TARefiner::validGeometryForTrack(const Net& net, const Variable& variable, int track)
{
  for (const auto& affected : variable.edges) {
    const auto& e = net.edge_list[affected.edge];
    const auto a = movedCoord(net.node_list[e.first_node_idx].real_coord, affected.first_moves, variable.axis, track);
    const auto b = movedCoord(net.node_list[e.second_node_idx].real_coord, affected.second_moves, variable.axis, track);
    if (e.is_via) {
      if (a.get_x() != b.get_x() || a.get_y() != b.get_y()) {
        return false;
      }
    } else {
      // Preserve the direction of each nonzero GR branch and reject collapsed branches.
      bool h = affected.horizontal;
      const auto& ga = net.node_list[e.first_node_idx].grid_coord;
      const auto& gb = net.node_list[e.second_node_idx].grid_coord;
      int64_t before = h ? int64_t(gb.get_x()) - ga.get_x() : int64_t(gb.get_y()) - ga.get_y();
      int64_t after = h ? int64_t(b.get_x()) - a.get_x() : int64_t(b.get_y()) - a.get_y();
      if (before != 0 && (after == 0 || (before < 0) != (after < 0))) {
        return false;
      }
    }
  }
  return true;
}

std::vector<TAPlanShape> TARefiner::getNetPlanShapes(const TARouter::TANet& net, std::vector<int>* owners)
{
  std::vector<TAPlanShape> result;
  if (owners) {
    owners->clear();
  }
  for (size_t ei = 0; ei < net.edge_list.size(); ++ei) {
    const size_t before = result.size();
    appendEdgePlanShapes(net, net.edge_list[ei], result);
    if (owners) {
      owners->insert(owners->end(), result.size() - before, ei);
    }
  }
  return result;
}

std::vector<TAPlanShape> TARefiner::affectedShapes(const Net& net, const Variable& variable) const
{
  std::vector<TAPlanShape> result;
  for (int ei : variable.affected) {
    appendEdgePlanShapes(net, net.edge_list[ei], result);
  }
  return result;
}

double TARefiner::geometry(const Net& net) const
{
  double result = 0;
  for (const auto& edge : net.edge_list) {
    if (edge.is_via) {
      continue;
    }
    const bool horizontal = RTDM.getDatabase().get_routing_layer_list()[edge.layer_idx].isPreferH();
    const auto [begin, end] = router_.getEdgeScaleRange(net, edge, horizontal, false);
    const auto desired = router_.getDesiredTrackInfo(net, edge, horizontal);
    result += int64_t(end) - begin;
    result += desiredTrackWeight(desired.from_pin) * std::abs(int64_t(edge.track_coord) - desired.coord);
  }
  for (const auto& node : net.node_list) {
    for (const auto& ap : node.pin_ap_list) {
      result += RTUTIL.getManhattanDistance(node.real_coord.get_planar_coord(), ap);
    }
  }
  return result;
}

void TARefiner::appendMovedEdgeShapes(const Net& net, const AffectedEdge& affected, int axis, int track, std::vector<TAPlanShape>& shapes)
{
  const auto& e = net.edge_list[affected.edge];
  const auto a = movedCoord(net.node_list[e.first_node_idx].real_coord, affected.first_moves, axis, track);
  const auto b = movedCoord(net.node_list[e.second_node_idx].real_coord, affected.second_moves, axis, track);
  appendEdgePlanShapes(e, a, b, affected.is_wire ? track : e.track_coord, shapes);
}

void TARefiner::buildAffectedShapesForTrack(const Net& net, const Variable& var, int track, TrialGeometry& out, bool record_all_edges) const
{
  out.shapes.clear();
  out.shape_edges.clear();
  const bool record_edges = record_all_edges || var.affected.size() < net.edge_list.size();
  for (const auto& affected : var.edges) {
    const size_t before = out.shapes.size();
    appendMovedEdgeShapes(net, affected, var.axis, track, out.shapes);
    if (record_edges) {
      out.shape_edges.insert(out.shape_edges.end(), out.shapes.size() - before, affected.edge);
    }
  }
  out.bounds = shapeBounds(out.shapes);
}

double TARefiner::geometryDeltaForTrack(const Net& net, const Variable& var, int track)
{
  // Track preference is fixed by pin access points or the guide midpoint throughout a trial.
  double delta = 0;
  for (const auto& affected : var.edges) {
    const auto& e = net.edge_list[affected.edge];
    if (e.is_via) {
      continue;
    }
    const auto& a = net.node_list[e.first_node_idx].real_coord;
    const auto& b = net.node_list[e.second_node_idx].real_coord;
    const bool h = affected.horizontal;
    const int64_t before_a = h ? a.get_x() : a.get_y();
    const int64_t before_b = h ? b.get_x() : b.get_y();
    const bool along_track = h != (var.axis != 0);
    const int64_t after_a = along_track && affected.first_moves ? track : before_a;
    const int64_t after_b = along_track && affected.second_moves ? track : before_b;
    const int64_t desired = affected.desired_track;
    const int64_t after_track = affected.is_wire ? track : e.track_coord;
    delta += std::abs(after_a - after_b) - std::abs(before_a - before_b);
    delta += affected.desired_weight * (std::abs(after_track - desired) - std::abs(int64_t(e.track_coord) - desired));
  }
  for (int ni : var.pin_nodes) {
    const auto& node = net.node_list[ni];
    const auto moved = movedCoord(node.real_coord, true, var.axis, track);
    for (const auto& ap : node.pin_ap_list) {
      delta += int64_t(RTUTIL.getManhattanDistance(moved, ap)) - RTUTIL.getManhattanDistance(node.real_coord.get_planar_coord(), ap);
    }
  }
  return delta;
}

double TARefiner::geometryForTrack(const Variable& var, double delta) const
{
  return pure_geometry_[var.net] + delta;
}

void TARefiner::collectHistorySpans(const std::vector<TAPlanShape>& shapes, std::vector<HistorySpan>& out) const
{
  out.clear();
  if (!router_.track_table_.hasSpatialHistory()) {
    return;
  }
  auto& layers = RTDM.getDatabase().get_routing_layer_list();
  for (const auto& shape : shapes) {
    if (!shape.routing) {
      continue;
    }
    auto& layer = layers[shape.layer];
    const auto rect = RTUTIL.getEnlargedRect(shape.rect, neighborhood_->fastShapeSpacing(true, shape.layer, shape.rect));
    const bool h = layer.isPreferH();
    int lo = h ? rect.get_ll_y() : rect.get_ll_x();
    int hi = h ? rect.get_ur_y() : rect.get_ur_x();
    if (lo > hi) {
      std::swap(lo, hi);
    }
    auto emit = [&](int track) {
      if (router_.track_table_.hasSpatialHistory({shape.layer, track})) {
        out.push_back({{shape.layer, track}, h ? rect.get_ll_x() : rect.get_ll_y(), h ? rect.get_ur_x() : rect.get_ur_y()});
      }
    };
    for (auto& grid : layer.getPreferTrackGridList()) {
      const int start = grid.get_start_line();
      const int step = grid.get_step_length();
      if (step == 0) {
        if (lo <= start && start <= hi) {
          emit(start);
        }
        continue;
      }
      const int first = std::max(lo, start);
      const int last = std::min(hi, grid.get_end_line());
      if (first > last) {
        continue;
      }
      const int first_idx = (first - start + step - 1) / step;
      const int last_idx = (last - start) / step;
      for (int i = first_idx; i <= last_idx; ++i) {
        emit(start + i * step);
      }
    }
  }
  const auto span_key = [](const auto& s) { return std::tie(s.key, s.begin, s.end); };
  std::sort(out.begin(), out.end(), [&](const auto& a, const auto& b) { return span_key(a) < span_key(b); });
  // Charge each history round once even when multiple spans or duplicate tracks hit.
  out.erase(std::unique(out.begin(), out.end(), [&](const auto& a, const auto& b) { return span_key(a) == span_key(b); }), out.end());
}

double TARefiner::historyCost(std::pair<int, int> key, std::span<const HistorySpan> first, std::span<const HistorySpan> second) const
{
  thread_local std::vector<std::pair<int, int>> spans;
  spans.clear();
  for (const auto& span : first) {
    spans.emplace_back(span.begin, span.end);
  }
  for (const auto& span : second) {
    spans.emplace_back(span.begin, span.end);
  }
  return router_.track_table_.getLocalHistoryCost({key.first, key.second}, spans);
}

double TARefiner::history(const std::vector<TAPlanShape>& shapes) const
{
  if (!router_.track_table_.hasSpatialHistory()) {
    return 0.0;
  }
  thread_local std::vector<HistorySpan> spans;
  collectHistorySpans(shapes, spans);
  return history(std::span<const HistorySpan>(spans));
}

size_t TARefiner::historyGroupEnd(std::span<const HistorySpan> spans, size_t begin)
{
  size_t end = begin + 1;
  while (end < spans.size() && spans[end].key == spans[begin].key) {
    ++end;
  }
  return end;
}

double TARefiner::history(std::span<const HistorySpan> spans) const
{
  double result = 0;
  for (size_t begin = 0, end; begin < spans.size(); begin = end) {
    end = historyGroupEnd(spans, begin);
    result += historyCost(spans[begin].key, spans.subspan(begin, end - begin));
  }
  return result;
}

// Reuse a projection until its net commits and keep history fixed for the sweep.
const TARefiner::TrialGeometry& TARefiner::trialGeometry(const Net& net, const Variable& var, int track) const
{
  struct Slot
  {
    uint64_t sweep = 0;
    uint64_t version = 0;
    size_t id = 0;
    int track = 0;
    TrialGeometry value;
  };
  static thread_local std::array<Slot, 512> slots;
  const size_t id = &var - variables_.data();
  const uint64_t version = net_versions_[var.net];
  const uint64_t hash = (uint64_t(id) * 11400714819323198485ull) ^ (uint64_t(uint32_t(track)) * 7046029254386353131ull);
  auto& slot = slots[hash >> (64 - 9)];
  if (slot.sweep == sweep_id_ && slot.version == version && slot.id == id && slot.track == track) {
    return slot.value;
  }
  buildAffectedShapesForTrack(net, var, track, slot.value);
  collectHistorySpans(slot.value.shapes, slot.value.spans);
  slot.value.history = history(std::span<const HistorySpan>(slot.value.spans));
  constexpr size_t max_slot_bytes = 512 * 1024 / slots.size();
  const auto& value = slot.value;
  if (value.shapes.capacity() * sizeof(TAPlanShape) + value.spans.capacity() * sizeof(HistorySpan) + value.shape_edges.capacity() * sizeof(int)
      > max_slot_bytes) {
    static thread_local TrialGeometry oversized;
    std::swap(oversized, slot.value);
    slot.value = {};
    slot.sweep = 0;
    return oversized;
  }
  slot.sweep = sweep_id_;
  slot.version = version;
  slot.id = id;
  slot.track = track;
  return slot.value;
}

void TARefiner::summarizeUnmoved(UnmovedSummary& out, const Variable& var, int skip_owner) const
{
  if (out.ready) {
    return;
  }
  const int owner = router_.ta_net_list_[var.net].net_idx;
  const auto& shapes = occupied_[var.net];
  const auto& edges = shape_edges_[var.net];
  auto affected = var.affected.begin();
  for (size_t i = 0; i < shapes.size(); ++i) {
    while (affected != var.affected.end() && *affected < edges[i]) {
      ++affected;
    }
    if (affected == var.affected.end() || *affected != edges[i]) {
      out.shapes.push_back(shapes[i]);
    }
  }
  out.bounds = shapeBounds(out.shapes);
  out.base.cost = evaluateInTANeighborhood(owner, out.shapes, *neighborhood_, &out.base.contacts, nullptr, nullptr, skip_owner);
  collectHistorySpans(out.shapes, out.spans);
  const std::span<const HistorySpan> spans(out.spans);
  for (size_t begin = 0, end; begin < spans.size(); begin = end) {
    end = historyGroupEnd(spans, begin);
    const auto key = spans[begin].key;
    out.history.push_back({key, begin, end, historyCost(key, spans.subspan(begin, end - begin))});
  }
  out.ready = true;
}

double TARefiner::fullHistory(const UnmovedSummary& unmoved, const TrialGeometry& moved) const
{
  const std::span<const HistorySpan> spans(moved.spans);
  const std::span<const HistorySpan> base(unmoved.spans);
  auto group = unmoved.history.begin();
  double result = 0;
  for (size_t begin = 0, end; begin < spans.size(); begin = end) {
    end = historyGroupEnd(spans, begin);
    const auto key = spans[begin].key;
    while (group != unmoved.history.end() && group->key < key) {
      result += group->cost;
      ++group;
    }
    auto local = spans.subspan(begin, end - begin);
    if (group != unmoved.history.end() && group->key == key) {
      result += historyCost(key, base.subspan(group->begin, group->end - group->begin), local);
      ++group;
    } else {
      result += historyCost(key, local);
    }
  }
  for (; group != unmoved.history.end(); ++group) {
    result += group->cost;
  }
  return result;
}

TALocalCost TARefiner::evaluateIncrementalFullCost(const UnmovedSummary& unmoved, const TALocalCost& moved_cost, const TAContactGroups& moved,
                                                   TAContactGroups* measured)
{
  TALocalCost flags;
  flags.outside_die = unmoved.base.cost.outside_die || moved_cost.outside_die;
  flags.hard_contacts = unmoved.base.cost.hard_contacts;
  for (const auto& [key, rects] : moved_cost.hard_contacts) {
    auto& combined = flags.hard_contacts[key];
    combined.insert(combined.end(), rects.begin(), rects.end());
  }
  return mergeContacts(flags, unmoved.base.contacts, moved, measured);
}

std::vector<TAPlanShape> TARefiner::replacementShapes(const Variable& var, const TrialGeometry& projected) const
{
  const auto& net = router_.ta_net_list_[var.net];
  if (var.affected.size() == net.edge_list.size()) {
    return projected.shapes;
  }
  const auto& old = occupied_[var.net];
  const auto& edges = shape_edges_[var.net];
  // Preserve net edge order when a wire grows from or shrinks to zero length.
  std::vector<TAPlanShape> result;
  result.reserve(old.size());
  size_t before = 0;
  size_t after = 0;
  for (int edge : var.affected) {
    while (before < edges.size() && edges[before] < edge) {
      result.push_back(old[before++]);
    }
    while (before < edges.size() && edges[before] == edge) {
      ++before;
    }
    while (after < projected.shape_edges.size() && projected.shape_edges[after] == edge) {
      result.push_back(projected.shapes[after++]);
    }
  }
  result.insert(result.end(), old.begin() + before, old.end());
  return result;
}

TARefiner::TrackSearch TARefiner::prepareTrack(SearchContext& c, int track, double geometry_delta) const
{
  TrackSearch search;
  const size_t pos = c.variable.net;
  const int owner = c.original.net_idx;
  const auto& projected = trialGeometry(c.original, c.variable, track);
  const double before = c.local_before.cost();
  const double ceiling = before - geometry_delta + c.old_history - projected.history;
  if (ceiling < -kCostEps) {
    return search;
  }

  const bool all_edges = c.variable.affected.size() == c.original.edge_list.size();
  TAContactBound bound{ceiling, before + std::abs(geometry_delta) + std::abs(c.old_history) + std::abs(projected.history), c.local_before.hard_contacts.empty(),
                       /*drop_one_dynamic=*/true};
  thread_local TAContactGroups moved;
  thread_local CompetitorShapes competitors;
  const auto local_cost = evaluateInTANeighborhood(owner, projected.shapes, *neighborhood_, all_edges ? nullptr : &moved, &competitors, &bound);
  ++search.local;
  if (bound.ruledOut() || !local_cost.preservesHardObstacles(c.local_before)) {
    return search;
  }

  const double local_delta = local_cost.cost() - before + geometry_delta + projected.history - c.old_history;
  auto complete = [&]() -> Candidate& {
    if (!search.first) {
      const double pure = geometryForTrack(c.variable, geometry_delta);
      const size_t id = &c.variable - variables_.data();
      if (all_edges) {
        search.first.emplace(Candidate{id, track, pure, pure + projected.history, projected.history, local_cost});
      } else {
        summarizeUnmoved(c.unmoved, c.variable);
        const double history = fullHistory(c.unmoved, projected);
        search.first.emplace(Candidate{id, track, pure, pure + history, history, evaluateIncrementalFullCost(c.unmoved, local_cost, moved)});
      }
      ++search.full;
    }
    return *search.first;
  };
  if (local_delta < 0) {
    auto& candidate = complete();
    double delta = candidate.cost.cost() + candidate.geometry - c.full_before;
    if (delta < 0 && candidate.cost.preservesHardObstacles(costs_[pos])) {
      search.single_delta = delta;
    }
  }

  // Joint proposals must displace a net that actually overlaps the candidate.
  if (local_cost.dynamic_pairs.empty()) {
    return search;
  }
  double largest_pair = 0;
  for (const auto& [other, pair] : local_cost.dynamic_pairs) {
    largest_pair = std::max(largest_pair, pair[0].cost() + pair[1].cost());
  }
  if (local_delta - largest_pair >= -1e-6) {
    return search;
  }

  thread_local std::vector<std::pair<int32_t, size_t>> related_variables;
  related_variables.clear();
  for (const auto& [other, shape] : competitors) {
    const auto other_pos = posOf(other);
    if (edge_variables_[other_pos].empty()) {
      continue;
    }
    const int edge = shape_edges_[other_pos][shape];
    for (size_t id : edge_variables_[other_pos][edge]) {
      related_variables.emplace_back(other, id);
    }
  }
  std::sort(related_variables.begin(), related_variables.end());
  related_variables.erase(std::unique(related_variables.begin(), related_variables.end()), related_variables.end());
  for (auto first_related = related_variables.begin(); first_related != related_variables.end();) {
    const int other = first_related->first;
    const auto related = first_related;
    do {
      ++first_related;
    } while (first_related != related_variables.end() && first_related->first == other);
    auto pair = local_cost.getDynamicPair(other);
    if (local_delta - (pair[0].cost() + pair[1].cost()) >= -1e-6) {
      continue;
    }
    auto& first = complete();
    if (!first.cost.preservesHardObstacles(costs_[pos])) {
      continue;
    }
    if (!search.replacement) {
      auto shapes = replacementShapes(c.variable, projected);
      const bool index = shapes.size() > TALocalNeighborhood::linear_overlay_limit;
      search.overlay_bounds = expandedOverlayBounds(shapes, *neighborhood_);
      search.replacement.emplace();
      search.replacement->shapes.emplace(owner, std::move(shapes));
      if (index) {
        search.replacement->build();
      }
    }
    TACostOverlay overlay{owner, *search.replacement, search.overlay_bounds};
    const size_t other_pos = posOf(other);
    const Net& original_other = router_.ta_net_list_[other_pos];
    search.first_delta = first.cost.cost() + first.geometry - c.full_before;
    double full_before = costs_[other_pos].costReplacingDynamicPair(owner, first.cost.getDynamicPair(other)) + geometry_[other_pos];
    for (auto it = related; it != first_related; ++it) {
      const size_t vj = it->second;
      const auto& other_var = variables_[vj];
      auto [entry, inserted] = c.joint_bases.try_emplace(vj);
      auto& base = entry->second;
      if (inserted) {
        const bool partial = other_var.affected.size() < original_other.edge_list.size();
        base.tracks.resize(other_var.tracks.size());
        base.before_shapes = affectedShapes(original_other, other_var);
        base.before_history = partial ? history(base.before_shapes) : history_cost_[other_pos];
        if (partial) {
          base.unmoved = std::make_unique<UnmovedSummary>();
        }
      }
      thread_local TAContactGroups overlay_before;
      overlay_before.retain_rects = false;
      evaluateInTANeighborhood(other, base.before_shapes, *neighborhood_, &overlay_before, nullptr, nullptr, kNoOwner, &overlay);
      TALocalCost before_cost;
      const auto& exact = costs_[other_pos];
      if (!base.unmoved && c.allow_exact_cost && costs_exact_[other_pos] && !exact.dynamic_pairs.contains(owner) && overlay_before.groups.empty()) {
        before_cost = exact;
      } else {
        if (!base.before) {
          base.before.emplace();
          base.before->contacts.retain_rects = false;
          base.before->cost = evaluateInTANeighborhood(other, base.before_shapes, *neighborhood_, &base.before->contacts, nullptr, nullptr, owner);
        }
        before_cost = overlay_before.groups.empty() ? base.before->cost : mergeContacts(base.before->cost, base.before->contacts, overlay_before);
      }
      search.probes.push_back({vj, other, std::move(before_cost), base.before_history, full_before, &base, {}});
    }
  }
  return search;
}

TARefiner::JointResult TARefiner::searchJoint(const TrackSearch& search, JointProbe& probe, size_t ti, double best_delta) const
{
  JointResult result;
  const auto& variable = variables_[probe.variable];
  const int track = variable.tracks[ti];
  const auto& original = router_.ta_net_list_[variable.net];
  using State = JointTrackBase::State;
  auto& base = probe.base->tracks[ti];
  const double geometry_delta = base.geometry_delta;
  const double before = probe.before.cost();
  const double base_ceiling = before - search.first_delta - geometry_delta + probe.history;
  if (base_ceiling < -kCostEps) {
    return result;
  }

  const bool partial = bool(probe.base->unmoved);
  const double pure = base.pure_geometry;
  auto best_ceiling = [&](double geom) {
    // Round outward at each step when converting the final score delta to a cost ceiling.
    const auto up = [](double value) { return std::nextafter(value, std::numeric_limits<double>::infinity()); };
    return up(up(up(up(best_delta - 1e-6) + probe.full_before) - geom) - search.first_delta);
  };
  if (!partial && std::min(base_ceiling, best_ceiling(pure) + kCostEps) < -kCostEps) {
    return result;
  }

  if (base.state == State::kHardRuledOut) {
    return result;
  }
  const auto& projected = trialGeometry(original, variable, track);
  double ceiling = base_ceiling - projected.history;
  if (!partial) {
    ceiling = std::min(ceiling, best_ceiling(pure + projected.history) + kCostEps);
  }
  if (ceiling < -kCostEps) {
    return result;
  }

  const int first_owner = router_.ta_net_list_[variables_[search.first->variable].net].net_idx;
  if (base.state != State::kFull) {
    const double target_ceiling = ceiling + kCostEps;
    double ceiling_scale = before + std::abs(search.first_delta) + std::abs(geometry_delta) + std::abs(projected.history) + std::abs(probe.history);
    if (!partial) {
      ceiling_scale += std::abs(best_delta) + std::abs(probe.full_before) + std::abs(pure + projected.history);
    }
    // Reuse a cost rejection only when the cached ceiling and rounding scale cover this trial.
    if (base.state == State::kPruned && target_ceiling <= base.pruned_ceiling && ceiling_scale <= base.pruned_ceiling_scale) {
      return result;
    }

    // The first net's overlay changes dynamic contacts only, so hard eligibility can be cached.
    TAContactBound bound{target_ceiling, ceiling_scale, probe.before.hard_contacts.empty(), /*drop_one_dynamic=*/false};
    base.moved.contacts.retain_rects = partial;
    auto moved_cost = evaluateInTANeighborhood(probe.other, projected.shapes, *neighborhood_, &base.moved.contacts, nullptr, &bound, first_owner);
    if (bound.rejection == TAContactBound::Rejection::kHard) {
      base.state = State::kHardRuledOut;
      return result;
    }
    if (bound.rejection == TAContactBound::Rejection::kCost) {
      base.state = State::kPruned;
      base.pruned_ceiling = target_ceiling;
      base.pruned_ceiling_scale = ceiling_scale;
      return result;
    }
    base.moved.cost = std::move(moved_cost);
    base.state = State::kFull;
    if (!base.moved.cost.preservesHardObstacles(probe.before)) {
      base.state = State::kHardRuledOut;
      return result;
    }
  }
  auto estimate = [&](double cost) { return search.first_delta + cost - before + geometry_delta + projected.history - probe.history; };
  auto full_delta = [&](double cost, double geom) { return search.first_delta + cost + geom - probe.full_before; };
  // Adding overlay terms to the ordered nonnegative sums cannot lower the contact cost.
  const double base_cost = base.moved.cost.cost();
  if (estimate(base_cost) >= -1e-6 || (!partial && full_delta(base_cost, pure + projected.history) >= best_delta - 1e-6)) {
    return result;
  }

  // Dynamic overlay for first_owner uses distinct keys so split terms stay additive.
  if (partial && base.full && first_owner != probe.other && !base.full->cost.dynamic_pairs.contains(first_owner)
      && base.full->cost.cost() > best_ceiling(pure + base.full_history) + kCostEps) {
    return result;
  }

  TACostOverlay overlay{first_owner, *search.replacement, search.overlay_bounds};
  thread_local TAContactGroups overlay_moved;
  overlay_moved.retain_rects = partial;
  evaluateOverlayContacts(probe.other, projected.shapes, projected.bounds, *neighborhood_, overlay_moved, overlay);
  const bool moved_overlay_empty = overlay_moved.groups.empty();
  std::optional<TALocalCost> merged_cost;
  if (!moved_overlay_empty) {
    merged_cost.emplace(mergeContacts(base.moved.cost, base.moved.contacts, overlay_moved));
  }
  const auto& moved_cost = merged_cost ? *merged_cost : base.moved.cost;
  ++result.joint;
  if (estimate(moved_cost.cost()) >= -1e-6 || (!partial && full_delta(moved_cost.cost(), pure + projected.history) >= best_delta - 1e-6)) {
    return result;
  }

  ++result.full;
  const TALocalCost* cached_cost = &base.moved.cost;
  double history = projected.history;
  if (partial) {
    auto& unmoved = *probe.base->unmoved;
    summarizeUnmoved(unmoved, variable, first_owner);
    if (!probe.overlay_unmoved) {
      probe.overlay_unmoved.emplace();
      evaluateOverlayContacts(probe.other, unmoved.shapes, unmoved.bounds, *neighborhood_, *probe.overlay_unmoved, overlay);
    }
    if (!base.full) {
      base.full.emplace();
      base.full->contacts.retain_rects = false;
      base.full->cost = evaluateIncrementalFullCost(unmoved, base.moved.cost, base.moved.contacts, &base.full->contacts);
      base.full_history = fullHistory(unmoved, projected);
    }
    const auto& overlay_unmoved = *probe.overlay_unmoved;
    const auto* full_overlay = moved_overlay_empty ? &overlay_unmoved : &overlay_moved;
    if (!moved_overlay_empty && !overlay_unmoved.groups.empty()) {
      thread_local TAContactGroups overlay_full;
      overlay_full.retain_rects = false;
      mergeContacts(TALocalCost{}, overlay_unmoved, overlay_moved, &overlay_full);
      full_overlay = &overlay_full;
    }
    cached_cost = &base.full->cost;
    if (!full_overlay->groups.empty()) {
      merged_cost.emplace(mergeContacts(base.full->cost, base.full->contacts, *full_overlay));
    }
    history = base.full_history;
  }
  const auto& cost = merged_cost ? *merged_cost : *cached_cost;
  const double geom = pure + history;
  const double delta = full_delta(cost.cost(), geom);
  if (delta < best_delta - 1e-6 && cost.preservesHardObstacles(costs_[variable.net])) {
    result.second.emplace(Candidate{probe.variable, track, pure, geom, history, merged_cost ? std::move(*merged_cost) : *cached_cost});
    result.delta = delta;
  }
  return result;
}

namespace {
double globalContribution(const TALocalCost& cost, double geometry)
{
  return 2 * (cost.terms[0].cost() + cost.terms[2].cost()) + 0.5 * (cost.terms[1].cost() + cost.terms[3].cost()) + geometry;
}
}

void TARefiner::commit(Candidate candidate, const TrialGeometry& projected)
{
  const auto& variable = variables_[candidate.variable];
  const size_t pos = variable.net;
  auto& net = router_.ta_net_list_[pos];
  const int owner = net.net_idx;
  ++net_versions_[pos];
  net_touch_epoch_[pos] = commit_epoch_;
  commit_neighbors_.clear();
  for (const auto& [other, terms] : costs_[pos].dynamic_pairs) {
    commit_neighbors_.push_back(other);
  }
  for (const auto& [other, terms] : candidate.cost.dynamic_pairs) {
    commit_neighbors_.push_back(other);
  }
  std::sort(commit_neighbors_.begin(), commit_neighbors_.end());
  commit_neighbors_.erase(std::unique(commit_neighbors_.begin(), commit_neighbors_.end()), commit_neighbors_.end());
  for (int other : commit_neighbors_) {
    const auto other_pos = posOf(other);
    costs_[other_pos].replaceDynamicPair(owner, candidate.cost.getDynamicPair(other));
    costs_exact_[other_pos] = false;
    net_touch_epoch_[other_pos] = commit_epoch_;
  }
  costs_[pos] = std::move(candidate.cost);
  costs_exact_[pos] = true;
  pure_geometry_[pos] = candidate.pure_geometry;
  geometry_[pos] = candidate.geometry;
  history_cost_[pos] = candidate.history;
  move(net, variable, candidate.track);

  auto& edges = shape_edges_[pos];
  // Update shapes in place only when each affected edge retains its slot count.
  size_t next = 0;
  bool stable = true;
  for (int edge : variable.affected) {
    const auto [first, last] = std::equal_range(edges.begin(), edges.end(), edge);
    const size_t start = next;
    while (next < projected.shape_edges.size() && projected.shape_edges[next] == edge) {
      ++next;
    }
    if (size_t(last - first) != next - start) {
      stable = false;
      break;
    }
  }
  if (stable) {
    next = 0;
    for (int edge : variable.affected) {
      const auto [first, last] = std::equal_range(edges.begin(), edges.end(), edge);
      for (auto it = first; it != last; ++it) {
        neighborhood_->replaceShape(pos, owner, it - edges.begin(), projected.shapes[next++]);
      }
    }
    return;
  }

  const auto& old = occupied_[pos];
  commit_shapes_.clear();
  commit_shape_edges_.clear();
  commit_shapes_.reserve(old.size());
  commit_shape_edges_.reserve(edges.size());
  size_t before = 0;
  next = 0;
  for (int edge : variable.affected) {
    const size_t first = before;
    while (before < edges.size() && edges[before] < edge) {
      ++before;
    }
    commit_shapes_.insert(commit_shapes_.end(), old.begin() + first, old.begin() + before);
    commit_shape_edges_.insert(commit_shape_edges_.end(), edges.begin() + first, edges.begin() + before);
    while (before < edges.size() && edges[before] == edge) {
      ++before;
    }
    while (next < projected.shape_edges.size() && projected.shape_edges[next] == edge) {
      commit_shapes_.push_back(projected.shapes[next++]);
      commit_shape_edges_.push_back(edge);
    }
  }
  commit_shapes_.insert(commit_shapes_.end(), old.begin() + before, old.end());
  commit_shape_edges_.insert(commit_shape_edges_.end(), edges.begin() + before, edges.end());
  neighborhood_->replace(pos, owner, std::move(commit_shapes_));
  edges.swap(commit_shape_edges_);
}

TARefiner::WaveResult TARefiner::evaluateVariable(size_t vi, bool spatial_history, bool allow_skip_cost, bool allow_skip_track) const
{
  thread_local std::vector<TAPlanShape> old_shapes;
  WaveResult result;
  const auto& variable = variables_[vi];
  const Net& original = router_.ta_net_list_[variable.net];
  const int owner = original.net_idx;
  const size_t pos = variable.net;
  const auto& net_cost = costs_[pos];
  const double net_before = net_cost.cost();
  // After a commit, reuse zero pair costs only when neighborhood queries are symmetric.
  const bool skip_cost
      = allow_skip_cost && net_before == 0.0 && !net_cost.outside_die && net_cost.hard_contacts.empty()
        && std::all_of(net_cost.terms.begin(), net_cost.terms.end(), [](const auto& term) { return term.components == 0 && term.equivalent_length == 0.0; });
  // A subset of a zero-charge net is free, so check the history charge before adding geometry cost.
  const bool skip_history = !spatial_history || history_cost_[pos] == 0.0;
  const bool all_edges = variable.affected.size() == original.edge_list.size();
  const bool reuse_cost = all_edges && costs_exact_[pos] && (symmetric_contacts_ || allow_skip_cost);
  old_shapes.clear();
  if (!all_edges && (!skip_cost || !skip_history)) {
    for (int edge : variable.affected) {
      appendEdgePlanShapes(original, original.edge_list[edge], old_shapes);
    }
  }
  const auto& shapes = all_edges ? occupied_[pos] : old_shapes;
  TALocalCost evaluated;
  if (!skip_cost && !reuse_cost) {
    evaluated = evaluateInTANeighborhood(owner, shapes, *neighborhood_);
  }
  const auto& local_before = !skip_cost && reuse_cost ? net_cost : evaluated;
  const double old_history = skip_history ? 0.0 : (all_edges ? history_cost_[pos] : history(shapes));
  const double full_before = net_before + geometry_[pos];

  SearchContext context{original, variable, local_before, old_history, full_before, allow_skip_cost};
  const double before = local_before.cost();
  for (int track : variable.tracks) {
    if (unchanged(original, variable, track) || !validGeometryForTrack(original, variable, track)) {
      continue;
    }
    const double delta = geometryDeltaForTrack(original, variable, track);
    // With zero starting conflict and history cost, geometry must supply the improvement.
    if (allow_skip_track && skip_cost && skip_history && delta >= -1e-6) {
      continue;
    }
    const double ceiling = before - delta + old_history;
    if (ceiling < -kCostEps) {
      continue;
    }

    auto search = prepareTrack(context, track, delta);
    result.local += search.local;
    result.full += search.full;
    if (search.single_delta && *search.single_delta < result.best_delta - 1e-6) {
      result.best = *search.first;
      result.partner_best.reset();
      result.best_delta = *search.single_delta;
    }
    for (auto& probe : search.probes) {
      const auto& other_variable = variables_[probe.variable];
      const auto& original_other = router_.ta_net_list_[other_variable.net];
      for (size_t ti = 0; ti < other_variable.tracks.size(); ++ti) {
        auto& base = probe.base->tracks[ti];
        if (!base.geometry_initialized) {
          const int other_track = other_variable.tracks[ti];
          base.geometry_eligible
              = !unchanged(original_other, other_variable, other_track) && validGeometryForTrack(original_other, other_variable, other_track);
          if (base.geometry_eligible) {
            base.geometry_delta = geometryDeltaForTrack(original_other, other_variable, other_track);
            base.pure_geometry = geometryForTrack(other_variable, base.geometry_delta);
          }
          base.geometry_initialized = true;
        }
        if (!base.geometry_eligible) {
          continue;
        }
        auto joint = searchJoint(search, probe, ti, result.best_delta);
        result.joint += joint.joint;
        result.full += joint.full;
        if (joint.second) {
          result.best = *search.first;
          result.partner_best = std::move(joint.second);
          result.best_delta = joint.delta;
        }
      }
    }
  }
  if (result.best) {
    buildAffectedShapesForTrack(original, variable, result.best->track, result.best_geometry.emplace(), true);
  }
  if (result.partner_best) {
    const auto& partner = variables_[result.partner_best->variable];
    buildAffectedShapesForTrack(router_.ta_net_list_[partner.net], partner, result.partner_best->track, result.partner_geometry.emplace(), true);
  }
  return result;
}

bool TARefiner::isWaveResultClean(size_t vi, const WaveResult& result, const TALocalNeighborhood::GenerationSnapshot& snapshot) const
{
  const auto& variable = variables_[vi];
  const auto& neighborhood = *neighborhood_;
  // On small designs, recheck any large change on the layer to preserve wave retirement order.
  const bool legacy_wave_order = router_.ta_net_list_.size() <= 200000;
  const auto clean_shape = [&](const TAPlanShape& shape) {
    return (!legacy_wave_order || !neighborhood.hasLargeLayerChangeSince(snapshot, shape)) && neighborhood.isCleanSince(snapshot, shape);
  };
  if (net_touch_epoch_[variable.net] == commit_epoch_) {
    return false;
  }

  if (!result.best) {
    const auto& shapes = occupied_[variable.net];
    if (variable.affected.size() == router_.ta_net_list_[variable.net].edge_list.size()) {
      return std::all_of(shapes.begin(), shapes.end(), clean_shape);
    }
    const auto& edges = shape_edges_[variable.net];
    for (int edge : variable.affected) {
      const auto [first, last] = std::equal_range(edges.begin(), edges.end(), edge);
      if (!std::all_of(shapes.begin() + (first - edges.begin()), shapes.begin() + (last - edges.begin()), clean_shape)) {
        return false;
      }
    }
    return true;
  }

  const auto clean_move = [&](size_t net, const TrialGeometry& projected) {
    const auto& old = occupied_[net];
    return std::all_of(old.begin(), old.end(), clean_shape) && std::all_of(projected.shapes.begin(), projected.shapes.end(), clean_shape);
  };
  if (!clean_move(variable.net, *result.best_geometry)) {
    return false;
  }
  if (!result.partner_best) {
    return true;
  }
  const size_t partner_pos = variables_[result.partner_best->variable].net;
  return partner_pos != variable.net && net_touch_epoch_[partner_pos] != commit_epoch_ && clean_move(partner_pos, *result.partner_geometry);
}

void TARefiner::run()
{
  Monitor monitor;
  static std::atomic<uint64_t> next_sweep{0};
  sweep_id_ = ++next_sweep;
  const size_t net_count = router_.ta_net_list_.size();
  const bool mega_scale = net_count > 200000;
  occupied_.resize(net_count);
  variables_.reserve(net_count);
  net_versions_.assign(net_count, 0);
  costs_.resize(net_count);
  geometry_.resize(net_count);
  pure_geometry_.resize(net_count);
  history_cost_.resize(net_count);
  costs_exact_.assign(net_count, true);
  shape_edges_.resize(net_count);
  edge_variables_.resize(net_count);
  int max_net_idx = -1;
  for (const auto& net : router_.ta_net_list_) {
    max_net_idx = std::max(max_net_idx, net.net_idx);
  }
  pos_by_net_idx_.assign(size_t(int64_t(max_net_idx) + 1), -1);
  size_t local_evaluations = 0;
  size_t full_evaluations = 0;
  size_t joint_evaluations = 0;
  size_t singles = 0;
  size_t pairs = 0;
  const int thread_limit = std::max(1, RTDM.getConfig().thread_number);
  RoutingSearchWorkers workers(thread_limit);
  const auto& die = RTDM.getDatabase().get_die().get_real_rect();
  const auto& routing_layers = RTDM.getDatabase().get_routing_layer_list();
  std::vector<bool> active_routing_layers(routing_layers.size(), false);
  bool symmetric_contacts = die.get_ll_x() >= 0 && die.get_ll_y() >= 0;

  struct NetSetup
  {
    std::vector<TAPlanShape> shapes;
    std::vector<Variable> variables;
  };
  struct SetupSummary
  {
    std::vector<bool> active_layers;
    bool symmetric;
  };
  constexpr size_t kSetupChunk = 16384;
  const size_t setup_block = std::clamp<size_t>(net_count / workers.size(), 1, 64);
  {
    // Assemble shapes and assign variable IDs in net order after parallel setup.
    std::vector<NetSetup> setup(std::min(net_count, kSetupChunk));
    std::vector<SetupSummary> summaries((setup.size() + setup_block - 1) / setup_block);
    for (size_t start = 0; start < net_count; start += kSetupChunk) {
      const size_t count = std::min(kSetupChunk, net_count - start);
      const size_t blocks = (count + setup_block - 1) / setup_block;
      runDynamicWorkers(workers, blocks, [&](size_t block) {
        auto& summary = summaries[block];
        summary.active_layers.assign(routing_layers.size(), false);
        summary.symmetric = symmetric_contacts;
        const size_t end = std::min(count, (block + 1) * setup_block);
        for (size_t offset = block * setup_block; offset < end; ++offset) {
          const size_t i = start + offset;
          const auto& net = router_.ta_net_list_[i];
          auto& entry = setup[offset];
          entry.shapes = getNetPlanShapes(net, &shape_edges_[i]);
          for (const auto& shape : entry.shapes) {
            if (shape.routing) {
              summary.active_layers[shape.layer] = true;
            }
          }
          if (summary.symmetric) {
            summary.symmetric = std::all_of(entry.shapes.begin(), entry.shapes.end(), [](const auto& shape) {
              return shape.rect.getXSpan() > 0 && shape.rect.getYSpan() > 0 && shape.rect.get_ur_x() > 0 && shape.rect.get_ur_y() > 0;
            });
          }
          // Skipped nets still participate in occupancy and neighbor costs.
          if (mega_scale && (net.edge_list.size() > 512 || net.origin_net->get_pin_list().size() > 256)) {
            continue;
          }
          edge_variables_[i].resize(net.edge_list.size());
          buildVariables(i, net, entry.variables);
          // A perpendicular routing variable can give a zero-length stub positive length.
          for (const auto& variable : entry.variables) {
            for (const auto& affected : variable.edges) {
              const auto& edge = net.edge_list[affected.edge];
              if (edge.is_via || summary.active_layers[edge.layer_idx] || routing_layers[edge.layer_idx].get_min_width() / 2 <= 0
                  || variable.axis == int(affected.horizontal) || affected.first_moves == affected.second_moves) {
                continue;
              }
              const auto& node = net.node_list[affected.first_moves ? edge.first_node_idx : edge.second_node_idx];
              const int coord = variable.axis ? node.real_coord.get_y() : node.real_coord.get_x();
              if (variable.tracks.front() != coord || variable.tracks.back() != coord) {
                summary.active_layers[edge.layer_idx] = true;
              }
            }
          }
        }
      });
      for (size_t block = 0; block < blocks; ++block) {
        const auto& summary = summaries[block];
        symmetric_contacts = symmetric_contacts && summary.symmetric;
        for (size_t layer = 0; layer < active_routing_layers.size(); ++layer) {
          active_routing_layers[layer] = active_routing_layers[layer] || summary.active_layers[layer];
        }
      }
      for (size_t offset = 0; offset < count; ++offset) {
        const size_t i = start + offset;
        const int net_idx = router_.ta_net_list_[i].net_idx;
        auto& entry = setup[offset];
        pos_by_net_idx_.at(net_idx) = static_cast<int32_t>(i);
        occupied_[i] = std::move(entry.shapes);
        for (auto& variable : entry.variables) {
          const size_t id = variables_.size();
          for (int edge : variable.affected) {
            edge_variables_[i][edge].push_back(id);
          }
          variables_.push_back(std::move(variable));
        }
        entry.variables.clear();
      }
    }
  }
  neighborhood_ = std::make_unique<TALocalNeighborhood>(occupied_, pos_by_net_idx_, std::move(active_routing_layers), workers);
  const bool symmetric_for_track_skip
      = symmetric_contacts && (mega_scale ? neighborhood_->hasSymmetricSweepQueries() : neighborhood_->hasSymmetricSweepQueriesForAllWidths());
  symmetric_contacts_ = symmetric_contacts && neighborhood_->hasSymmetricSweepQueries();
  double initial = 0;
  double accepted_delta = 0;
  constexpr size_t kNetBlock = 256;
  runDynamicWorkers(workers, (net_count + kNetBlock - 1) / kNetBlock, [&](size_t block) {
    const size_t end = std::min(net_count, (block + 1) * kNetBlock);
    for (size_t i = block * kNetBlock; i < end; ++i) {
      const auto& net = router_.ta_net_list_[i];
      const auto& shapes = occupied_[i];
      costs_[i] = evaluateInTANeighborhood(net.net_idx, shapes, *neighborhood_);
      pure_geometry_[i] = geometry(net);
      const double charge = history(shapes);
      history_cost_[i] = charge;
      geometry_[i] = pure_geometry_[i] + charge;
    }
  });
  for (size_t i = 0; i < net_count; ++i) {
    initial += globalContribution(costs_[i], geometry_[i]);
  }
  RTLOG.info(Loc::current(), "TA refinement: variables=", variables_.size(), ", initial_cost=", initial, ", candidate_thread_limit=", thread_limit);

  size_t wave_batch_target = 64;
  size_t lookahead = 4096;
  size_t log_interval = 100;
  if (mega_scale) {
    wave_batch_target = std::max<size_t>(400, 32 * size_t(thread_limit));
    lookahead = std::max(64 * wave_batch_target, lookahead);
    log_interval = 10000;
  }
  const bool spatial_history = router_.track_table_.hasSpatialHistory();
  auto count_trials = [&](const WaveResult& result) {
    local_evaluations += result.local;
    full_evaluations += result.full;
    joint_evaluations += result.joint;
  };
  auto commit_result = [&](size_t vi, WaveResult& result) {
    if (!result.best) {
      return;
    }
    if (result.partner_best) {
      const int owner = router_.ta_net_list_[variables_[vi].net].net_idx;
      const int partner = router_.ta_net_list_[variables_[result.partner_best->variable].net].net_idx;
      result.best->cost.replaceDynamicPair(partner, result.partner_best->cost.getDynamicPair(owner));
      ++pairs;
    } else {
      ++singles;
    }
    commit(std::move(*result.best), *result.best_geometry);
    if (result.partner_best) {
      commit(std::move(*result.partner_best), *result.partner_geometry);
      costs_exact_[variables_[vi].net] = false;
    }
    accepted_delta += result.best_delta;
    if ((singles + pairs) % log_interval == 0) {
      RTLOG.info(Loc::current(), "TA refinement: variable=", vi, "/", variables_.size(), ", singles=", singles, ", joint=", pairs,
                 ", full_trials=", full_evaluations);
    }
  };

  // Use the packing grid for scheduling and validate dependencies beyond guide bounds at commit.
  const int64_t detection = RTDM.getDatabase().get_detection_distance();
  const int64_t width = std::max<int64_t>(1, int64_t(die.get_ur_x()) - die.get_ll_x() + 1);
  const int64_t height = std::max<int64_t>(1, int64_t(die.get_ur_y()) - die.get_ll_y() + 1);
  const int64_t min_pack_size = std::max<int64_t>(1, 4 * detection);
  const int pack_grid_cap = mega_scale ? 1024 : 128;
  int pack_shift = 0;
  while ((int64_t{1} << pack_shift) < min_pack_size || ((std::max(width, height) - 1) >> pack_shift) >= pack_grid_cap) {
    ++pack_shift;
  }
  const int pack_nx = int((width - 1) >> pack_shift) + 1;
  const int pack_ny = int((height - 1) >> pack_shift) + 1;
  auto pack_coord = [&](int64_t coord, int origin, int count) { return int(std::clamp<int64_t>((coord - origin) >> pack_shift, 0, count - 1)); };
  struct CellSpan
  {
    int x0;
    int y0;
    int x1;
    int y1;
  };
  std::vector<CellSpan> var_cells(variables_.size());
  constexpr size_t kCellBlock = 256;
  runDynamicWorkers(workers, (variables_.size() + kCellBlock - 1) / kCellBlock, [&](size_t block) {
    const size_t end = std::min(variables_.size(), (block + 1) * kCellBlock);
    for (size_t vi = block * kCellBlock; vi < end; ++vi) {
      const auto& variable = variables_[vi];
      const auto& edges = router_.ta_net_list_[variable.net].edge_list;
      auto bounds = edges[variable.affected.front()].guide_rect;
      for (int edge : variable.affected) {
        const auto& guide = edges[edge].guide_rect;
        bounds.set_ll(std::min(bounds.get_ll_x(), guide.get_ll_x()), std::min(bounds.get_ll_y(), guide.get_ll_y()));
        bounds.set_ur(std::max(bounds.get_ur_x(), guide.get_ur_x()), std::max(bounds.get_ur_y(), guide.get_ur_y()));
      }
      var_cells[vi] = {pack_coord(bounds.get_ll_x() - detection, die.get_ll_x(), pack_nx), pack_coord(bounds.get_ll_y() - detection, die.get_ll_y(), pack_ny),
                       pack_coord(bounds.get_ur_x() + detection, die.get_ll_x(), pack_nx), pack_coord(bounds.get_ur_y() + detection, die.get_ll_y(), pack_ny)};
    }
  });

  std::vector<size_t> wave;
  wave.reserve(wave_batch_target);
  std::vector<WaveResult> wave_results(wave_batch_target);
  std::vector<uint8_t> done(variables_.size(), 0);
  std::vector<uint64_t> pack_net_stamp(net_count, 0);
  std::vector<uint64_t> pack_cell_stamp(size_t(pack_nx) * pack_ny, 0);
  net_touch_epoch_.assign(net_count, 0);
  uint64_t pack_epoch = 0;
  std::vector<size_t> dispatch_order;
  std::vector<std::pair<size_t, bool>> dispatch_work;
  dispatch_order.reserve(wave_batch_target);
  dispatch_work.reserve(wave_batch_target);
  auto visit_cells = [&](size_t vi, auto&& visit) {
    const auto& cells = var_cells[vi];
    for (int y = cells.y0; y <= cells.y1; ++y) {
      for (int x = cells.x0; x <= cells.x1; ++x) {
        if (!visit(pack_cell_stamp[size_t(y) * pack_nx + x])) {
          return false;
        }
      }
    }
    return true;
  };
  auto add_to_wave = [&](size_t vi) {
    wave.push_back(vi);
    pack_net_stamp[variables_[vi].net] = pack_epoch;
    visit_cells(vi, [&](uint64_t& stamp) {
      stamp = pack_epoch;
      return true;
    });
  };

  const size_t reject_limit = std::max<size_t>(4096, 8 * wave_batch_target);
  for (size_t cursor = 0; cursor < variables_.size();) {
    if (done[cursor]) {
      ++cursor;
      continue;
    }
    wave.clear();
    ++pack_epoch;
    add_to_wave(cursor);
    const size_t end = cursor + std::min(lookahead, variables_.size() - cursor);
    size_t consecutive_rejects = 0;
    for (size_t vi = cursor + 1; vi < end && wave.size() < wave_batch_target; ++vi) {
      if (!done[vi] && pack_net_stamp[variables_[vi].net] != pack_epoch && visit_cells(vi, [&](uint64_t stamp) { return stamp != pack_epoch; })) {
        add_to_wave(vi);
        consecutive_rejects = 0;
      } else if (mega_scale && wave.size() >= size_t(thread_limit) && ++consecutive_rejects >= reject_limit) {
        break;
      }
    }

    const size_t accepted_before_wave = singles + pairs;
    const bool allow_skip_cost = symmetric_contacts_ || accepted_before_wave == 0;
    const bool allow_skip_track = symmetric_for_track_skip || accepted_before_wave == 0;
    auto evaluate = [&](size_t k) { wave_results[k] = evaluateVariable(wave[k], spatial_history, allow_skip_cost, allow_skip_track); };
    if (wave.size() == 1 || thread_limit == 1) {
      for (size_t k = 0; k < wave.size(); ++k) {
        evaluate(k);
      }
    } else {
      dispatch_order.resize(wave.size());
      dispatch_work.resize(wave.size());
      std::iota(dispatch_order.begin(), dispatch_order.end(), size_t{0});
      for (size_t slot : dispatch_order) {
        const auto& variable = variables_[wave[slot]];
        const auto& cost = costs_[variable.net];
        dispatch_work[slot] = {cost.dynamic_pairs.size() * variable.tracks.size(), cost.cost() != 0.0 || cost.outside_die || !cost.hard_contacts.empty()};
      }
      std::sort(dispatch_order.begin(), dispatch_order.end(),
                [&](size_t a, size_t b) { return dispatch_work[a] == dispatch_work[b] ? a < b : dispatch_work[a] > dispatch_work[b]; });
      runDynamicWorkers(workers, wave.size(), [&](size_t job) { evaluate(dispatch_order[job]); });
    }

    // Wait for all readers, then retire in wave order and validate after the first commit.
    const auto snapshot = wave.size() > 1 ? neighborhood_->snapshotGenerations() : TALocalNeighborhood::GenerationSnapshot{};
    ++commit_epoch_;
    for (size_t k = 0; k < wave.size(); ++k) {
      const size_t vi = wave[k];
      auto& result = wave_results[k];
      count_trials(result);
      const bool needs_validation = singles + pairs != accepted_before_wave;
      if (!needs_validation || isWaveResultClean(vi, result, snapshot)) {
        done[vi] = 1;
        commit_result(vi, result);
      }
      result = {};
    }
    neighborhood_->finishWave();
  }

  RTLOG.info(Loc::current(), "TA refinement complete: singles=", singles, ", joint=", pairs, ", local_trials=", local_evaluations,
             ", joint_trials=", joint_evaluations, ", full_trials=", full_evaluations, ", cost=", initial, "->", initial + accepted_delta,
             monitor.getStatsInfo());
}

void runTARefinement(TARouter& router)
{
  TARefiner(router).run();
}

}
